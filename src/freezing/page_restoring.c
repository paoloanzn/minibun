#include "page_restoring.h"

#include "../compression/page_codec.h"
#include "../target_program/memory_map.h"
#include "../target_program/threads.h"

#include <stdint.h>

enum {
  WAKE_PAGE_NS = 10000, // estimated cost per page of putting everything back
  MIN_WAKE_PAGES = 512,
  FAULT_NS = 11000, // and of putting back one page on demand
};

static uint8_t contents[PAGE + WORD]; // for one at a time, by whoever has the lock

struct frozen_memory *frozen_memory(void) {
  static struct frozen_memory memory;
  return &memory;
}
int prepare_frozen_memory(uint64_t seed) {
  struct frozen_memory *f = frozen_memory();
  prepare_unpacking();
  f->hash_seed = seed;
  f->regions = allocate(MAX_REGIONS * sizeof *f->regions);
  return f->regions != 0;
}

struct mapping *find_region(struct frozen_memory *f, uint64_t address) {
  uint64_t low = 0;
  uint64_t high = f->region_count;
  while (low < high) {
    uint64_t middle = (low + high) / 2;
    if (address >= f->regions[middle].end) low = middle + 1;
    else high = middle;
  }
  return low < f->region_count && f->regions[low].start <= address ? &f->regions[low] : 0;
}
struct entry *first_entry(const struct archive *a, uint64_t page) {
  uint64_t low = 0;
  uint64_t high = a->count;
  while (low < high) {
    uint64_t middle = (low + high) / 2;
    if (a->entries[middle].page < page) low = middle + 1;
    else high = middle;
  }
  return &a->entries[low];
}

/** Fills a page that is still inaccessible to everyone else, so nobody can see it half done. */
static void refill(struct frozen_memory *f, struct entry *e) {
  if (e->restored) return;
  unpack_page(f->archive.data + e->offset, f->archive.sizes[e - f->archive.entries], contents);
  fill_page(e->page * PAGE, contents);
  e->restored = 1;
}
void restore_page(struct frozen_memory *f, const struct mapping *region, uint64_t address) {
  struct entry *e = first_entry(&f->archive, address / PAGE);
  if (e->page == address / PAGE) refill(f, e); // there is always one more entry than counted
  protect(PAGE_DOWN(address), PAGE, region->protection);
  f->spent_ns += FAULT_NS;
  f->restored_pages++;
}
uint64_t text_size(struct frozen_memory *f, uint64_t start) {
  uint64_t at = start;
  while (at < start + PAGE) {
    uint64_t length = PAGE - at % PAGE;
    restore_range(f, at, length);
    if (!copy_in(contents, at, length)) break;
    for (uint64_t i = 0; i < length; i++, at++) {
      if (!contents[i]) return at - start + 1;
    }
  }
  return at - start;
}
void restore_range(struct frozen_memory *f, uint64_t start, uint64_t size) {
  if (!size || start + size < start) return;
  for (uint64_t page = PAGE_DOWN(start); page < start + size; page += PAGE) {
    const struct mapping *region = find_region(f, page);
    if (region) restore_page(f, region, page);
  }
}
void forget_range(struct frozen_memory *f, uint64_t start, uint64_t size) {
  for (struct entry *e = first_entry(&f->archive, start / PAGE); e->page < PAGE_UP(start + size) / PAGE; e++)
    e->restored = 1;
}

void wake(struct frozen_memory *f) {
  if (!f->frozen) return;
  for (uint64_t i = 0; i < f->archive.count; i++) refill(f, &f->archive.entries[i]);
  thaw(f);
}
void thaw(struct frozen_memory *f) {
  for (uint64_t i = 0; i < f->region_count; i++) {
    const struct mapping *m = &f->regions[i];
    protect(m->start, m->end - m->start, m->protection);
  }
  f->region_count = 0;
  f->frozen = 0;
  f->wake_ups++;
  release_threads();
}
void wake_if_expensive(struct frozen_memory *f) {
  if (f->spent_ns > max(f->archive.count, MIN_WAKE_PAGES) * WAKE_PAGE_NS) wake(f);
}
