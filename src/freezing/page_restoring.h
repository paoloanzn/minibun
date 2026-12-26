// What is evicted, and how it comes back.
#pragma once
#include "../compression/page_codec.h"
#include "../target_program/memory_map.h"
#include "../target_program/threads.h"

#include <stdint.h>

enum { PAGE_BITS = 36, OFFSET_BITS = 27, MAX_ARCHIVE = 1 << OFFSET_BITS };
/** One compressed page. */
struct entry {
  uint64_t page : PAGE_BITS;
  uint64_t restored : 1;
  uint64_t offset : OFFSET_BITS;
};
/** The compressed pages. Kept for a while after waking up, because most pages will be the same next time. */
struct archive {
  struct entry *entries; // sorted
  uint64_t *hashes;      // of the contents, one per entry
  uint16_t *sizes;       // of the compressed data, one per entry. 0 for a page of zeros.
  uint8_t *data;
  uint64_t count, max_count, size, capacity;
  uint64_t area_size; // of all of the above, starting at `entries`. 0 if there is none.
};

#ifdef TRACE
#include <unistd.h>
static inline char *log_text(char *o, const char *s) {
  while (*s) *o++ = *s++;
  *o++ = ' ';
  return o;
}
static inline char *log_number(char *o, uint64_t v, unsigned base) {
  char d[24];
  int n = 0;
  do {
    d[n++] = "0123456789abcdef"[v % base];
    v /= base;
  } while (v);
  while (n) *o++ = d[--n];
  *o++ = ' ';
  return o;
}
static inline void log_line(const char *what, const char *name, uint64_t a, uint64_t b, uint64_t c, uint64_t d,
                            uint64_t e) {
  char line[256];
  char *o = log_text(line, what);
  o = log_number(o, now_ns() / 1000000, 10);
  o = log_text(o, name);
  o = log_number(o, a, 16);
  o = log_number(o, b, 16);
  o = log_number(o, c, 10);
  o = log_number(o, d, 10);
  o = log_number(o, e, 10);
  *o++ = '\n';
  write(2, line, (size_t)(o - line));
}
#define LOG(what, name, a, b, c, d, e)                                                                                 \
  log_line(what, name, (uint64_t)(a), (uint64_t)(b), (uint64_t)(c), (uint64_t)(d), (uint64_t)(e))
#else
#define LOG(...) (void)0
#endif
struct lock {
  int taken;
  uint32_t waiting; // program threads that want it
};
void take_lock(struct lock *lock);
/** For program threads: tells a freeze in progress that someone is waiting. */
void take_lock_urgently(struct lock *lock);
/** Lets the program's threads go first. */
void take_lock_patiently(struct lock *lock);
void release_lock(struct lock *lock);
int is_lock_wanted(const struct lock *lock);
int is_lock_taken(const struct lock *lock);

enum { MAX_REGIONS = 8192, SCRATCH_SIZE = PAGE_UP(MAX_PACKED + WORD) };
struct frozen_memory {
  struct lock lock;  // for everything here, and for all evicted pages
  uint8_t frozen;    // system calls and accesses to evicted pages are caught
  uint8_t hopeless;  // the system lacks something
  uint32_t number;   // of this freeze
  uint32_t wake_ups; // so far
  struct archive archive, previous;
  uint8_t *scratch; // room for one page, for whoever has the lock
  uint64_t hash_seed;
  uint64_t restored_pages; // one by one, since the last pass
  uint64_t tolerable;      // how many of them don't matter
  int touched;             // whether there are more than that
  uint64_t spent_ns;       // on demand paging since the last look at it
  uint64_t region_count;
  struct mapping regions[MAX_REGIONS]; // evicted address ranges, sorted
};
struct frozen_memory *frozen_memory(void);
/** Must be called first. The seed has to be random. Returns 0 if there is no memory. */
int prepare_frozen_memory(uint64_t seed);

// The caller of all of these holds the lock.

/** Returns 0 if that address isn't evicted. */
struct mapping *find_region(struct frozen_memory *f, uint64_t address);
/** Whether any of that is evicted. */
int is_frozen_range(struct frozen_memory *f, uint64_t start, uint64_t size);
/** The first one that isn't below `page`. */
struct entry *first_entry(const struct archive *a, uint64_t page);
void restore_page(struct frozen_memory *f, const struct mapping *region, uint64_t address);
void restore_range(struct frozen_memory *f, uint64_t start, uint64_t size);
/** The size of a string, which may be evicted itself. */
uint64_t text_size(struct frozen_memory *f, uint64_t start);
/** The program is about to discard this range, so it must read as zero from now on. */
void forget_range(struct frozen_memory *f, uint64_t start, uint64_t size);
/** Puts everything back. */
void wake(struct frozen_memory *f);
/** Only makes everything accessible, for when nothing is evicted yet. */
void thaw(struct frozen_memory *f);
/** Putting back page by page is only worth it for a few of them. */
void wake_if_expensive(struct frozen_memory *f);
/** A thread accessed memory that it can't. */
struct touch {
  uint64_t address, instruction;
  uint32_t thread;
};
/** Puts back what was touched. Returns 0 if this wasn't about evicted memory, but a mistake of the program. */
int restore_touched(struct frozen_memory *f, const struct touch *t);
