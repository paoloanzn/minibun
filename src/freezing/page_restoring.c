#include "page_restoring.h"

#include "../compression/page_codec.h"
#include "../target_program/memory_map.h"
#include "../target_program/threads.h"

#include <stdint.h>

enum {
  WAKE_PAGE_NS = 10000 * (PAGE / 4096), // estimated cost per page of putting everything back
  MIN_WAKE_PAGES = 512 / (PAGE / 4096),
  FAULT_NS = 11000, // and of putting back one page on demand
};

/** The last accesses that didn't look like ours, one per thread. */
enum { SLOTS = 16 };
static struct {
  struct touch touch;
  uint32_t wake_ups;
} seen[SLOTS];
static struct frozen_memory memory; // after everything else, because most of it is never used

void take_lock(struct lock *lock) {
  int expected = 0;
  if (__atomic_compare_exchange_n(&lock->taken, &expected, 1, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return;
  while (__atomic_exchange_n(&lock->taken, 2, __ATOMIC_ACQUIRE)) wait_while(&lock->taken, 2);
}
void release_lock(struct lock *lock) {
  if (__atomic_exchange_n(&lock->taken, 0, __ATOMIC_RELEASE) == 2) wake_waiter(&lock->taken);
}
void take_lock_urgently(struct lock *lock) {
  __atomic_fetch_add(&lock->waiting, 1, __ATOMIC_SEQ_CST);
  take_lock(lock);
  __atomic_fetch_sub(&lock->waiting, 1, __ATOMIC_SEQ_CST);
}
int is_lock_taken(const struct lock *lock) { return __atomic_load_n(&lock->taken, __ATOMIC_SEQ_CST) != 0; }
int is_lock_wanted(const struct lock *lock) { return __atomic_load_n(&lock->waiting, __ATOMIC_SEQ_CST) != 0; }
void take_lock_patiently(struct lock *lock) {
  const uint64_t pause = 20 * US;
  while (is_lock_wanted(lock)) sleep_ns(pause);
  take_lock(lock);
}

struct frozen_memory *frozen_memory(void) { return &memory; }
int prepare_frozen_memory(uint64_t seed) {
  struct frozen_memory *f = frozen_memory();
  prepare_unpacking();
  f->hash_seed = seed;
  f->scratch = allocate(SCRATCH_SIZE);
  return f->scratch != 0;
}

/** The index of the first region that ends after `address`. */
static uint64_t next_region(const struct frozen_memory *f, uint64_t address) {
  uint64_t low = 0;
  uint64_t high = f->region_count;
  while (low < high) {
    uint64_t middle = (low + high) / 2;
    if (address >= f->regions[middle].end) low = middle + 1;
    else high = middle;
  }
  return low;
}
struct mapping *find_region(struct frozen_memory *f, uint64_t address) {
  uint64_t i = next_region(f, address);
  return i < f->region_count && f->regions[i].start <= address ? &f->regions[i] : 0;
}
int is_frozen_range(struct frozen_memory *f, uint64_t start, uint64_t size) {
  uint64_t i = next_region(f, start);
  return i < f->region_count && f->regions[i].start < start + size;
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
  unpack_page(f->archive.data + e->offset, f->archive.sizes[e - f->archive.entries], f->scratch);
  fill_page(e->page * PAGE, f->scratch);
  e->restored = 1;
}
void restore_page(struct frozen_memory *f, const struct mapping *region, uint64_t address) {
  struct entry *e = first_entry(&f->archive, address / PAGE);
  if (e->page == address / PAGE) refill(f, e); // there is always one more entry than counted
  reopen(PAGE_DOWN(address), PAGE, region->protection);
  f->spent_ns += FAULT_NS;
  if (++f->restored_pages > f->tolerable && !__atomic_exchange_n(&f->touched, 1, __ATOMIC_RELAXED))
    wake_waiter(&f->touched);
}
uint64_t text_size(struct frozen_memory *f, uint64_t start) {
  uint64_t at = start;
  while (at < start + PAGE) {
    uint64_t length = PAGE - at % PAGE;
    restore_range(f, at, length);
    if (!copy_in(f->scratch, at, length)) break;
    for (uint64_t i = 0; i < length; i++, at++) {
      if (!f->scratch[i]) return at - start + 1;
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
  LOG("@w", "wake", 0, 0, f->restored_pages, f->archive.count, f->spent_ns / 1000);
  for (uint64_t i = 0; i < f->archive.count; i++) refill(f, &f->archive.entries[i]);
  thaw(f);
}
void thaw(struct frozen_memory *f) {
  for (uint64_t i = 0; i < f->region_count; i++) {
    const struct mapping *m = &f->regions[i];
    reopen(m->start, m->end - m->start, m->protection);
  }
  f->region_count = 0;
  f->frozen = 0;
  f->wake_ups++;
  release_threads();
}
void wake_if_expensive(struct frozen_memory *f) {
  if (f->spent_ns > max(f->archive.count, MIN_WAKE_PAGES) * WAKE_PAGE_NS) wake(f);
}
/** Another thread may have put the page back between the fault and here. So a fault that isn't ours is tried once
 *  more, before we believe it. */
static int seen_before(const struct touch *t, uint32_t wake_ups) {
  uint32_t slot = t->thread % SLOTS;
  const struct touch *last = &seen[slot].touch;
  int same = last->thread == t->thread && last->address == t->address && last->instruction == t->instruction &&
             seen[slot].wake_ups == wake_ups;
  seen[slot].touch = *t;
  seen[slot].wake_ups = wake_ups;
  return same;
}
int restore_touched(struct frozen_memory *f, const struct touch *t) {
  const struct mapping *region = f->frozen ? find_region(f, t->address) : 0;
  if (region) {
    LOG("@t", region->system ? "system" : "heap", t->address, t->instruction, 0, 0, 0);
    restore_page(f, region, t->address);
    wake_if_expensive(f);
    return 1;
  }
  if (f->wake_ups && !seen_before(t, f->wake_ups)) return 1;
  wake(f); // the program's handler may not expect to be interrupted by another fault
  return 0;
}
