#include "memory_map_linux.h"

#include "../compression/page_codec.h"
#include "../interception/system_calls_linux.h"
#include "../startup/entry_point.h"
#include "memory_map.h"

#include <fcntl.h>
#include <stdint.h>
#include <stdnoreturn.h>
#include <sys/mman.h>
#include <sys/syscall.h>

static int memory_file; // /proc/self/mem, through which even inaccessible memory can be changed
static int tracker;     // -1 if there is none

// ---------------------------------------------------------------- reading /proc

void open_reader(struct reader *r, const char *path) {
  r->file = CALL2(SYS_open, path, O_CLOEXEC);
  r->size = r->at = 0;
}
void close_reader(struct reader *r) {
  if (r->file >= 0) CALL1(SYS_close, r->file);
}
/** The next character without going past it, or -1. */
static int peek(struct reader *r) {
  if (r->at == r->size) {
    long size = r->file < 0 ? 0 : CALL3(SYS_read, r->file, r->buffer, sizeof r->buffer);
    if (size <= 0) return -1;
    r->size = (uint32_t)size;
    r->at = 0;
  }
  // NOLINTNEXTLINE(clang-analyzer-core.uninitialized.UndefReturn): it can't see that the kernel has filled it
  return r->buffer[r->at];
}
/** The next character, or -1. */
static int next(struct reader *r) {
  int c = peek(r);
  if (c >= 0) r->at++;
  return c;
}
int digit(int c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  return -1;
}
uint64_t next_number(struct reader *r, uint32_t base, int *end) {
  uint64_t value = 0;
  for (;;) {
    int c = next(r);
    int d = digit(c);
    if (d >= 0) value = value * base + (uint64_t)d;
    else if (c != 'x') {
      *end = c;
      return value;
    }
  }
}
int skip_to(struct reader *r, int wanted) {
  int c = next(r);
  while (c >= 0 && c != wanted) c = next(r);
  return c;
}

void open_thread_file(struct reader *r, uint32_t id, const char *file) {
  enum { MAX_DIGITS = 10 };
  char path[64] = "/proc/self/task/";
  char digits[MAX_DIGITS];
  uint32_t length = 0;
  uint32_t count = 0;
  for (; id; id /= 10) digits[count++] = (char)('0' + id % 10);
  while (path[length]) length++;
  while (count) path[length++] = digits[--count];
  while (*file) path[length++] = *file++;
  path[length] = 0;
  open_reader(r, path);
}

void resident_pages(uint64_t *all, uint64_t *file) {
  struct reader r;
  int c = 0;
  open_reader(&r, "/proc/self/statm");
  next_number(&r, 10, &c);
  *all = next_number(&r, 10, &c);
  *file = next_number(&r, 10, &c);
  close_reader(&r);
}

// ---------------------------------------------------------------- mappings

/** What else a line of /proc/self/maps says: whether it is shared, how the name starts, and how the part of it in
 *  brackets starts, if there is one. */
struct line {
  int shared, name, kind;
};
static int next_mapping(struct reader *r, struct mapping *m, struct line *line) {
  int c = 0;
  m->start = next_number(r, 16, &c);
  if (c != '-') return 0;
  m->end = next_number(r, 16, &c);
  m->protection = next(r) == 'r' ? PROT_READ : 0;
  m->protection |= next(r) == 'w' ? PROT_WRITE : 0;
  m->protection |= next(r) == 'x' ? PROT_EXEC : 0;
  line->shared = next(r) != 'p';
  next(r);
  next_number(r, 16, &c); // offset
  skip_to(r, ' ');        // device
  m->anonymous = next_number(r, 10, &c) == 0;
  while (c == ' ') c = next(r);
  line->name = c;
  line->kind = 0;
  for (; c >= 0 && c != '\n'; c = next(r)) {
    if (c == '[' && !line->kind) line->kind = c = next(r);
  }
  return 1;
}

const struct mapping *mapping_at(const struct memory_map *map, uint64_t address) {
  for (uint32_t i = 0; i < map->mapping_count; i++) {
    if (address >= map->mappings[i].start && address < map->mappings[i].end) return &map->mappings[i];
  }
  return 0;
}
/** Whether the program may have something here that can be evicted. */
static int is_private_memory(const struct mapping *m, const struct line *line) {
  return !line->shared && line->kind != 'v' /* [vdso] and so on */ && (m->protection & PROT_READ);
}
int read_mappings(struct memory_map *map) {
  struct reader r;
  struct mapping m = {0};
  struct line line = {0};
  uint64_t guard_end = 0;
  int fine = 1;
  map->mapping_count = 0;
  open_reader(&r, "/proc/self/maps");
  while (fine && next_mapping(&r, &m, &line)) {
    m.guarded = m.start == guard_end || line.kind == 's' /* [stack] */;
    if (!m.protection) guard_end = m.end;
    // The kernel accesses the buffers of [io_uring] at any time.
    fine = !(line.kind == 'i' && line.shared) && map->mapping_count < MAX_MAPPINGS;
    if (fine && is_private_memory(&m, &line)) map->mappings[map->mapping_count++] = m;
  }
  close_reader(&r);
  return fine;
}

void pin(struct memory_map *map, uint64_t start, uint64_t end) {
  if (start >= end || map->pin_count == MAX_PINS) return;
  map->pins[map->pin_count++] = (struct range){PAGE_DOWN(start), PAGE_UP(end)};
}
/** Programs can ask the kernel to never let memory become executable again (PR_SET_MDWE). Then code can't be made
 *  inaccessible for a while, and stays as it is. */
void pin_locked_code(struct memory_map *map) {
  const long get_policy = 66; // PR_GET_MDWE. Older kernels don't know it, and return an error.
  const long refuse_gain = 1; // PR_MDWE_REFUSE_EXEC_GAIN
  long policy = CALL5(SYS_prctl, get_policy, 0, 0, 0, 0);
  if (is_error(policy) || !(policy & refuse_gain)) return;
  for (uint32_t i = 0; i < map->mapping_count; i++) {
    const struct mapping *m = &map->mappings[i];
    if (m->protection & PROT_EXEC) pin(map, m->start, m->end);
  }
}

struct memory_map *open_memory_map(void) {
  struct memory_map *map = allocate(sizeof *map);
  if (!map) return 0;
  map->page_file = (int)CALL2(SYS_open, "/proc/self/pagemap", O_CLOEXEC);
  if (map->page_file >= 0) return map;
  release(map, sizeof *map);
  return 0;
}
void close_memory_map(struct memory_map *map) {
  CALL1(SYS_close, map->page_file);
  release(map, sizeof *map);
}
int read_pages(struct memory_map *map, uint64_t start, uint64_t count) {
  enum { PRESENT = 63, SWAPPED = 62, FROM_FILE = 61 };
  long size = (long)(count * sizeof *map->pages);
  if (CALL4(SYS_pread64, map->page_file, map->pages, size, start / PAGE * sizeof *map->pages) != size) return 0;
  for (uint64_t i = 0; i < count; i++) {
    uint64_t page = map->pages[i];
    if (!page) continue; // most of a large reservation
    uint64_t resident = page >> PRESENT & 1;
    uint64_t private = resident & ~(page >> FROM_FILE);
    map->pages[i] = resident * PAGE_RESIDENT | private * PAGE_PRIVATE | (page >> SWAPPED & 1) * PAGE_STAYS;
  }
  return 1;
}

// ---------------------------------------------------------------- changing memory

void *allocate(uint64_t size) {
  long area =
      system_call(SYS_mmap, 0, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1UL, 0);
  return is_error(area) ? 0 : (void *)area;
}
void release(void *memory, uint64_t size) { CALL2(SYS_munmap, memory, size); }

noreturn static void die(void) {
  static const char message[] = "minibun: can't restore a memory page\n";
  CALL3(SYS_write, 2, message, sizeof message - 1);
  for (;;) CALL1(SYS_exit_group, 134);
}
void protect(uint64_t start, uint64_t size, uint32_t protection) {
  if (CALL3(SYS_mprotect, start, size, protection)) die();
}
void fill_page(uint64_t address, const uint8_t *page) {
  if (!copy_out(address, page, PAGE)) die();
}
void discard(uint64_t start, uint64_t size) { CALL3(SYS_madvise, start, size, MADV_DONTNEED); }
int copy_in(void *to, uint64_t from, uint64_t size) {
  return CALL4(SYS_pread64, memory_file, to, size, from) == (long)size;
}
int copy_out(uint64_t to, const void *from, uint64_t size) {
  return CALL4(SYS_pwrite64, memory_file, from, size, to) == (long)size;
}

/** Moves a file descriptor out of the way: programs expect theirs to start at 3. */
static int move_high(long file) {
  if (file < 0) return -1;
  long high = CALL3(SYS_fcntl, file, F_DUPFD_CLOEXEC, 512);
  CALL1(SYS_close, file);
  return (int)high;
}
/** Changing an inaccessible page through /proc/self/mem is what everything relies on. Some systems forbid it. */
static int can_fill(void) {
  _Alignas(PAGE) static uint8_t scratch[PAGE];
  const uint8_t value = 42;
  if (CALL3(SYS_mprotect, scratch, PAGE, PROT_NONE)) return 0;
  int written = copy_out((uint64_t)scratch, &value, 1);
  CALL3(SYS_mprotect, scratch, PAGE, PROT_READ | PROT_WRITE);
  int fine = written && *(volatile uint8_t *)scratch == value;
  discard((uint64_t)scratch, PAGE);
  return fine;
}
/** The kernel maps 16 pages around each one touched, but not where writes are tracked. So ask for that, of the kind
 *  that needs no handler (Linux 6.7). Without it, a few more pages than needed stay resident. */
static int open_tracker(void) {
  enum { USER_MODE_ONLY = 1, API = 0xaa, WP_ASYNC = 1 << 15 };
  int file = move_high(CALL1(SYS_userfaultfd, O_CLOEXEC | USER_MODE_ONLY));
  uint64_t api[3] = {API, WP_ASYNC, 0};
  if (file < 0 || !CALL3(SYS_ioctl, file, 0xc018aa3f /* UFFDIO_API */, api)) return file;
  CALL1(SYS_close, file);
  return -1;
}
int open_memory(void) {
  memory_file = move_high(CALL2(SYS_open, "/proc/self/mem", O_RDWR | O_CLOEXEC));
  tracker = open_tracker();
  return memory_file >= 0 && can_fill();
}

// ---------------------------------------------------------------- code

enum { MAX_CODE = 64 };
static struct range code[MAX_CODE];
static uint32_t code_count;

void track_code(int on) {
  for (uint32_t i = 0; i < code_count && tracker >= 0; i++) {
    uint64_t argument[4] = {code[i].start, code[i].end - code[i].start, 2 /* WP */, 0};
    CALL3(SYS_ioctl, tracker, on ? 0xc020aa00 /* UFFDIO_REGISTER */ : 0x8010aa01 /* UFFDIO_UNREGISTER */, argument);
  }
}
void drop_code(void) {
  for (uint32_t i = 0; i < code_count; i++) {
    CALL3(SYS_madvise, code[i].start, code[i].end - code[i].start, MADV_DONTNEED);
  }
}
static int has_private_pages(struct memory_map *map, const struct mapping *m) {
  for (uint64_t start = m->start; start < m->end; start += PAGE_WINDOW * PAGE) {
    uint64_t count = min(PAGE_WINDOW, (m->end - start) / PAGE);
    if (!read_pages(map, start, count)) return 1;
    for (uint64_t i = 0; i < count; i++) {
      if (map->pages[i] & PAGE_PRIVATE) return 1;
    }
  }
  return 0;
}
/** Everything mapped from a file that nobody writes to. Programs may map more of it later. */
void find_code(void) {
  struct reader r;
  struct mapping m;
  struct line line;
  struct memory_map *map = open_memory_map();
  if (!map) return;
  code_count = 0;
  open_reader(&r, "/proc/self/maps");
  while (code_count < MAX_CODE && next_mapping(&r, &m, &line)) {
    int constant = line.name == '/' && (m.protection & PROT_READ) && !(m.protection & PROT_WRITE);
    if (!constant || m.start == (uint64_t)minibun_image) continue;
    // Private pages mean that the dynamic linker has written to it.
    if (has_private_pages(map, &m)) continue;
    code[code_count++] = (struct range){m.start, m.end};
    CALL3(SYS_madvise, m.start, m.end - m.start, MADV_NOHUGEPAGE); // or touching one byte brings in 2 MB
  }
  close_reader(&r);
  close_memory_map(map);
}
