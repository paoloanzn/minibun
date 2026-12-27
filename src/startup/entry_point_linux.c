// The kernel starts a patched program here. This starts a thread of our own, and goes on to the program.
#include "../compression/page_codec.h"
#include "../freezing/idle_detector.h" // IWYU pragma: keep
#include "../freezing/page_restoring.h"
#include "../interception/system_calls_linux.h"
#include "../target_program/memory_map.h"
#include "../target_program/threads.h"
#include "entry_point.h"

#include <elf.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/mman.h>
#include <sys/syscall.h>

/** Filled in by the patcher. */
struct image_header {
  uint64_t magic, image_address, original_entry;
};
__asm__(".pushsection .head,\"ax\"\n"
        ".globl minibun_image\n"
        "minibun_image:\n"
        "  jmp minibun_entry\n"
        "  .org minibun_image + 16\n"
        "minibun_header:\n"
        "  .ascii \"minibun1\"\n  .quad 0, 0\n"
        "minibun_entry:\n"
        "  push %rdx\n" // the dynamic linker's exit hook
        "  lea 8(%rsp), %rdi\n  mov %rsp, %rbx\n  and $-16, %rsp\n"
        "  call minibun_start\n"
        "  mov %rbx, %rsp\n  pop %rdx\n  xor %ebx, %ebx\n  jmp *%rax\n"
        // (stack): starts our own thread on it. Flags: CLONE_VM|FS|FILES|SIGHAND|THREAD|SYSVSEM
        "minibun_start_thread:\n  mov %rdi, %rsi\n  mov $0x50f00, %edi\n"
        "  xor %edx, %edx\n  xor %r10d, %r10d\n  xor %r8d, %r8d\n  mov $56, %eax\n  syscall\n"
        "  test %eax, %eax\n  jnz 1f\n  xor %ebp, %ebp\n  call detect_idle\n1: ret\n"
        ".popsection\n");
extern HIDDEN const struct image_header minibun_header;
extern HIDDEN void minibun_start_thread(uint8_t *stack);

// NOLINTBEGIN(misc-include-cleaner): these are what <string.h> declares.
/** There is no libc, but the compiler may call them. */
void *memcpy(void *to, const void *from, size_t size);
void *memmove(void *to, const void *from, size_t size);
void *memset(void *to, int value, size_t size);
__attribute__((used)) void *memcpy(void *restrict to, const void *restrict from, size_t size) {
  void *result = to;
  __asm__ volatile("rep movsb" : "+D"(to), "+S"(from), "+c"(size) : : "memory");
  return result;
}
__attribute__((used)) void *memmove(void *to, const void *from, size_t size) {
  if ((uint64_t)to - (uint64_t)from >= size) return memcpy(to, from, size);
  void *last_to = (uint8_t *)to + size - 1; // they overlap, so go backwards
  const void *last_from = (const uint8_t *)from + size - 1;
  __asm__ volatile("std; rep movsb; cld" : "+D"(last_to), "+S"(last_from), "+c"(size) : : "memory", "cc");
  return to;
}
__attribute__((used)) void *memset(void *to, int value, size_t size) {
  void *result = to;
  __asm__ volatile("rep stosb" : "+D"(to), "+c"(size) : "a"(value) : "memory");
  return result;
}
// NOLINTEND(misc-include-cleaner)

static int equal(const char *a, const char *b) {
  while (*a && *a == *b) a++, b++;
  return *a == *b;
}
static const uint8_t *random_bytes(const uint64_t *auxiliary) {
  while (auxiliary[0] && auxiliary[0] != AT_RANDOM) auxiliary += 2;
  return auxiliary[0] ? (const uint8_t *)auxiliary[1] : minibun_image;
}
static uint64_t find_thread_local_size(const uint64_t *auxiliary) {
  const Elf64_Phdr *headers = 0;
  uint64_t count = 0;
  for (; auxiliary[0]; auxiliary += 2) {
    if (auxiliary[0] == AT_PHDR) headers = (const Elf64_Phdr *)auxiliary[1];
    if (auxiliary[0] == AT_PHNUM) count = auxiliary[1];
  }
  for (uint64_t i = 0; headers && i < count; i++) {
    if (headers[i].p_type == PT_TLS) return headers[i].p_memsz;
  }
  return 0;
}

static void start_own_thread(void) {
  enum { STACK_SIZE = 0x8000 };
  _Alignas(16) static uint8_t stack[STACK_SIZE];
  // It starts with all signals blocked: the program's handlers must not run on its small stack.
  uint64_t all = -1UL;
  uint64_t old = 0;
  CALL4(SYS_rt_sigprocmask, SIG_SETMASK, &all, &old, sizeof all);
  minibun_start_thread(stack + STACK_SIZE);
  CALL4(SYS_rt_sigprocmask, SIG_SETMASK, &old, 0, sizeof old);
}
/** Called before the program's own entry point, with the stack as the kernel set it up. Returns that entry point. */
__attribute__((used)) static uint64_t minibun_start(const uint64_t *stack) {
  uint64_t entry = (uint64_t)minibun_image - minibun_header.image_address + minibun_header.original_entry;
  const uint64_t *item = stack + 2 + stack[0]; // skip the arguments
  for (; *item; item++) {
    if (equal((const char *)*item, "MINIBUN=0")) return entry;
  }
  // There are no variables before this.
  long mapped = system_call(SYS_mmap, (uint64_t)minibun_data, (uint64_t)minibun_image - (uint64_t)minibun_data,
                            PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1UL, 0);
  if (mapped != (long)minibun_data) return entry;
  set_thread_local_size(find_thread_local_size(item + 1));
  frozen_memory()->hopeless = !open_memory();
  if (!prepare_frozen_memory(now_ns() ^ load64(random_bytes(item + 1)))) return entry;
  find_code();
  start_own_thread();
  return entry;
}
