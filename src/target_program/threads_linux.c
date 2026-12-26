#include "../compression/page_codec.h"
#include "../freezing/page_restoring.h"
#include "../interception/system_calls_linux.h"
#include "../startup/entry_point.h"
#include "memory_map.h"
#include "memory_map_linux.h"
#include "threads.h"

#include <fcntl.h>
#include <linux/futex.h>
#include <linux/prctl.h>
#include <signal.h>
#include <stdint.h>
#include <sys/syscall.h>
#include <time.h>

enum {
  MAX_THREADS = 256,
  READY_POLL_US = 50, // look this often whether all threads have reacted
  READY_POLLS = 40,   // and at most this many times
};

enum { SELECTOR_ALLOW = 0, SELECTOR_BLOCK = 1 };
struct thread {
  uint32_t id;
  uint8_t selector;    // SELECTOR_BLOCK: the kernel traps its system calls. It reads this itself.
  uint8_t armed;       // the kernel does so
  uint32_t asked;      // the last freeze this thread was asked to take part in
  uint32_t ready;      // the last one it did. Then selector is set, and our signals aren't blocked until it wakes up.
  uint64_t start_time; // with the id, unique
  struct range stack;
  uint64_t stack_pointer,
      pointer; // the latter is the address of its control block, which follows its thread-local variables
  struct range signal_stack;
};
static struct thread threads[MAX_THREADS];
static uint32_t thread_count;
static uint64_t thread_local_size;

void set_thread_local_size(uint64_t size) { thread_local_size = size; }

// ---------------------------------------------------------------- waiting

void take_lock(struct lock *lock) {
  int expected = 0;
  if (__atomic_compare_exchange_n(&lock->taken, &expected, 1, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return;
  while (__atomic_exchange_n(&lock->taken, 2, __ATOMIC_ACQUIRE))
    CALL4(SYS_futex, &lock->taken, FUTEX_WAIT_PRIVATE, 2, 0);
}
void release_lock(struct lock *lock) {
  if (__atomic_exchange_n(&lock->taken, 0, __ATOMIC_RELEASE) == 2)
    CALL3(SYS_futex, &lock->taken, FUTEX_WAKE_PRIVATE, 1);
}
void take_lock_urgently(struct lock *lock) {
  __atomic_fetch_add(&lock->waiting, 1, __ATOMIC_SEQ_CST);
  take_lock(lock);
  __atomic_fetch_sub(&lock->waiting, 1, __ATOMIC_SEQ_CST);
}
void take_lock_patiently(struct lock *lock) {
  const uint64_t pause = 20 * US;
  while (__atomic_load_n(&lock->waiting, __ATOMIC_RELAXED)) sleep_ns(pause);
  take_lock(lock);
}

static uint64_t clock_ns(int clock) {
  struct timespec t = {0, 0};
  CALL2(SYS_clock_gettime, clock, &t);
  return (uint64_t)t.tv_sec * 1000000000UL + (uint64_t)t.tv_nsec;
}
uint64_t now_ns(void) { return clock_ns(CLOCK_MONOTONIC); }
uint64_t cpu_ns(void) { return clock_ns(CLOCK_PROCESS_CPUTIME_ID); }
void sleep_ns(uint64_t duration) {
  const struct timespec pause = {0, (long)duration};
  CALL2(SYS_nanosleep, &pause, 0);
}

// ---------------------------------------------------------------- on the program's threads

/** Gives back what earlier, deeper calls left on this thread's stack. Only the thread itself can do that safely. */
static void discard_dead_stack(const struct range *stack, uint64_t stack_pointer) {
  uint64_t here = (uint64_t)__builtin_frame_address(0);
  // Signal handlers may run on a stack of their own.
  if (here < stack->start || here >= stack->end) here = stack_pointer;
  uint64_t end = PAGE_DOWN(here - 1024);
  if (here < stack->start || here >= stack->end || end <= stack->start) return;
  discard(stack->start, end - stack->start);
}
/** Tells the kernel to trap this thread's system calls whenever its selector says so. */
static int arm_this_thread(struct frozen_memory *f, struct thread *t) {
  if (CALL5(SYS_prctl, PR_SET_SYSCALL_USER_DISPATCH, PR_SYS_DISPATCH_ON, minibun_image,
            minibun_image_end - minibun_image, &t->selector))
    f->hopeless = 1;
  return !f->hopeless;
}
/** Runs on each thread at the start of a freeze. From here on, its system calls are caught.
 *  Only the thread can do that safely: the kernel kills a program if it catches a call while SIGSYS is blocked. But
 * then this would not have been called, and to block it from now on takes a system call. */
static void stop_here(struct thread *t, struct signal_context *context) {
  struct frozen_memory *f = frozen_memory();
  struct signal_stack alternate = {0, 0, 0};
  CALL2(SYS_sigaltstack, 0, &alternate);
  int on_signal_stack = context->rsp >= alternate.start && context->rsp < alternate.start + alternate.size;
  take_lock_urgently(&f->lock);
  if (f->frozen && t->asked == f->number && !on_signal_stack && (t->armed || arm_this_thread(f, t))) {
    discard_dead_stack(&t->stack, context->rsp);
    __asm__("mov %%fs:0, %0" : "=r"(t->pointer));
    t->armed = 1;
    t->stack_pointer = context->rsp;
    t->signal_stack = (struct range){alternate.start, alternate.start + alternate.size};
    context->mask = without_ours(context->mask);
    undo_resume(context);
    __atomic_store_n(&t->selector, SELECTOR_BLOCK, __ATOMIC_SEQ_CST);
    __atomic_store_n(&t->ready, f->number, __ATOMIC_RELEASE);
  }
  release_lock(&f->lock);
}
int take_part(const struct signal_info *info, struct signal_context *context) {
  uint64_t offset = info->queued.value - (uint64_t)threads;
  if (offset >= sizeof threads) return 0;
  stop_here(&threads[offset / sizeof *threads], context);
  return 1;
}

// ---------------------------------------------------------------- finding them

/** One round of asking or looking at each thread. */
struct pass {
  struct memory_map *map;
  uint32_t freeze_number;
  uint32_t asked; // how many threads
  int again;
};
typedef int thread_visitor(struct pass *pass, uint32_t id);
/** What the kernel says about a file in a directory. */
struct directory_entry {
  uint64_t inode, offset;
  uint16_t size;
  uint8_t type;
  char name[5];
};
enum { DIRECTORY_WORDS = 256 };
/** Calls `visit` for the threads in a list, except thread `self`, until it returns 0. */
static int visit_threads(struct pass *pass, thread_visitor *visit, uint32_t self, const uint64_t *list, uint64_t size) {
  for (uint64_t at = 0; at < size;) {
    const struct directory_entry *e = (const struct directory_entry *)(list + at / sizeof *list);
    uint32_t id = 0;
    for (const char *name = e->name; digit(*name) >= 0; name++) id = id * 10 + (uint32_t)digit(*name);
    if (id && id != self && !visit(pass, id)) return 0;
    at += e->size;
  }
  return 1;
}
/** Calls `visit` for each thread but this one, until it returns 0. */
static int for_each_thread(struct pass *pass, thread_visitor *visit) {
  uint64_t list[DIRECTORY_WORDS] = {0};
  uint32_t self = (uint32_t)CALL1(SYS_gettid, 0);
  long directory = CALL2(SYS_open, "/proc/self/task", O_DIRECTORY | O_CLOEXEC);
  if (directory < 0) return 0;
  long size = 0;
  int fine = 1;
  while (fine && (size = CALL3(SYS_getdents64, directory, list, sizeof list)) > 0) {
    fine = visit_threads(pass, visit, self, list, (uint64_t)size);
  }
  CALL1(SYS_close, directory);
  return fine;
}

static uint64_t thread_start_time(uint32_t id) {
  struct reader r;
  int c = 0;
  open_thread_file(&r, id, "/stat");
  skip_to(&r, ')');
  enum { FIELD = 22, AFTER_NAME = 3 };
  for (int i = AFTER_NAME; i <= FIELD; i++) skip_to(&r, ' ');
  uint64_t time = next_number(&r, 10, &c);
  close_reader(&r);
  return time;
}
static struct thread *find_thread(uint32_t id) {
  uint64_t time = thread_start_time(id);
  for (uint32_t i = 0; i < thread_count; i++) {
    if (threads[i].id == id && threads[i].start_time == time) return &threads[i];
  }
  return 0;
}
static struct thread *add_thread(uint32_t id) {
  uint32_t slot = 0;
  while (slot < thread_count && threads[slot].id) slot++;
  if (slot == MAX_THREADS) return 0;
  if (slot == thread_count) thread_count++;
  threads[slot] = (struct thread){.id = id, .start_time = thread_start_time(id)};
  return &threads[slot];
}
/** The system call a thread is asleep in. Returns -1 if it isn't, or if we don't know what that call accesses. */
static long sleeping_call(uint32_t id, struct range *used, uint64_t *stack) {
  struct reader r;
  uint64_t arguments[6];
  int c = 0;
  open_thread_file(&r, id, "/syscall");
  long call = (long)next_number(&r, 10, &c);
  if (c == ' ') {
    for (uint32_t i = 0; i < 6; i++) arguments[i] = next_number(&r, 16, &c);
    *stack = next_number(&r, 16, &c);
  }
  close_reader(&r);
  return c == ' ' && find_accesses(call, arguments, used) ? call : -1;
}

// ---------------------------------------------------------------- stopping them

/** Asks a thread to take part in a freeze, if it hasn't been. This interrupts its system call, which is only right in
 *  calls whose callers have to expect that. */
static int ask_thread(struct pass *pass, uint32_t id) {
  struct range used[MAX_POINTERS];
  uint64_t stack = 0;
  struct thread *t = find_thread(id);
  if (!t) t = add_thread(id);
  if (!t) return 0;
  if (t->asked == pass->freeze_number) return 1;
  long call = sleeping_call(id, used, &stack);
  if (call < 0 || call == SYS_rt_sigsuspend) return 0;
  const struct mapping *m = mapping_at(pass->map, stack);
  t->stack = m && m->guarded ? (struct range){m->start, m->end} : (struct range){0, 0};
  t->asked = pass->freeze_number;
  pass->asked++;
  struct signal_info info = {.number = SIGSYS, .code = FROM_QUEUE};
  info.queued.pid = (int)CALL1(SYS_getpid, 0);
  info.queued.value = (uint64_t)t;
  return !CALL4(SYS_rt_tgsigqueueinfo, info.queued.pid, id, SIGSYS, &info);
}
static int all_ready(uint32_t freeze_number) {
  for (uint32_t i = 0; i < thread_count; i++) {
    const struct thread *t = &threads[i];
    if (t->asked == freeze_number && __atomic_load_n(&t->ready, __ATOMIC_ACQUIRE) != t->asked) return 0;
  }
  return 1;
}
static int wait_until_ready(uint32_t freeze_number) {
  for (int i = 0; i < READY_POLLS; i++) {
    if (all_ready(freeze_number)) return 1;
    sleep_ns(READY_POLL_US * US);
  }
  return all_ready(freeze_number);
}
static void forget_ended_threads(uint32_t freeze_number) {
  for (uint32_t i = 0; i < thread_count; i++) {
    if (threads[i].asked != freeze_number) threads[i] = (struct thread){0};
  }
}
int stop_threads(struct memory_map *map, uint32_t freeze_number) {
  struct pass pass = {.map = map, .freeze_number = freeze_number};
  do {
    pass.asked = 0;
    if (!for_each_thread(&pass, ask_thread) || !wait_until_ready(freeze_number)) return 0;
  } while (pass.asked); // until there is nobody left who could have started another one
  forget_ended_threads(freeze_number);
  return 1;
}
void release_threads(void) {
  for (uint32_t i = 0; i < thread_count; i++) __atomic_store_n(&threads[i].selector, SELECTOR_ALLOW, __ATOMIC_SEQ_CST);
}

/** Keeps what the kernel may access while the thread sleeps, and what signal delivery needs. */
static int pin_thread(struct pass *pass, uint32_t id) {
  struct memory_map *map = pass->map;
  struct range used[MAX_POINTERS] = {{0, 0}};
  uint64_t stack = 0;
  const struct thread *t = find_thread(id);
  if (!t || t->ready != pass->freeze_number) return 0;
  // Buffers of system calls since this freeze started are pinned already, but not those from before this pass.
  if (pass->again && sleeping_call(id, used, &stack) < 0) return 0;
  for (uint32_t i = 0; i < MAX_POINTERS; i++) pin(map, used[i].start, used[i].end);
  pin(map, t->signal_stack.start, t->signal_stack.end);
  const struct mapping *stack_mapping = mapping_at(map, t->stack_pointer);
  const struct mapping *control = mapping_at(map, t->pointer);
  if (!stack_mapping || !control) return 0;
  if (stack_mapping != control) pin(map, stack_mapping->start, stack_mapping->end);
  // The program's thread-local variables are right below the control block. Those can go.
  uint64_t variables = min(PAGE_UP(t->pointer - thread_local_size), PAGE_DOWN(t->pointer));
  pin(map, control->start, max(variables, control->start));
  pin(map, PAGE_DOWN(t->pointer), control->end);
  return map->pin_count < MAX_PINS;
}
int pin_threads(struct memory_map *map, uint32_t freeze_number, int again) {
  struct pass pass = {.map = map, .freeze_number = freeze_number, .again = again};
  return for_each_thread(&pass, pin_thread);
}
