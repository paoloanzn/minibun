#include "page_eviction.h"

#include "../compression/page_codec.h"
#include "../interception/system_calls.h"
#include "../interception/touched_pages.h"
#include "../target_program/memory_map.h"
#include "../target_program/threads.h"
#include "page_restoring.h"

#include <stdint.h>
#include <string.h>
#include <sys/mman.h>

enum {
  BATCH_PAGES = 32 / (PAGE / 4096), // evict this many at once. The program may have to wait for one batch.
  SMALL_WINDOW = 128,               // address range to look at once, in pages, where there is something
#ifndef MINIBUN_EAGER
  GROWTH_PAGES = 8 / (PAGE / 4096), // look for new pages when there are more than this
#else
  GROWTH_PAGES = 0,
#endif
};

/** One pass over the program's memory. */
struct pass {
  struct memory_map *map;
  void *packer;
  int again;       // everything is evicted already, but some pages have come back
  int everywhere;  // and there are new ones
  uint64_t window; // how much of the address space to look at next, in pages
};
static struct memory_map *map_in_use; // while a freeze is in progress

int is_evicting(void) { return map_in_use != 0; }

// ---------------------------------------------------------------- what must stay

const struct mapping *mapping_at(const struct memory_map *map, uint64_t address) {
  for (uint32_t i = 0; i < map->mapping_count; i++) {
    if (address >= map->mappings[i].start && address < map->mappings[i].end) return &map->mappings[i];
  }
  return 0;
}
void pin(struct memory_map *map, uint64_t start, uint64_t end) {
  if (start >= end || map->pin_count == MAX_PINS) return;
  const struct range range = {PAGE_DOWN(start), PAGE_UP(end)};
  for (uint32_t i = map->pin_count; i-- > 0;) { // the same as one of the last, most of the time
    if (range.start >= map->pins[i].start && range.end <= map->pins[i].end) return;
  }
  map->pins[map->pin_count++] = range;
}
void keep_accessible(struct frozen_memory *f, struct range range) {
  if (range.end - range.start == TEXT) range.end = range.start + text_size(f, range.start);
  restore_range(f, range.start, range.end - range.start);
  if (!map_in_use || range.start == range.end) return;
  pin(map_in_use, range.start, range.end);
  if (map_in_use->pin_count == MAX_PINS) wake(f);
}

// ---------------------------------------------------------------- the archive

static struct entry make_entry(uint64_t address, int restored, uint64_t offset) {
  return (struct entry){.page = address / PAGE & ((1UL << PAGE_BITS) - 1),
                        .restored = restored != 0,
                        .offset = offset & ((1UL << OFFSET_BITS) - 1)};
}
/** Marks the end of the entries, so that nobody has to check the count. */
static void end_archive(struct archive *a) { a->entries[a->count] = make_entry(-1UL, 1, 0); }
static uint64_t mix(uint64_t a, uint64_t b) {
  unsigned __int128 product = (unsigned __int128)a * b;
  return (uint64_t)product ^ (uint64_t)(product >> 64);
}
/** With a random seed, different contents have a chance of about 1 in 2^64 to get the same one. */
static uint64_t hash_page(const uint8_t *page, uint64_t seed) {
  enum { PAIR = 2 * WORD };
  const uint64_t odd = 0xe7037ed1a0b428dbUL;
  uint64_t a = seed;
  uint64_t b = ~seed;
  for (const uint8_t *at = page; at < page + PAGE; at += PAIR) {
    a = mix(load64(at) ^ odd, load64(at + WORD) ^ a);
    at += PAIR;
    b = mix(load64(at) ^ odd, load64(at + WORD) ^ b);
  }
  return mix(a ^ odd, b);
}
/** The compressed size of a page that is the same as last time, or 0. Copies its data. */
static uint32_t reuse_packed(const struct archive *previous, uint64_t page, uint64_t hash, uint8_t *out) {
  if (!previous->area_size) return 0;
  const struct entry *e = first_entry(previous, page);
  if (e->page != page || previous->hashes[e - previous->entries] != hash) return 0;
  uint32_t size = previous->sizes[e - previous->entries];
  memcpy(out, previous->data + e->offset, size);
  return size;
}
/** Whether one more page fits. Nobody knows in advance how many there will be: the program may still touch new ones. */
static int has_room(const struct archive *a) {
  return a->count + 1 < a->max_count && a->size + (uint64_t)MAX_PACKED <= a->capacity;
}
/** Compresses one page. */
static void store_page(struct frozen_memory *f, void *packer, const struct mapping *m, uint64_t address) {
  const uint8_t *page = (const uint8_t *)address;
  struct archive *a = &f->archive;
  uint64_t hash = 0;
  uint32_t size = 0;
  // Pages that read as zero once given back need no data.
  if (!m->anonymous || !is_zero_page(page)) {
    hash = hash_page(page, f->hash_seed);
    size = reuse_packed(&f->previous, address / PAGE, hash, a->data + a->size);
    if (!size) size = pack_page(packer, page, a->data + a->size);
  }
  a->hashes[a->count] = hash;
  a->sizes[a->count] = (uint16_t)size;
  a->entries[a->count++] = make_entry(address, !size, a->size);
  a->size += size;
  end_archive(a);
}
static void insert_entry(struct archive *a, uint64_t index, uint64_t address) {
  const uint64_t later = a->count - index;
  memmove(&a->entries[index + 1], &a->entries[index], (later + 1) * sizeof *a->entries); // with the end
  memmove(&a->hashes[index + 1], &a->hashes[index], later * sizeof *a->hashes);
  memmove(&a->sizes[index + 1], &a->sizes[index], later * sizeof *a->sizes);
  a->entries[index] = make_entry(address, 1, a->size);
  a->hashes[index] = 0;
  a->sizes[index] = 0;
  a->count++;
}
/** Compresses a page that may have been evicted before. */
static void store_page_again(struct frozen_memory *f, void *packer, uint64_t address) {
  const uint8_t *page = (const uint8_t *)address;
  struct archive *a = &f->archive;
  struct entry *e = first_entry(a, address / PAGE);
  if (e->page != address / PAGE) insert_entry(a, (uint64_t)(e - a->entries), address);
  uint64_t index = (uint64_t)(e - a->entries);
  uint64_t hash = hash_page(page, f->hash_seed);
  if (!a->sizes[index] || hash != a->hashes[index]) {
    uint32_t size = pack_page(packer, page, f->scratch);
    if (size > a->sizes[index]) {
      *e = make_entry(address, 1, a->size);
      a->size += size;
    }
    memcpy(a->data + e->offset, f->scratch, size);
    a->sizes[index] = (uint16_t)size;
    a->hashes[index] = hash;
  }
  e->restored = 0;
}

static void free_archive(struct archive *a) {
  if (a->area_size) release(a->entries, a->area_size);
  *a = (struct archive){0};
}
/** Reserves room for that many pages. */
static int allocate_archive(struct archive *a, uint64_t pages) {
  uint64_t entries = pages * sizeof(struct entry);
  uint64_t hashes = pages * sizeof(uint64_t);
  uint64_t sizes = pages * sizeof(uint16_t);
  uint64_t capacity = min(pages * PAGE, MAX_ARCHIVE);
  uint64_t size = entries + hashes + sizes + capacity;
  uint8_t *area = allocate(size);
  if (!area) return 0;
  *a = (struct archive){.entries = (struct entry *)area, .area_size = size, .capacity = capacity, .max_count = pages};
  a->hashes = (uint64_t *)(area + entries);
  a->sizes = (uint16_t *)(area + entries + hashes);
  a->data = area + entries + hashes + sizes;
  end_archive(a);
  return 1;
}
/** As many pages as there can be. */
static uint64_t max_pages(void) {
  uint64_t all = 0;
  uint64_t file = 0;
  resident_pages(&all, &file);
  return (all - min(file, all) + 1024) * 2;
}
/** Pages that have changed leave holes, and there is room for more pages than there turned out to be. So once these add
 *  up, everything moves to a new archive. */
static void fill_holes(struct archive *a) {
  enum { HOLES_SHARE = 32, LISTS = 3, SPARE = 64 }; // at most one part in this many of the data
  uint64_t used = 0;
  for (uint64_t i = 0; i < a->count; i++) used += a->sizes[i];
  struct archive tidy;
  uint64_t holes = a->size - used + (a->max_count > a->count + SPARE ? LISTS * PAGE : 0);
  if (holes <= a->size / HOLES_SHARE || !allocate_archive(&tidy, a->count + SPARE)) return;
  for (; tidy.count < a->count; tidy.count++) {
    const struct entry *e = &a->entries[tidy.count];
    uint16_t size = a->sizes[tidy.count];
    memcpy(tidy.data + tidy.size, a->data + e->offset, size);
    tidy.entries[tidy.count] = make_entry(e->page * PAGE, e->restored, tidy.size);
    tidy.hashes[tidy.count] = a->hashes[tidy.count];
    tidy.sizes[tidy.count] = size;
    tidy.size += size;
  }
  end_archive(&tidy);
  free_archive(a);
  *a = tidy;
}
static void pin_archive(struct memory_map *map, const struct archive *a) {
  pin(map, (uint64_t)a->entries, (uint64_t)a->entries + a->area_size);
}
void forget_archive(void) {
  struct frozen_memory *f = frozen_memory();
  take_lock(&f->lock);
  if (!f->frozen) free_archive(&f->archive);
  release_lock(&f->lock);
}

// ---------------------------------------------------------------- evicting

/** The first part of [*start, end) that isn't pinned. */
static uint64_t unpinned_part(const struct memory_map *map, uint64_t *start, uint64_t end) {
  for (uint32_t i = 0; i < map->pin_count; i++) {
    if (*start >= map->pins[i].start && *start < map->pins[i].end) {
      *start = map->pins[i].end;
      i = -1U; // from the beginning
    }
  }
  for (uint32_t i = 0; i < map->pin_count; i++) {
    if (map->pins[i].start > *start) end = min(end, map->pins[i].start);
  }
  return end;
}
/** Gives back a range, except pages that weren't stored. */
static void drop_pages(const uint64_t *pages, uint64_t start, uint64_t count) {
  for (uint64_t i = 0; i < count; i++) {
    uint64_t first = i;
    while (i < count && !(pages[i] & PAGE_STAYS)) i++;
    if (i > first) discard(start + first * PAGE, (i - first) * PAGE);
  }
}
static int insert_region(struct frozen_memory *f, uint64_t index, struct mapping part) {
  struct mapping *before = index ? &f->regions[index - 1] : 0;
  if (before && before->end == part.start && before->protection == part.protection && before->system == part.system) {
    before->end = part.end;
    return 1;
  }
  if (f->region_count == MAX_REGIONS) return 0;
  memmove(&f->regions[index + 1], &f->regions[index], (f->region_count - index) * sizeof *f->regions);
  f->regions[index] = part;
  f->region_count++;
  return 1;
}
/** Adds an address range to the evicted ones, as far as it isn't there yet. Returns 0 if there is no room. */
static int add_region(struct frozen_memory *f, struct mapping part) {
  const uint64_t end = part.end;
  while (part.start < end) {
    uint64_t index = next_region(f, part.start);
    int is_last = index == f->region_count;
    uint64_t next_start = is_last ? end : f->regions[index].start;
    uint64_t next_end = is_last ? end : f->regions[index].end;
    part.end = min(next_start, end);
    if (part.start < part.end && !insert_region(f, index, part)) return 0;
    part.start = next_end;
  }
  return 1;
}
/** Compresses the private pages of a range, as listed in p->map->pages. */
static void store_range(struct frozen_memory *f, struct pass *p, const struct mapping *part) {
  for (uint64_t i = 0; i < (part->end - part->start) / PAGE; i++) {
    uint64_t page = part->start + i * PAGE;
    if (!(p->map->pages[i] & PAGE_PRIVATE)) continue;
    int stored = has_room(&f->archive);
    if (stored && p->again) store_page_again(f, p->packer, page);
    else if (stored) store_page(f, p->packer, part, page);
    if (!stored) p->map->pages[i] |= PAGE_STAYS; // nobody has a copy
  }
}
/** Evicts the resident pages of a range. */
static void evict_range(struct frozen_memory *f, struct pass *p, struct mapping part) {
  uint64_t size = part.end - part.start;
  if (!add_region(f, part)) return;
  // It is read by no one but us while we have the lock, unless a thread wakes up. Then it can go on reading. When it
  // writes, it gets SIGSEGV and waits for the lock.
  protect(part.start, size, PROT_READ);
  // Until now, pages could change from the file's to private ones.
  int known = read_pages(p->map, part.start, size / PAGE);
  if (known) store_range(f, p, &part);
  protect(part.start, size, PROT_NONE);
  if (known) drop_pages(p->map->pages, part.start, size / PAGE);
}

/** Finds what to evict at once in `count` pages of map->pages. The result counts pages from there too. */
static struct range find_resident(const uint64_t *pages, uint64_t count) {
  struct range batch = {0, 0};
  uint32_t found = 0;
  for (uint64_t i = 0; i < count && found < BATCH_PAGES; i++) {
    if (!(pages[i] & PAGE_RESIDENT)) continue;
    if (!found++) batch.start = i;
    batch.end = i + 1;
  }
  return batch;
}
/** Whether a page is still evicted. If it is resident all the same, then only because the kernel fills up to 16 KB
 *  around a page that is put back. It contains zeros, which nobody may see. */
static int is_evicted(const struct frozen_memory *f, uint64_t address) {
  const struct entry *e = first_entry(&f->archive, address / PAGE);
  return e->page == address / PAGE && !e->restored;
}
/** The first pages of a batch that are all resident, and either all evicted or all put back. */
static struct range similar_part(const struct frozen_memory *f, const struct pass *p, uint64_t start,
                                 struct range batch) {
  int evicted = is_evicted(f, start + batch.start * PAGE);
  uint64_t end = batch.start;
  while (end < batch.end && (p->map->pages[end] & PAGE_RESIDENT) && is_evicted(f, start + end * PAGE) == evicted) end++;
  return (struct range){batch.start, end};
}
static struct range choose_batch(const struct frozen_memory *f, const struct pass *p, uint64_t start, uint64_t count,
                                 int anonymous) {
  struct range batch = find_resident(p->map->pages, count);
  if (p->again) {
    batch = similar_part(f, p, start, batch);
  } else if (!anonymous) {
    // Include what isn't resident, or the kernel reads that from the file whenever something close to it is touched.
    batch.start = 0;
    if (batch.end < BATCH_PAGES) batch.end = min(count, BATCH_PAGES);
  }
  return batch;
}
/** Looks at the part of mapping `m` from `start`, evicts at most one batch of it, and returns where to go on. */
static uint64_t evict_batch(struct frozen_memory *f, struct pass *p, const struct mapping *m, uint64_t start) {
  uint64_t end = unpinned_part(p->map, &start, m->end);
  if (start >= m->end) return m->end;
  uint64_t count = min((end - start) / PAGE, p->window);
  if (!read_pages(p->map, start, count)) return m->end;
  struct range batch = choose_batch(f, p, start, count, m->anonymous);
  p->window = batch.end ? SMALL_WINDOW : PAGE_WINDOW;
  if (!batch.end) return start + count * PAGE;
  struct mapping part = *m;
  part.start = start + batch.start * PAGE;
  part.end = start + batch.end * PAGE;
  int evicted = p->again && is_evicted(f, part.start);
  // Libraries of the system may have unmapped evicted pages, and something else is there now.
  if (evicted && m->system) forget_range(f, part.start, part.end - part.start);
  if (evicted && !m->system) discard(part.start, part.end - part.start);
  else evict_range(f, p, part);
  return part.end;
}
/** Returns 0 if the program woke up meanwhile. */
static int evict_mapping(struct frozen_memory *f, struct pass *p, struct mapping m) {
  for (uint64_t at = m.start; at < m.end;) {
    take_lock_patiently(&f->lock);
    int frozen = f->frozen;
    if (frozen) at = evict_batch(f, p, &m, at);
    release_lock(&f->lock);
    if (!frozen) return 0;
  }
  return 1;
}
/** Stops all threads or lets them go on, unless it is so already. Returns whether they are stopped. */
static int set_paused(struct memory_map *map, int wanted, int paused) {
  if (wanted && !paused) return pause_threads(map);
  if (paused && !wanted) resume_threads();
  return wanted;
}
/** Returns 0 if the program woke up meanwhile. */
static int evict_all(struct frozen_memory *f, struct pass *p, const struct mapping *mappings, uint64_t count) {
  int paused = 0;
  int frozen = 1;
  for (uint64_t i = 0; i < count && frozen; i++) {
    paused = set_paused(p->map, mappings[i].system, paused);
    if (paused || !mappings[i].system) frozen = evict_mapping(f, p, mappings[i]);
  }
  set_paused(p->map, 0, paused);
  return frozen;
}

// ---------------------------------------------------------------- freezing

/** Gets ready for a freeze. From here on, `frozen` is set, though nothing is evicted yet. */
static int begin_freeze(struct frozen_memory *f) {
  free_archive(&f->previous);
  f->previous = f->archive;
  if (!allocate_archive(&f->archive, max_pages())) return 0;
  f->spent_ns = 0;
  f->number++;
  f->frozen = 1;
  return 1;
}
/** What we need ourselves. */
static void pin_ours(struct frozen_memory *f, const struct pass *p) {
  pin(p->map, (uint64_t)p->packer, (uint64_t)p->packer + PACKER_SIZE);
  pin(p->map, (uint64_t)f->scratch, (uint64_t)f->scratch + SCRATCH_SIZE);
  pin_archive(p->map, &f->archive);
  pin_archive(p->map, &f->previous);
}
/** Everything before the first page can go. The caller holds the lock, but it is released in between. Returns 0 if the
 *  program isn't as quiet as it seemed. */
static int prepare_freeze(struct frozen_memory *f, const struct pass *p) {
  if (!read_mappings(p->map)) return 0;
  if (!p->again) {
    catch_touched_pages(); // each time: the program may have installed handlers since
    catch_system_calls();
    if (!begin_freeze(f)) return 0;
    release_lock(&f->lock);
    int ready = stop_threads(p->map, f->number);
    take_lock(&f->lock);
    // The threads may have changed something until they took part.
    if (!ready || !f->frozen || !read_mappings(p->map)) return 0;
  }
  pin_ours(f, p);
  return pin_threads(p->map, f->number, p->again);
}
/** Pages that the program touched for the first time since everything was evicted. The system's memory isn't ours to
 *  follow: its libraries may have replaced some of it. */
static int evict_new(struct frozen_memory *f, struct pass *p) {
  uint32_t kept = 0;
  for (uint32_t i = 0; i < p->map->mapping_count; i++) {
    if (!p->map->mappings[i].system) p->map->mappings[kept++] = p->map->mappings[i];
  }
  p->map->mapping_count = kept;
  return evict_all(f, p, p->map->mappings, kept);
}
static int run_pass(struct frozen_memory *f, struct pass *p) {
  take_lock(&f->lock);
  p->again = f->frozen;
  map_in_use = p->map;
  const uint64_t restored = f->restored_pages;
  f->restored_pages = 0;
  __atomic_store_n(&f->touched, 0, __ATOMIC_RELAXED);
  int done = prepare_freeze(f, p);
  if (!done && !p->again && f->frozen) thaw(f);
  release_lock(&f->lock);
  if (done && p->again) done = evict_all(f, p, f->regions, f->region_count);
  else if (done) done = evict_all(f, p, p->map->mappings, p->map->mapping_count);
  if (done && p->again && p->everywhere) done = evict_new(f, p);
  take_lock(&f->lock);
  map_in_use = 0;
  if (!done) { // they are still there
    f->restored_pages += restored;
    __atomic_store_n(&f->touched, f->restored_pages > f->tolerable, __ATOMIC_RELAXED);
  }
  free_archive(&f->previous);
  if (f->frozen) fill_holes(&f->archive);
  discard((uint64_t)f->scratch, SCRATCH_SIZE);
  release_lock(&f->lock);
  return done;
}
/** Finding new pages takes a while, so it is only done when there is more memory in use than after the last time. */
static uint64_t least_pages;
static int has_grown(const struct pass *p) {
  uint64_t all = 0;
  uint64_t file = 0;
  resident_pages(&all, &file);
  uint64_t now = all - min(file, all);
  if (!p->again || p->everywhere || now < least_pages) least_pages = now;
  return now > least_pages + GROWTH_PAGES;
}
int freeze(void) {
  static int grown;
  struct pass p = {
      .map = open_memory_map(), .packer = allocate(PACKER_SIZE), .everywhere = grown, .window = PAGE_WINDOW};
  int done = 0;
  if (p.map && p.packer) {
    prepare_packer(p.packer);
    done = run_pass(frozen_memory(), &p);
  }
  if (p.packer) release(p.packer, PACKER_SIZE);
  if (p.map) close_memory_map(p.map);
  if (done) grown = has_grown(&p);
  return done;
}
