// How to talk to Linux without libc: system calls, and signals as the kernel sends them.
#pragma once
#include "../target_program/memory_map.h"
#include "system_calls.h" // IWYU pragma: export

#include <stdint.h>

// NOLINTNEXTLINE(readability-function-size): six arguments and a number is what the kernel takes
static inline long system_call(long number, uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f) {
  register uint64_t r10 __asm__("r10") = d;
  register uint64_t r8 __asm__("r8") = e;
  register uint64_t r9 __asm__("r9") = f;
  long result = 0;
  __asm__ volatile("syscall"
                   : "=a"(result)
                   : "a"(number), "D"(a), "S"(b), "d"(c), "r"(r10), "r"(r8), "r"(r9)
                   : "rcx", "r11", "memory");
  return result;
}
#define CALL1(n, a) system_call(n, (uint64_t)(a), 0, 0, 0, 0, 0)
#define CALL2(n, a, b) system_call(n, (uint64_t)(a), (uint64_t)(b), 0, 0, 0, 0)
#define CALL3(n, a, b, c) system_call(n, (uint64_t)(a), (uint64_t)(b), (uint64_t)(c), 0, 0, 0)
#define CALL4(n, a, b, c, d) system_call(n, (uint64_t)(a), (uint64_t)(b), (uint64_t)(c), (uint64_t)(d), 0, 0)
#define CALL5(n, a, b, c, d, e)                                                                                        \
  system_call(n, (uint64_t)(a), (uint64_t)(b), (uint64_t)(c), (uint64_t)(d), (uint64_t)(e), 0)
static inline int is_error(long result) { return (uint64_t)result > -PAGE; }

struct signal_action {
  void *handler;
  uint64_t flags;
  void (*restorer)(void);
  uint64_t mask;
};
struct signal_info {
  int number, error, code, padding;
  union {
    void *address; // SIGSEGV
    struct {       // SIGSYS
      void *call_address;
      int system_call;
    } trap;
    struct { // queued signals
      int pid, uid;
      uint64_t value;
    } queued;
  };
  uint8_t rest[128 - 32];
};
struct signal_stack {
  uint64_t start;
  int flags;
  uint64_t size;
};
enum { SIGNAL_CONTEXT_OTHER = 15 };
struct signal_context {
  uint64_t flags;
  void *link;
  struct signal_stack stack;
  uint64_t r8, r9, r10, r11, r12, r13, r14, r15, rdi, rsi, rbp, rbx, rdx, rax, rcx, rsp, rip;
  uint64_t other[SIGNAL_CONTEXT_OTHER];
  uint64_t mask; // blocked signals once the handler returns
};
typedef void signal_handler(int, struct signal_info *, struct signal_context *);

/** Installs our handler for a signal, and remembers the program's own in *next. */
void take_over(int number, signal_handler *handler, struct signal_action *next);
/** Passes a signal that isn't ours on to the program. */
void pass_on(struct signal_action action, int number, struct signal_info *info, struct signal_context *context);
/** Removes the signals that must never be blocked while frozen. */
uint64_t without_ours(uint64_t mask);

/** Finds what a system call accesses. Returns 0 if that isn't known. */
int find_accesses(long call, const uint64_t *arguments, struct range *found);
/** Goes back to where the program made a system call, if it is about to run without being caught. */
void undo_resume(struct signal_context *context);

enum { FROM_QUEUE = -1, FROM_DISPATCH = 2 }; // signal_info.code
enum { RED_ZONE = 128 };                     // what a function may use below its stack

// From threads_linux.c
/** How much thread-local memory the program itself has. */
void set_thread_local_size(uint64_t size);

/** What a thread does when a signal asks it to take part. Returns 0 if the signal wasn't about that. */
int take_part(const struct signal_info *info, struct signal_context *context);
