#include "../compression/page_codec.h"
#include "../freezing/page_restoring.h"
#include "../interception/system_calls_macos.h"
#include "../interception/touched_pages.h"
#include "../startup/entry_point.h"
#include "memory_map.h"
#include "threads.h"

#include <crt_externs.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/mach_vm.h>
#include <pthread.h>
#include <stdint.h>
#include <sys/resource.h>
#include <sys/time.h>

// ---------------------------------------------------------------- waiting

extern int ulock_wait(uint32_t operation, const void *address, uint64_t expected,
                      uint32_t timeout_us) __asm("___ulock_wait");
extern int ulock_wake(uint32_t operation, const void *address, uint64_t unused) __asm("___ulock_wake");
enum { COMPARE_AND_WAIT = 1 };

void wait_while(const int *value, int expected) { ulock_wait(COMPARE_AND_WAIT, value, (uint32_t)expected, 0); }
void wake_waiter(const int *value) { ulock_wake(COMPARE_AND_WAIT, value, 0); }
uint64_t now_ns(void) {
  mach_timebase_info_data_t tick;
  mach_timebase_info(&tick);
  return mach_absolute_time() * tick.numer / tick.denom;
}
static uint64_t in_us(struct timeval time) { return (uint64_t)time.tv_sec * 1000000 + (uint64_t)time.tv_usec; }
uint64_t cpu_ns(void) {
  struct rusage usage;
  getrusage(RUSAGE_SELF, &usage);
  return (in_us(usage.ru_utime) + in_us(usage.ru_stime)) * US;
}
void wait_for_change(const int *value, int expected, uint64_t at_most_ns) {
  ulock_wait(COMPARE_AND_WAIT, value, (uint32_t)expected, (uint32_t)max(at_most_ns / US, 1)); // 0 would mean forever
}
void sleep_ns(uint64_t duration) {
  const int never = 0; // on the stack, because the kernel doesn't wait on a page that it would have to read first
  wait_for_change(&never, 0, duration);
}

// ---------------------------------------------------------------- looking at them

static uint32_t idle_workers; // threads that the system keeps ready to run code of its own
static int signals_handled = 1;

/** The mapping that contains an address. Returns 0 if there is none. */
static int find_mapping(uint64_t address, struct range *found, struct vm_region_submap_short_info_64 *info) {
  mach_vm_address_t start = address;
  mach_vm_size_t size = 0;
  natural_t depth = 0;
  mach_msg_type_number_t count = VM_REGION_SUBMAP_SHORT_INFO_COUNT_64;
  if (mach_vm_region_recurse(mach_task_self(), &start, &size, &depth, (vm_region_recurse_info_t)info, &count)) return 0;
  *found = (struct range){start, start + size};
  return start <= address;
}
static int is_in_program(uint64_t address) {
  if (address >= (uint64_t)program_header() && address < (uint64_t)minibun_image) return 1;
  struct range mapping;
  struct vm_region_submap_short_info_64 info;
  return find_mapping(address, &mapping, &info) && info.user_tag == VM_MEMORY_JAVASCRIPT_JIT_EXECUTABLE_ALLOCATOR;
}
/** Gives back what earlier, deeper calls left on the stack of a stopped thread. That splits its mapping, so there can
 *  be more of them below. */
static void discard_dead_stack(struct memory_map *map, uint64_t stack_pointer) {
  struct range part;
  struct vm_region_submap_short_info_64 info;
  uint64_t end = PAGE_DOWN(stack_pointer - 1024);
  while (find_mapping(end - 1, &part, &info) && info.user_tag == VM_MEMORY_STACK &&
         info.protection == (VM_PROT_READ | VM_PROT_WRITE)) {
    uint64_t start = max(part.start, end - min(end, PAGE_WINDOW * PAGE));
    uint64_t count = (end - start) / PAGE;
    uint64_t first = 0;
    if (!read_pages(map, start, count)) return;
    while (first < count && !map->pages[first]) first++;
    if (first < count) discard(start + first * PAGE, end - start - first * PAGE);
    end = start;
  }
}
static void pin_stack(struct memory_map *map, uint64_t address) {
  struct range stack;
  struct vm_region_submap_short_info_64 info;
  if (find_mapping(address, &stack, &info)) pin(map, stack.start, stack.end);
}
/** Whether a stopped thread can go on while memory is evicted. In the program itself, it can: accesses to memory are
 *  caught, and so are calls of system functions. But inside of such a function, it may be about to make a system call.
 */
static int check_thread(struct memory_map *map, thread_t thread) {
  arm_thread_state64_t state;
  mach_msg_type_number_t count = ARM_THREAD_STATE64_COUNT;
  if (thread_get_state(thread, ARM_THREAD_STATE64, (thread_state_t)&state, &count)) return 0;
  uint64_t instruction = (uint64_t)arm_thread_state64_get_pc(state);
  uint64_t stack_pointer = (uint64_t)arm_thread_state64_get_sp(state);
  // New ones, and those of the system that wait for work, haven't run anything yet.
  if (!arm_thread_state64_get_fp(state) && !arm_thread_state64_get_lr(state)) {
    idle_workers++;
    pin_stack(map, stack_pointer);
    return 1;
  }
  const int call = (int)state.__x[16];
  int waits = is_after_system_call(instruction);
  if (!waits || uses_hidden_memory(call)) pin_stack(map, stack_pointer);
  if (!waits) return is_in_program(instruction);
  struct range used[MAX_POINTERS];
  // Once it has our lock, nobody could put back its stack.
  if (state.__x[1] == (uint64_t)&frozen_memory()->lock || !find_accesses(call, state.__x, used)) return 0;
  for (uint32_t i = 0; i < MAX_POINTERS; i++) {
    pin(map, used[i].start, used[i].end);
  }
  discard_dead_stack(map, stack_pointer);
  return 1;
}
struct thread_list {
  thread_act_array_t threads;
  mach_msg_type_number_t count;
};
/** Without references to those that aren't the program's: they count, but are 0. */
static int list_threads(struct thread_list *list) {
  static thread_t self; // only the kernel may be asked, because the variables of other libraries are evicted
  if (!self) self = mach_thread_self();
  if (task_threads(mach_task_self(), &list->threads, &list->count)) return 0;
  for (uint32_t i = 0; i < list->count; i++) {
    if (list->threads[i] != self && !is_our_thread(list->threads[i])) continue;
    mach_port_deallocate(mach_task_self(), list->threads[i]);
    list->threads[i] = MACH_PORT_NULL;
  }
  return 1;
}
static void release_list(const struct thread_list *list) {
  for (uint32_t i = 0; i < list->count; i++) {
    if (list->threads[i]) mach_port_deallocate(mach_task_self(), list->threads[i]);
  }
  mach_vm_deallocate(mach_task_self(), (mach_vm_address_t)list->threads, list->count * sizeof *list->threads);
}
/** Returns how many of the list are done, which is less than all if one has ended meanwhile. */
static uint32_t suspend_threads(const struct thread_list *list) {
  uint32_t done = 0;
  while (done < list->count && (!list->threads[done] || !thread_suspend(list->threads[done]))) done++;
  return done;
}
static int check_threads(struct memory_map *map, const struct thread_list *list) {
  struct thread_list again;
  // One of the last to stop may have started another one.
  if (!list_threads(&again)) return 0;
  int fine = again.count == list->count && !is_in_unknown_call() && !is_lock_wanted(&frozen_memory()->lock);
  release_list(&again);
  for (uint32_t i = 0; i < list->count && fine; i++) {
    if (list->threads[i]) fine = check_thread(map, list->threads[i]);
  }
  return fine;
}
static struct thread_list paused;
static uint32_t paused_count;
/** Until resume_threads(), only the kernel may be called: any function of the system might wait for a lock that one of
 *  the threads has. */
static int survey_threads(struct memory_map *map) {
  if (!list_threads(&paused)) return 0;
  idle_workers = 0;
  paused_count = suspend_threads(&paused);
  if (paused_count == paused.count && check_threads(map, &paused)) return 1;
  resume_threads();
  return 0;
}
void resume_threads(void) {
  for (uint32_t i = 0; i < paused_count; i++) {
    if (paused.threads[i]) thread_resume(paused.threads[i]);
  }
  release_list(&paused);
}
int has_idle_workers(void) { return idle_workers != 0; }
int can_evict_stacks(void) { return !signals_handled; }
int stop_threads(struct memory_map *map, uint32_t freeze_number) {
  (void)freeze_number;
  if (!survey_threads(map)) return 0;
  signals_handled = handles_signals();
  pause_answers(); // if that thread touched a page now, nobody could answer
  drop_clean_pages(map);
  resume_answers();
  resume_threads();
  return 1;
}
/** The system calls of the threads are pinned already. */
static int pin_more(struct memory_map *map) {
  static uint64_t arguments; // of the program, for tools that show them
  if (!arguments) arguments = (uint64_t)*_NSGetArgv();
  struct range stack;
  struct vm_region_submap_short_info_64 info;
  if (find_mapping(arguments, &stack, &info)) pin(map, arguments, stack.end);
  pin_stack(map, (uint64_t)&stack);
  pin_stack(map, our_stack());
  pin_signal_stacks(map);
  return map->pin_count < MAX_PINS;
}
int pin_threads(struct memory_map *map, uint32_t freeze_number, int again) {
  return (!again || stop_threads(map, freeze_number)) && pin_more(map);
}
int pause_threads(struct memory_map *map) {
  if (!survey_threads(map)) return 0;
  // We need the lock next, so none of them may have it.
  if (!is_lock_taken(&frozen_memory()->lock) && pin_more(map)) return 1;
  resume_threads();
  return 0;
}
void release_threads(void) {} // system functions look whether anything is frozen
