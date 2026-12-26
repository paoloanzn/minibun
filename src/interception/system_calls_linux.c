// Linux can turn system calls into a signal, thread by thread, except those made from one range of code: ours ("syscall
// user dispatch").
#include "system_calls_linux.h"

#include "../freezing/page_eviction.h"
#include "../freezing/page_restoring.h"
#include "../startup/entry_point.h"
#include "../target_program/memory_map.h"
#include "../target_program/threads.h"
#include "system_calls.h"

#include <signal.h>
#include <stdint.h>
#include <sys/mman.h>
#include <sys/syscall.h>

enum { TRAP_NS = 1300 };   // estimated cost of catching a system call
enum { SYSCALL_SIZE = 2 }; // of the instruction

__asm__( // Runs a system call that was caught. The handler left the return address below the red zone.
    "minibun_resume:\n  syscall\n  ret $128\n"
    "minibun_signal_return:\n  mov $15, %eax\n  syscall\n");
extern HIDDEN void minibun_resume(void), minibun_signal_return(void);

// ---------------------------------------------------------------- which memory system calls access

/** Argument number `argument` points to `size` bytes, times argument number `count` if that isn't NONE. TEXT is a
 *  size too: that of a string, which is at most that long. */
struct access {
  uint16_t call;
  uint8_t argument, count;
  uint16_t size;
};
enum { NONE = 255, TIME = 16, ADDRESS = 128, STATUS = 144, TEXT = 0xffff };
static const struct access accesses[] = {
    {SYS_futex, 0, NONE, 4},
    {SYS_futex, 3, NONE, TIME},
    {SYS_futex, 4, NONE, 4},
    {SYS_epoll_wait, 1, 2, 12},
    {SYS_epoll_pwait, 1, 2, 12},
    {SYS_epoll_pwait, 4, NONE, 8},
    {SYS_epoll_pwait2, 1, 2, 12},
    {SYS_epoll_pwait2, 3, NONE, TIME},
    {SYS_epoll_pwait2, 4, NONE, 8},
    {SYS_epoll_ctl, 3, NONE, 12},
    {SYS_poll, 0, 1, 8},
    {SYS_read, 1, 2, 1},
    {SYS_write, 1, 2, 1},
    {SYS_sendto, 1, 2, 1},
    {SYS_sendto, 4, NONE, ADDRESS},
    {SYS_recvfrom, 1, 2, 1},
    {SYS_recvfrom, 4, NONE, ADDRESS},
    {SYS_recvfrom, 5, NONE, 4},
    {SYS_nanosleep, 0, NONE, TIME},
    {SYS_nanosleep, 1, NONE, TIME},
    {SYS_clock_nanosleep, 2, NONE, TIME},
    {SYS_clock_nanosleep, 3, NONE, TIME},
    {SYS_clock_gettime, 1, NONE, TIME},
    {SYS_timerfd_settime, 2, NONE, 32},
    {SYS_timerfd_settime, 3, NONE, 32},
    {SYS_fcntl, 2, NONE, 32},
    {SYS_close, 0, NONE, 0},
    {SYS_getpid, 0, NONE, 0},
    {SYS_gettid, 0, NONE, 0},
    {SYS_sched_yield, 0, NONE, 0},
    {SYS_exit_group, 0, NONE, 0},
    {SYS_exit, 0, NONE, 0}, // the kernel also clears the thread's id, which is in its control block
    {SYS_openat, 1, NONE, TEXT},
    {SYS_fstat, 1, NONE, STATUS},
    {SYS_stat, 0, NONE, TEXT},
    {SYS_stat, 1, NONE, STATUS},
    {SYS_lstat, 0, NONE, TEXT},
    {SYS_lstat, 1, NONE, STATUS},
    {SYS_newfstatat, 1, NONE, TEXT},
    {SYS_newfstatat, 2, NONE, STATUS},
    {SYS_statx, 1, NONE, TEXT},
    {SYS_statx, 4, NONE, 256},
    {SYS_access, 0, NONE, TEXT},
    {SYS_faccessat, 1, NONE, TEXT},
    {SYS_faccessat2, 1, NONE, TEXT},
    {SYS_readlink, 0, NONE, TEXT},
    {SYS_readlink, 1, 2, 1},
    {SYS_readlinkat, 1, NONE, TEXT},
    {SYS_readlinkat, 2, 3, 1},
    {SYS_getdents64, 1, 2, 1},
    {SYS_getrusage, 1, NONE, STATUS},
    {SYS_pread64, 1, 2, 1},
    {SYS_lseek, 0, NONE, 0},
    {SYS_tgkill, 0, NONE, 0},
    {SYS_rt_sigprocmask, 1, NONE, 8},
    {SYS_rt_sigprocmask, 2, NONE, 8},
    {SYS_rt_sigsuspend, 0, NONE, 8},
    {SYS_rt_sigreturn, 0, NONE, 0},
};
static const uint64_t address_end = 1UL << 47;
enum { ACCESS_COUNT = sizeof accesses / sizeof *accesses };

int find_accesses(long call, const uint64_t *arguments, struct range *found) {
  int count = 0;
  int known = 0;
  for (uint32_t i = 0; i < ACCESS_COUNT; i++) {
    const struct access *a = &accesses[i];
    if (a->call != call) continue;
    known = 1;
    uint64_t start = arguments[a->argument];
    uint64_t size = a->count == NONE ? a->size : (uint64_t)a->size * (uint32_t)arguments[a->count];
    // Unused arguments can be anything. The kernel refuses addresses that programs can't have.
    if (start && size && start < address_end - size) found[count++] = (struct range){start, start + size};
  }
  while (count < MAX_POINTERS) found[count++] = (struct range){0, 0};
  return known;
}

// ---------------------------------------------------------------- signals

static const uint64_t our_signals = 1UL << (SIGSEGV - 1) | 1UL << (SIGSYS - 1);
uint64_t without_ours(uint64_t mask) { return mask & ~our_signals; }

void pass_on(struct signal_action action, int number, struct signal_info *info, struct signal_context *context) {
  if ((uint64_t)action.handler > 1) {
    ((signal_handler *)action.handler)(number, info, context);
    return;
  }
  action.handler = 0;
  CALL4(SYS_rt_sigaction, number, &action, 0, sizeof action.mask); // so that it happens again, for good
}
static void install_handler(int number, signal_handler *handler, uint64_t flags) {
  const uint64_t has_restorer = 0x4000000; // SA_RESTORER
  struct signal_action action;
  action.handler = (void *)handler;
  action.flags = flags | SA_SIGINFO | has_restorer;
  action.restorer = minibun_signal_return;
  action.mask = -1UL;
  CALL4(SYS_rt_sigaction, number, &action, 0, sizeof action.mask);
}
void take_over(int number, signal_handler *handler, struct signal_action *next) {
  struct signal_action action = {0};
  CALL4(SYS_rt_sigaction, number, 0, &action, sizeof action.mask);
  if (action.handler == (void *)handler) return;
  *next = action;
  install_handler(number, handler, SA_ONSTACK | SA_RESTART);
}

// ---------------------------------------------------------------- going on after a system call was caught

/** A system call that minibun_resume was about to run, or that the kernel starts again there after a signal, isn't
 *  caught. That is only right in the freeze it was prepared for. */
void undo_resume(struct signal_context *context) {
  if (context->rip != (uint64_t)minibun_resume) return;
  context->rip = *(const uint64_t *)context->rsp - SYSCALL_SIZE;
  context->rsp += RED_ZONE + sizeof(uint64_t);
}
/** Makes a range accessible until the program wakes up. */
static void keep_range(struct frozen_memory *f, struct range range) {
  if (range.end - range.start == TEXT) range.end = range.start + text_size(f, range.start);
  restore_range(f, range.start, range.end - range.start);
  if (range.start != range.end && !keep_accessible(range)) wake(f);
}
/** What programs tell the kernel about their memory while idle: that it may go, or that it needn't be in core dumps. */
static int is_known_advice(long call, const uint64_t *arguments) {
  uint64_t advice = arguments[2];
  if (call != SYS_madvise) return 0;
  return advice == MADV_DONTNEED || advice == MADV_FREE || advice == MADV_DONTDUMP || advice == MADV_DODUMP;
}
static void advise(struct frozen_memory *f, const uint64_t *arguments, struct signal_context *context) {
  if (arguments[2] == MADV_DONTNEED || arguments[2] == MADV_FREE) forget_range(f, arguments[0], arguments[1]);
  context->rax = (uint64_t)CALL3(SYS_madvise, arguments[0], arguments[1], arguments[2]);
}
/** What sigprocmask() would change the mask to. */
static uint64_t changed_mask(uint64_t mask, uint64_t how, uint64_t change) {
  enum { BLOCK, UNBLOCK };
  if (how == BLOCK) return mask | change;
  return how == UNBLOCK ? mask & ~change : change;
}
/** Does what sigprocmask() does, but never blocks our signals. Returns 0 or an error, like the kernel. */
static long change_mask(const uint64_t *arguments, struct signal_context *context) {
  const long invalid = -22; // EINVAL
  const long fault = -14;   // EFAULT
  uint64_t before = context->mask;
  uint64_t change = 0;
  if (arguments[3] != sizeof before) return invalid;
  if (arguments[1]) {
    if (!copy_in(&change, arguments[1], sizeof change)) return fault;
    if (arguments[0] > 2) return invalid;
    context->mask = without_ours(changed_mask(before, arguments[0], change));
  }
  return arguments[2] && !copy_out(arguments[2], &before, sizeof before) ? fault : 0;
}
/** Makes the thread run its system call when it returns from the handler, where that isn't caught. */
static void run_system_call(long call, const uint64_t *arguments, struct signal_context *context) {
  context->rax = (uint64_t)call; // the kernel had set it to an error already
  if (call == SYS_rt_sigreturn) {
    context->rip = (uint64_t)minibun_signal_return;
    struct signal_context *interrupted = (struct signal_context *)context->rsp;
    interrupted->mask = without_ours(interrupted->mask);
    undo_resume(interrupted);
    return;
  }
  if (call == SYS_rt_sigsuspend) {
    uint64_t mask = 0;
    if (copy_in(&mask, arguments[0], sizeof mask)) {
      mask = without_ours(mask);
      copy_out(arguments[0], &mask, sizeof mask); // the program may keep it in read-only memory
    }
  }
  uint64_t *stack = (uint64_t *)(context->rsp - RED_ZONE - sizeof(uint64_t));
  *stack = context->rip;
  context->rsp = (uint64_t)stack;
  context->rip = (uint64_t)minibun_resume;
}
/** Goes on after a system call was caught, in the way that suits it. The caller holds the lock. */
static void resume(struct frozen_memory *f, long call, const uint64_t *arguments, struct signal_context *context) {
  if (!f->frozen) {
    context->rax = (uint64_t)call;
    context->rip -= SYSCALL_SIZE; // it works now
  } else if (call == SYS_madvise) {
    advise(f, arguments, context);
  } else if (call == SYS_rt_sigprocmask) {
    context->rax = (uint64_t)change_mask(arguments, context);
  } else {
    run_system_call(call, arguments, context);
  }
}
static void on_caught_call(struct frozen_memory *f, long call, struct signal_context *context) {
  const uint64_t arguments[] = {context->rdi, context->rsi, context->rdx, context->r10, context->r8, context->r9};
  struct range used[MAX_POINTERS];
  take_lock_urgently(&f->lock);
  f->spent_ns += TRAP_NS;
  if (!find_accesses(call, arguments, used) && !is_known_advice(call, arguments)) {
    wake(f);
  }
  wake_if_expensive(f);
  for (uint32_t i = 0; i < MAX_POINTERS && f->frozen; i++) keep_range(f, used[i]);
  resume(f, call, arguments, context);
  release_lock(&f->lock);
}

static struct signal_action next_handler; // the program's own
static void on_system_call(int number, struct signal_info *info, struct signal_context *context) {
  if (info->code == FROM_DISPATCH) {
    on_caught_call(frozen_memory(), info->trap.system_call, context);
    return;
  }
  // Freezing starts with this signal too: some of Bun's threads block all others.
  if (info->code == FROM_QUEUE && take_part(info, context)) return;
  pass_on(next_handler, number, info, context);
}
void catch_system_calls(void) {
  enum { SIGNAL_COUNT = 64 };
  take_over(SIGSYS, on_system_call, &next_handler);
  // Its handlers may touch evicted memory too, so they must not block our signals.
  for (int i = 1; i <= SIGNAL_COUNT; i++) {
    struct signal_action action = {0};
    CALL4(SYS_rt_sigaction, i, 0, &action, sizeof action.mask);
    if ((uint64_t)action.handler <= 1 || i == SIGSEGV || i == SIGSYS || !(action.mask & our_signals)) continue;
    action.mask &= ~our_signals;
    CALL4(SYS_rt_sigaction, i, &action, 0, sizeof action.mask);
  }
}
