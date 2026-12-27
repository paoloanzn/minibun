#include "../compression/page_codec.h"
#include "../freezing/page_restoring.h"
#include "../startup/entry_point.h"
#include "memory_map.h"
#include "threads.h"

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <libproc.h>
#include <mach-o/dyld.h>
#include <mach-o/dyld_images.h>
#include <mach-o/loader.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <pthread.h>
#include <stdint.h>
#include <stdnoreturn.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

noreturn static void die_at(int line, int error, uint64_t x) {
  (void)line;
  (void)error;
  (void)x;
  LOG("@d", "die", x, 0, line, error, 0);
  enum { ABORTED = 134 }; // as shells see it
  static const char message[] = "minibun: can't restore a memory page\n";
  write(STDERR_FILENO, message, sizeof message - 1);
  _exit(ABORTED);
}

typedef struct vm_region_submap_short_info_64 region_info;
/** The first mapping at or after *address, whose size it also returns. 0 if there is none. */
static mach_vm_size_t next_mapping(mach_vm_address_t *address, region_info *info) {
  const natural_t deepest = 0; // don't look into the system's libraries
  natural_t depth = deepest;
  mach_vm_size_t size = 0;
  mach_msg_type_number_t count = VM_REGION_SUBMAP_SHORT_INFO_COUNT_64; // without counting pages
  if (mach_vm_region_recurse(mach_task_self(), address, &size, &depth, (vm_region_recurse_info_t)info, &count))
    return 0;
  return size;
}
/** What the memory allocators of Bun have: JavaScriptCore's, and mimalloc. */
static int is_heap(uint32_t tag) {
  switch (tag) {
  case VM_MEMORY_TCMALLOC: // JavaScriptCore's allocator
  case VM_MEMORY_JAVASCRIPT_CORE:
  case VM_MEMORY_JAVASCRIPT_JIT_REGISTER_FILE:
  case 100:                              // mimalloc
  case VM_MEMORY_APPLICATION_SPECIFIC_1: // mimalloc in Bun 1.4 and later
    return 1;
  default:
    return 0;
  }
}
/** What malloc() of the system has. */
static int is_malloc(uint32_t tag) {
  return tag == VM_MEMORY_MALLOC || tag == VM_MEMORY_MALLOC_NANO || tag == VM_MEMORY_MALLOC_TINY ||
         tag == VM_MEMORY_MALLOC_SMALL;
}

void for_each_segment(const struct mach_header_64 *header, use_segment *use, void *context) {
  const uint8_t *at = (const uint8_t *)(header + 1);
  uint64_t slide = 0;
  for (uint32_t i = 0; i < header->ncmds; i++) {
    const struct segment_command_64 *s = (const struct segment_command_64 *)at;
    at += s->cmdsize;
    if (s->cmd != LC_SEGMENT_64) continue;
    if (!strncmp(s->segname, SEG_TEXT, sizeof s->segname)) slide = (uint64_t)header - s->vmaddr;
    use(s, s->vmaddr + slide, context);
  }
}

/** Address ranges in the program and the libraries that it started with. */
enum { MAX_RANGES = 512 };
struct ranges {
  struct range list[MAX_RANGES];
  uint32_t count;
};
/** Parts of files that nobody has changed. */
enum { MAX_CLEAN = 256 };
struct clean {
  struct range range;
  vm_prot_t protection;
};
/** What we know about the memory of this system. Only the first part matters to others. */
struct mac_memory_map {
  struct memory_map map;
  struct ranges variables; // sorted
  struct ranges special;   // those of the dynamic linker, and what it protects specially: we don't write there
  struct ranges needed;    // those of our own threads, which can't do without for a moment
  struct clean clean[MAX_CLEAN];
  uint32_t clean_count;
};
static const struct dyld_all_image_infos *images;
static uint32_t first_images;                       // how many there were at the start
static const struct mach_header_64 *kernel_library; // the only one that our own threads need

static void add_range(struct ranges *r, struct range range) {
  uint32_t i = r->count;
  if (r->count == MAX_RANGES) return;
  for (; i && r->list[i - 1].start > range.start; i--) r->list[i] = r->list[i - 1];
  r->list[i] = range;
  r->count++;
}
static int is_changeable(const struct segment_command_64 *s) {
  return (s->maxprot & VM_PROT_WRITE) && strncmp(s->segname, "__MINIBUN", strlen("__MINIBUN")) != 0;
}
static struct range range_of(const struct segment_command_64 *s, uint64_t start) {
  return (struct range){PAGE_DOWN(start), PAGE_UP(start + s->vmsize)};
}
static void add_needed(const struct segment_command_64 *s, uint64_t start, void *map) {
  if (is_changeable(s)) add_range(&((struct mac_memory_map *)map)->needed, range_of(s, start));
}
static void add_variables_of(const struct segment_command_64 *s, uint64_t start, void *map) {
  struct mac_memory_map *m = map;
  if (!is_changeable(s)) return;
  add_range(&m->variables, range_of(s, start));
  if (!strncmp(s->segname, "__TPRO_CONST", sizeof s->segname)) add_range(&m->special, range_of(s, start));
}
static void add_linker(const struct segment_command_64 *s, uint64_t start, void *map) {
  add_variables_of(s, start, map);
  if (is_changeable(s)) add_range(&((struct mac_memory_map *)map)->special, range_of(s, start));
}
static int is_part_of(const struct ranges *r, struct range range) {
  for (uint32_t i = 0; i < r->count; i++) {
    if (r->list[i].start < range.end && range.start < r->list[i].end) return 1;
  }
  return 0;
}
static void find_images(void) {
  task_dyld_info_data_t dyld;
  mach_msg_type_number_t count = TASK_DYLD_INFO_COUNT;
  if (task_info(mach_task_self(), TASK_DYLD_INFO, (task_info_t)&dyld, &count)) return;
  images = (const struct dyld_all_image_infos *)dyld.all_image_info_addr;
  first_images = images->infoArrayCount;
  Dl_info library;
  if (dladdr((const void *)mach_msg, &library)) kernel_library = library.dli_fbase;
}
/** Returns 0 if we don't know enough. */
static int find_variables(struct mac_memory_map *m) {
  if (!kernel_library) return 0;
  for_each_segment((const struct mach_header_64 *)images->dyldImageLoadAddress, add_linker, m);
  for_each_segment(kernel_library, add_needed, m);
  for (uint32_t i = 0; i < first_images; i++)
    for_each_segment((const struct mach_header_64 *)images->infoArray[i].imageLoadAddress, add_variables_of, m);
  return m->variables.count < MAX_RANGES; // which has all of them
}
/** Libraries of the system use their memory in system calls that we don't see. But none of those that a Bun program
 *  starts with does so on its own, only when the program calls a function that might. */
static int is_system_idle(void) {
  return is_program_known() && images && images->infoArrayCount <= first_images && !has_idle_workers();
}

static int add_mapping(struct memory_map *map, struct range range, const region_info *info, int system) {
  if (map->mapping_count == MAX_MAPPINGS) return 0;
  map->mappings[map->mapping_count++] = (struct mapping){.start = range.start,
                                                         .end = range.end,
                                                         .protection = (uint32_t)info->protection,
                                                         .anonymous = 1, // once it is evicted
                                                         .system = system != 0};
  return 1;
}

void drop_clean_pages(const struct memory_map *map) {
  const struct mac_memory_map *m = (const struct mac_memory_map *)map;
  for (uint32_t i = 0; i < m->clean_count; i++) {
    const struct clean *c = &m->clean[i];
    const uint64_t size = c->range.end - c->range.start;
    protect(c->range.start, size, VM_PROT_NONE); // makes the kernel forget where the pages are
    protect(c->range.start, size, (uint32_t)c->protection);
  }
}
#ifdef TRACE
static uint64_t probe_resident(void) {
  task_vm_info_data_t info = {0};
  mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
  task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&info, &count);
  return info.resident_size;
}
void probe_regions(const struct memory_map *);
void probe_regions(const struct memory_map *map) {
  static int calls;
  const struct mac_memory_map *m = (const struct mac_memory_map *)map;
  region_info info;
  mach_vm_size_t size = 0;
  if (++calls != 18) return;
  drop_code();
  LOG("@q", "all", 0, 0, probe_resident() >> 10, 0, 0);
  for (mach_vm_address_t at = 0; (size = next_mapping(&at, &info)); at += size) {
    const struct range r = {at, at + size};
    if (info.is_submap || !info.protection) continue;
    uint64_t here = (uint64_t)&info;
    if ((here >= r.start && here < r.end) || ((uint64_t)map >= r.start && (uint64_t)map < r.end) ||
        is_part_of(&m->needed, r) || (r.start < (uint64_t)minibun_image_end && r.end > (uint64_t)minibun_image)) {
      LOG("@q", "skipped", at, info.user_tag, size >> 10, info.protection, info.max_protection);
      continue;
    }
    uint64_t before = probe_resident();
    if (mach_vm_protect(mach_task_self(), at, size, FALSE, VM_PROT_NONE)) {
      LOG("@q", "refused", at, info.user_tag, size >> 10, info.protection, info.max_protection);
      continue;
    }
    if (mach_vm_protect(mach_task_self(), at, size, FALSE, info.protection))
      LOG("@q", "broken", at, info.user_tag, size >> 10, info.protection, info.max_protection);
    uint64_t after = probe_resident();
    if (after < before) {
      uint64_t clean = 0;
      for (uint32_t i = 0; i < m->clean_count; i++) {
        const struct range *c = &m->clean[i].range;
        if (c->start < r.end && r.start < c->end) clean += min(c->end, r.end) - max(c->start, r.start);
      }
      LOG("@q", info.external_pager ? "file" : "anonymous", at, (uint64_t)info.user_tag << 32 | clean >> 10,
          (before - after) >> 10, size >> 10, is_part_of(&m->variables, r));
    }
  }
  LOG("@q", "end", 0, 0, probe_resident() >> 10, 0, 0);
}
#endif
/** What to do with pages. */
enum fate { STAYS, CAN_BE_READ_AGAIN, CAN_BE_EVICTED };
static int add_pages(struct mac_memory_map *m, struct range part, const region_info *info, enum fate fate) {
  if (fate == CAN_BE_READ_AGAIN && part.start < part.end && m->clean_count < MAX_CLEAN)
    m->clean[m->clean_count++] = (struct clean){part, info->protection};
  for (uint64_t page = part.start; fate == CAN_BE_EVICTED && page < part.end; page += PAGE) {
    if (!add_mapping(&m->map, (struct range){page, page + PAGE}, info, 1)) return 0;
  }
  return 1;
}
/** Most of the variables are still as they are in the file. */
static enum fate fate_of(const struct mac_memory_map *m, uint64_t page, uint64_t state) {
  const struct range range = {page, page + PAGE};
  if (is_part_of(&m->needed, range)) return STAYS;
  if (!(state & PAGE_PRIVATE)) return CAN_BE_READ_AGAIN;
  return is_part_of(&m->special, range) ? STAYS : CAN_BE_EVICTED;
}
static int add_part(struct mac_memory_map *m, struct range all, const region_info *info) {
  struct range part = {all.start, all.start};
  enum fate fate = STAYS; // of the part
  for (uint64_t at = all.start; at < all.end; at += PAGE) {
    uint64_t index = (at - all.start) / PAGE % PAGE_WINDOW;
    if (!index && !read_pages(&m->map, at, min((all.end - at) / PAGE, PAGE_WINDOW))) return 0;
    enum fate now = fate_of(m, at, m->map.pages[index]);
    if (now == fate) continue;
    part.end = at;
    if (!add_pages(m, part, info, fate)) return 0;
    part.start = at;
    fate = now;
  }
  part.end = all.end;
  return add_pages(m, part, info, fate);
}
/** What the region has of the program's and the libraries' variables. */
static int add_variables(struct mac_memory_map *m, struct range region, const region_info *info) {
  uint64_t done = region.start; // segments of libraries share pages
  for (uint32_t i = 0; i < m->variables.count; i++) {
    const struct range part = {max(m->variables.list[i].start, done), min(m->variables.list[i].end, region.end)};
    if (part.start >= part.end) continue;
    if (!add_part(m, part, info)) return 0;
    done = part.end;
  }
  return 1;
}
/** What the program has from mmap(). */
static int is_plain_memory(const struct mac_memory_map *m, struct range range, const region_info *info) {
  const struct range program = {(uint64_t)program_header(), (uint64_t)minibun_image_end};
  int is_private = info->share_mode == SM_PRIVATE || info->share_mode == SM_PRIVATE_ALIASED;
  return !info->user_tag && !info->external_pager && is_private &&
         (range.start >= program.end || range.end <= program.start) && !is_part_of(&m->variables, range);
}
/** Whether the pages belong to a file or to another program. */
static int is_from_elsewhere(const region_info *info) {
  return info->external_pager || info->share_mode == SM_SHARED || info->share_mode == SM_TRUESHARED ||
         info->share_mode == SM_SHARED_ALIASED;
}
/** Whether so many share the pages that they can only be the system's, as it has prepared them for every program. Once
 *  this one writes to such a page, it gets its own copy, in a mapping that nobody else has. */
static int is_of_system(const region_info *info) {
  enum { MOST_CHILDREN = 64 }; // that this program may have
  return info->share_mode == SM_COW && info->ref_count > MOST_CHILDREN;
}
/** The whole range, except what our own threads need. */
static int add_shared(struct mac_memory_map *m, struct range range, const region_info *info) {
  uint64_t start = range.start;
  for (uint32_t i = 0; i < m->needed.count; i++) {
    const struct range *needed = &m->needed.list[i];
    if (needed->end <= start || needed->start >= range.end) continue;
    if (!add_pages(m, (struct range){start, needed->start}, info, CAN_BE_READ_AGAIN)) return 0;
    start = needed->end;
  }
  return add_pages(m, (struct range){start, range.end}, info, CAN_BE_READ_AGAIN);
}
static int add_region_of_kind(struct mac_memory_map *m, struct range range, const region_info *info, int system_idle) {
  const vm_prot_t both = VM_PROT_READ | VM_PROT_WRITE;
  if (info->is_submap || info->user_wired_count || !info->protection || (info->protection & VM_PROT_EXECUTE)) return 1;
  if (is_heap(info->user_tag)) {
    return info->external_pager || info->protection != both || add_mapping(&m->map, range, info, 0);
  }
  if (!system_idle) return 1;
  if (info->max_protection == VM_PROT_READ && is_from_elsewhere(info))
    return add_pages(m, range, info, CAN_BE_READ_AGAIN);
  if (is_of_system(info)) return add_shared(m, range, info);
  if ((info->max_protection & both) != both) return 1;
  if (is_malloc(info->user_tag) || (info->protection == both && is_plain_memory(m, range, info)))
    return add_mapping(&m->map, range, info, 1);
  return add_variables(m, range, info);
}
int read_mappings(struct memory_map *map) {
  struct mac_memory_map *m = (struct mac_memory_map *)map;
  region_info info;
  mach_vm_size_t size = 0;
  int system_idle = is_system_idle();
  map->mapping_count = m->clean_count = m->needed.count = m->special.count = m->variables.count = 0;
  if (system_idle && !find_variables(m)) system_idle = 0;
  for (mach_vm_address_t at = 0; (size = next_mapping(&at, &info)); at += size) {
    if (!add_region_of_kind(m, (struct range){at, at + size}, &info, system_idle)) return 0;
  }
  return 1;
}
struct memory_map *open_memory_map(void) { return allocate(sizeof(struct mac_memory_map)); } // our own is never listed
void close_memory_map(struct memory_map *map) { release(map, sizeof(struct mac_memory_map)); }

int read_pages(struct memory_map *map, uint64_t start, uint64_t count) {
  int *found = (int *)map->pages + PAGE_WINDOW; // in the second half. Each one is read before it is overwritten.
  mach_vm_size_t size = count;
  if (mach_vm_page_range_query(mach_task_self(), start, count * PAGE, (mach_vm_address_t)found, &size) || size != count)
    return 0;
  for (uint64_t i = 0; i < count; i++) {
    int page = found[i];
    int resident = page & (VM_PAGE_QUERY_PAGE_PRESENT | VM_PAGE_QUERY_PAGE_PAGED_OUT); // or compressed by the system
    // The program has given these up, and not written to them since.
    int given_up = (page & VM_PAGE_QUERY_PAGE_REUSABLE) && !(page & VM_PAGE_QUERY_PAGE_DIRTY);
    int unchanged = page & VM_PAGE_QUERY_PAGE_EXTERNAL; // still the page of a file
    map->pages[i] = 0;
    if (resident) map->pages[i] = given_up || unchanged ? PAGE_RESIDENT : PAGE_RESIDENT | PAGE_PRIVATE;
  }
  return 1;
}
void resident_pages(uint64_t *all, uint64_t *file) {
  task_vm_info_data_t info = {0};
  mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
  task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&info, &count);
  *file = info.external / PAGE;
  *all = (info.external + info.internal + info.compressed) / PAGE;
}

// ---------------------------------------------------------------- changing memory

void *allocate(uint64_t size) {
  mach_vm_address_t area = 0;
  int flags = VM_FLAGS_ANYWHERE | VM_MAKE_TAG(VM_MEMORY_APPLICATION_SPECIFIC_16);
  return mach_vm_allocate(mach_task_self(), &area, PAGE_UP(size), flags) ? 0 : (void *)area;
}
void release(void *memory, uint64_t size) {
  mach_vm_deallocate(mach_task_self(), (mach_vm_address_t)memory, PAGE_UP(size));
}
void protect(uint64_t start, uint64_t size, uint32_t protection) {
  int e = mach_vm_protect(mach_task_self(), start, size, FALSE, (vm_prot_t)protection);
  if (e) die_at(__LINE__, e, start);
}
/** The system may have unmapped a part meanwhile, and put something else there. */
void reopen(uint64_t start, uint64_t size, uint32_t protection) {
  region_info info;
  mach_vm_address_t at = start;
  mach_vm_size_t found = 0;
  for (; (found = next_mapping(&at, &info)) && at < start + size; at += found) {
    uint64_t from = max(at, start);
    if (info.protection == VM_PROT_NONE) protect(from, min(at + found, start + size) - from, protection);
  }
}
/** Writes through a second mapping, because the first one is inaccessible. If it isn't, or isn't there at all, someone
 *  else has put something there meanwhile. The second mapping can't be affected by that. */
int copy_out(uint64_t to, const void *from, uint64_t size) {
  mach_vm_address_t alias = 0;
  vm_prot_t now = VM_PROT_NONE;
  vm_prot_t most = VM_PROT_NONE;
  uint64_t start = PAGE_DOWN(to);
  uint64_t whole = PAGE_UP(to + size) - start;
  kern_return_t error = mach_vm_remap(mach_task_self(), &alias, whole, 0, VM_FLAGS_ANYWHERE, mach_task_self(), start,
                                      FALSE, &now, &most, VM_INHERIT_NONE);
  if (error) return error == KERN_INVALID_ADDRESS;
  int written = now != VM_PROT_NONE;
  if (!written && !mach_vm_protect(mach_task_self(), alias, whole, FALSE, VM_PROT_READ | VM_PROT_WRITE)) {
    memcpy((void *)(alias + (to - start)), from, size);
    written = 1;
  }
  mach_vm_deallocate(mach_task_self(), alias, whole);
  return written;
}
void fill_page(uint64_t address, const uint8_t *page) {
  if (!copy_out(address, page, PAGE)) die_at(__LINE__, errno, 0);
}
int copy_in(void *to, uint64_t from, uint64_t size) {
  mach_vm_size_t copied = 0;
  return !mach_vm_read_overwrite(mach_task_self(), from, size, (mach_vm_address_t)to, &copied) && copied == size;
}
/** No advice makes the kernel do that at once, but putting new memory there does. */
void discard(uint64_t start, uint64_t size) {
  region_info info;
  mach_vm_address_t at = start;
  if (!next_mapping(&at, &info) || at > start) die_at(__LINE__, errno, 0);
  at = start;
  int flags = VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE | (int)VM_MAKE_TAG(info.user_tag);
  if (mach_vm_map(mach_task_self(), &at, size, 0, flags, MEMORY_OBJECT_NULL, 0, FALSE, info.protection,
                  info.max_protection, info.inheritance))
    die_at(__LINE__, errno, 0);
}
int open_memory(void) {
  find_images();
  uint8_t *page = allocate(PAGE);
  const uint8_t value = 42;
  if (!page) return 0;
  page[0] = 1;
  protect((uint64_t)page, PAGE, PROT_NONE);
  discard((uint64_t)page, PAGE);
  int written = copy_out((uint64_t)page + 1, &value, 1);
  protect((uint64_t)page, PAGE, PROT_READ | PROT_WRITE);
  int fine = written && page[0] == 0 && page[1] == value;
  release(page, PAGE);
  return fine;
}

// ---------------------------------------------------------------- code

enum { MAX_CODE = 64 };
static struct code {
  uint64_t start, end, offset;
  int protection;
} code[MAX_CODE];
static uint32_t code_count;
static int program_file = -1;

/** The program's file, if what is there now is still the one that is running. */
static int open_program(void) {
  enum { HIGH = 512 }; // programs expect their own files to start at 3
  char path[PROC_PIDPATHINFO_MAXSIZE];
  struct proc_regionwithpathinfo region;
  struct stat status;
  uint64_t start = (uint64_t)program_header();
  if (proc_pidinfo(getpid(), PROC_PIDREGIONPATHINFO, start, &region, sizeof region) < (int)sizeof region) return -1;
  if (proc_pidpath(getpid(), path, sizeof path) <= 0) return -1;
  int low = open(path, O_RDONLY | O_CLOEXEC);
  if (low < 0) return -1;
  int high = fcntl(low, F_DUPFD_CLOEXEC, HIGH);
  close(low);
  const struct vinfo_stat *running = &region.prp_vip.vip_vi.vi_stat;
  if (high >= 0 && !fstat(high, &status) && status.st_ino == running->vst_ino &&
      (uint32_t)status.st_dev == running->vst_dev)
    return high;
  if (high >= 0) close(high);
  return -1;
}
/** Everything in the program's file that nobody ever writes to. The program's header says so, but the mappings don't:
 *  the dynamic linker makes what it has filled in read-only too. */
static void add_code(const struct segment_command_64 *s, uint64_t start, void *unused) {
  (void)unused;
  if (!s->filesize || (s->maxprot & VM_PROT_WRITE) || !strcmp(s->segname, SEG_LINKEDIT) || code_count == MAX_CODE)
    return;
  code[code_count++] = (struct code){start, start + PAGE_UP(s->filesize), s->fileoff, s->initprot};
}
void find_code(void) {
  if (program_file >= 0) return;
  program_file = open_program();
  if (program_file >= 0) for_each_segment((const struct mach_header_64 *)program_header(), add_code, 0);
}
/** Mapping the same again leaves nothing resident. Threads that are running there only notice a delay. */
void drop_code(void) {
  for (uint32_t i = 0; i < code_count; i++) {
    const struct code *c = &code[i];
    if (mmap((void *)c->start, c->end - c->start, c->protection, MAP_PRIVATE | MAP_FIXED, program_file,
             (off_t)c->offset) != (void *)c->start)
      die_at(__LINE__, errno, 0);
  }
}
void track_code(int on) { (void)on; } // the kernel brings in no more than what is used
