// Compresses single pages of memory, so that any of them can be put back on its own.
#pragma once
#include <stdint.h>

#ifndef PAGE // tests set it
#ifdef __APPLE__
#define PAGE 16384UL
#else
#define PAGE 4096UL
#endif
#endif
#define PAGE_DOWN(x) ((uint64_t)(x) & ~(PAGE - 1))
#define PAGE_UP(x) PAGE_DOWN((uint64_t)(x) + PAGE - 1)

enum { WORD = 8 };
enum { MAX_PACKED = PAGE * 2, PACKER_SIZE = PAGE * 5 };

/** What compressing needs: PACKER_SIZE bytes, aligned like a pointer, which can go away in between. */
void prepare_packer(void *memory);
/** Returns the compressed size: PAGE if it wasn't worth it. *out needs room for MAX_PACKED bytes. */
uint32_t pack_page(void *memory, const uint8_t *page, uint8_t *out);

/** Must be called once, before the first unpack_page(). */
void prepare_unpacking(void);
/** Reads up to WORD bytes past the end of *in, and writes as many past the end of *page. */
void unpack_page(const uint8_t *in, uint32_t size, uint8_t *page);

int is_zero_page(const uint8_t *page);
static inline uint64_t load64(const uint8_t *p) {
  uint64_t value = 0;
  __builtin_memcpy(&value, p, sizeof value);
  return value;
}
