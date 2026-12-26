// While pages are evicted, a system call would fail where the program itself would be sent a signal. So system calls
// are caught too, and what they are about to access is put back first.
#pragma once
#include "../target_program/memory_map.h"

#include <stdint.h>

/** Must be called before each freeze: the program may have installed signal handlers since. */
void catch_system_calls(void);

/** Argument number `argument` points to `size` bytes, times argument number `count` if that isn't NONE. TEXT is a
 *  size too: that of a string, which is at most that long. */
struct access {
  uint8_t argument, count;
  uint16_t size;
};
enum { NONE = 255, TIME = 16, ADDRESS = 128, STATUS = 144, TEXT = 0xffff, MAX_POINTERS = 4 };
/** Empty if the argument isn't in use. */
static inline struct range accessed_range(const struct access *a, const uint64_t *arguments) {
  const uint64_t address_end = 1UL << 47; // the kernel refuses anything above
  uint64_t start = arguments[a->argument];
  uint64_t size = a->count == NONE ? a->size : (uint64_t)a->size * (uint32_t)arguments[a->count];
  if (!start || !size || start >= address_end - size) return (struct range){0, 0};
  return (struct range){start, start + size};
}
