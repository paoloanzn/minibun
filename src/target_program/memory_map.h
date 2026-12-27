// The memory of the program we are in: what there is, and what can be done with it.
#pragma once
#include "../compression/page_codec.h"

#include <stdint.h>

struct range {
  uint64_t start, end;
};
/** A mapping, or the part of one that is evicted. */
struct mapping {
  uint64_t start, end;
  uint32_t protection;
  uint8_t anonymous; // pages read as zero once given back
  uint8_t guarded;   // nothing can grow or merge into it from below
  uint8_t system;    // libraries of the system change it without asking us, so all threads have to be stopped
};

enum { MAX_MAPPINGS = 2048, MAX_PINS = 1536, PAGE_WINDOW = 4096 };
/** What is known about a page. */
enum { PAGE_RESIDENT = 1, PAGE_PRIVATE = 2, PAGE_STAYS = 4 };
/** Only needed while freezing, then given back. */
struct memory_map {
  struct mapping mappings[MAX_MAPPINGS]; // the private ones, sorted
  struct range pins[MAX_PINS];           // what must stay
  uint64_t pages[PAGE_WINDOW];           // of the range read last
  uint32_t mapping_count, pin_count;
  int page_file;
};
/** With our own memory pinned. Returns 0 if it fails. */
struct memory_map *open_memory_map(void);
void close_memory_map(struct memory_map *map);
/** Lists the private mappings. Returns 0 if there is anything we can't deal with. */
int read_mappings(struct memory_map *map);
const struct mapping *mapping_at(const struct memory_map *map, uint64_t address);
/** Fills map->pages. Returns 0 if it fails. */
int read_pages(struct memory_map *map, uint64_t start, uint64_t count);
void pin(struct memory_map *map, uint64_t start, uint64_t end);
/** Resident pages: all, and those from files. */
void resident_pages(uint64_t *all, uint64_t *file);

/** Must be called first. Returns 0 if the system doesn't let us put pages back. */
int open_memory(void);
/** Returns 0 if there is no memory. */
void *allocate(uint64_t size);
void release(void *memory, uint64_t size);
/** These two end the program if they fail, because it would go on with wrong data. */
void protect(uint64_t start, uint64_t size, uint32_t protection);
/** The same for a range that is evicted, except what isn't there any more. */
void reopen(uint64_t start, uint64_t size, uint32_t protection);
void fill_page(uint64_t address, const uint8_t *page);
/** Gives back an inaccessible range. It reads as zero from now on, or as what is in the file. */
void discard(uint64_t start, uint64_t size);
/** Copy memory that the program gave us the address of. That may be wrong, so don't access it directly. */
int copy_in(void *to, uint64_t from, uint64_t size);
int copy_out(uint64_t to, const void *from, uint64_t size);

/** Code pages, which the system can read from their file again: finds them, gives them back, and avoids that more come
 *  back than are used. */
void find_code(void);
void drop_code(void);
void track_code(int on);
#ifdef __APPLE__
struct mach_header_64;
struct segment_command_64;
typedef void use_segment(const struct segment_command_64 *segment, uint64_t start, void *context);
/** Goes through the segments of the program or of a library. */
void for_each_segment(const struct mach_header_64 *header, use_segment *use, void *context);
/** The same for what else can be read again, as of the last read_mappings(). All threads must be stopped. */
void drop_clean_pages(const struct memory_map *map);
#endif

static inline uint64_t min(uint64_t a, uint64_t b) { return a < b ? a : b; }
static inline uint64_t max(uint64_t a, uint64_t b) { return a > b ? a : b; }
