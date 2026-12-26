#include "../compression/page_codec.h"
#include "../startup/entry_point.h"
#include "memory_map.h"
#include "threads.h"

#include <dlfcn.h>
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

noreturn static void die(void) {
  enum { ABORTED = 134 }; // as shells see it
  static const char message[] = "minibun: can't restore a memory page\n";
  write(STDERR_FILENO, message, sizeof message - 1);
  _exit(ABORTED);
}

// ---------------------------------------------------------------- mappings

typedef struct vm_region_submap_info_64 region_info;
/** The first mapping at or after *address, whose size it also returns. 0 if there is none. */
static mach_vm_size_t next_mapping(mach_vm_address_t *address, region_info *info) {
  const natural_t deepest = 0; // don't look into the system's libraries
  natural_t depth = deepest;
  mach_vm_size_t size = 0;
  mach_msg_type_number_t count = VM_REGION_SUBMAP_INFO_COUNT_64;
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

/** The variables of the libraries that our own threads call into, and what the dynamic linker protects specially. */
enum { MAX_NEEDED = 64 };
static struct range needed[MAX_NEEDED];
static uint32_t needed_count;
static struct range libraries; // all of those of the system
static const struct dyld_all_image_infos *images;
static uint32_t first_images; // how many there were at the start

static int is_needed(uint64_t page) {
  for (uint32_t i = 0; i < needed_count; i++) {
    if (needed[i].start < page + PAGE && needed[i].end > page) return 1;
  }
  return 0;
}
/** The segments of a library with that name, or all with variables if there is none. */
static void need_segments(const struct mach_header_64 *header, const char *name) {
  const uint8_t *at = (const uint8_t *)(header + 1);
  uint64_t slide = 0;
  for (uint32_t i = 0; i < header->ncmds; i++) {
    const struct segment_command_64 *s = (const struct segment_command_64 *)at;
    at += s->cmdsize;
    if (s->cmd != LC_SEGMENT_64) continue;
    if (!strncmp(s->segname, SEG_TEXT, sizeof s->segname)) slide = (uint64_t)header - s->vmaddr;
    int fits = name ? !strncmp(s->segname, name, sizeof s->segname) : (s->maxprot & VM_PROT_WRITE) != 0;
    if (fits && needed_count < MAX_NEEDED)
      needed[needed_count++] = (struct range){s->vmaddr + slide, s->vmaddr + slide + s->vmsize};
  }
}
extern const void *_dyld_get_shared_cache_range(size_t *size);
static void find_libraries(void) {
  const void *used[] = {(const void *)mach_msg, (const void *)memcpy, (const void *)pthread_self};
  task_dyld_info_data_t dyld;
  mach_msg_type_number_t count = TASK_DYLD_INFO_COUNT;
  size_t size = 0;
  uint64_t start = (uint64_t)_dyld_get_shared_cache_range(&size);
  if (!start || task_info(mach_task_self(), TASK_DYLD_INFO, (task_info_t)&dyld, &count)) return;
  images = (const struct dyld_all_image_infos *)dyld.all_image_info_addr;
  need_segments((const struct mach_header_64 *)images->dyldImageLoadAddress, 0);
  for (uint32_t i = 0; i < sizeof used / sizeof *used; i++) {
    Dl_info info;
    if (!dladdr(used[i], &info)) return;
    need_segments(info.dli_fbase, 0);
  }
  first_images = _dyld_image_count();
  for (uint32_t i = 0; i < first_images; i++)
    need_segments((const struct mach_header_64 *)_dyld_get_image_header(i), "__TPRO_CONST");
  if (needed_count < MAX_NEEDED) libraries = (struct range){start, start + size};
}
/** Libraries of the system use their memory in system calls that we don't see. But none of those that a Bun program
 *  starts with does so on its own, only when the program calls a function that might. */
static int is_system_idle(void) {
  return is_program_known() && libraries.end && images->infoArrayCount <= first_images && !has_idle_workers();
}

static int is_in(struct range range, uint64_t address) { return address >= range.start && address < range.end; }
static int add_mapping(struct memory_map *map, struct range range, const region_info *info, int system) {
  if (map->mapping_count == MAX_MAPPINGS) return 0;
  map->mappings[map->mapping_count++] = (struct mapping){.start = range.start,
                                                         .end = range.end,
                                                         .protection = (uint32_t)info->protection,
                                                         .anonymous = 1, // once it is evicted
                                                         .system = system != 0};
  return 1;
}

/** Parts of files that nobody has changed. */
enum { MAX_CLEAN = 256 };
static struct clean {
  struct range range;
  vm_prot_t protection;
} clean[MAX_CLEAN];
static uint32_t clean_count;

void drop_clean_pages(void) {
  for (uint32_t i = 0; i < clean_count; i++) {
    const struct clean *c = &clean[i];
    const uint64_t size = c->range.end - c->range.start;
    protect(c->range.start, size, VM_PROT_NONE); // makes the kernel forget where the pages are
    protect(c->range.start, size, (uint32_t)c->protection);
  }
  clean_count = 0;
}
/** Has the variables of libraries and of the program. Most of that is still as it is in the file. */
static int add_variables(struct memory_map *map, struct range all, const region_info *info) {
  struct range part = {all.start, all.start};
  int changed = 0; // the pages of the part
  for (uint64_t at = all.start; at <= all.end; at += PAGE) {
    uint64_t index = (at - all.start) / PAGE % PAGE_WINDOW;
    if (!index && at < all.end && !read_pages(map, at, min((all.end - at) / PAGE, PAGE_WINDOW))) return 0;
    int now = at < all.end && (map->pages[index] & PAGE_PRIVATE);
    if (now == changed && at < all.end) continue;
    part.end = at;
    if (part.start < part.end && !changed && clean_count < MAX_CLEAN)
      clean[clean_count++] = (struct clean){part, info->protection};
    for (uint64_t page = part.start; changed && page < part.end; page += PAGE) {
      if (!is_needed(page) && !add_mapping(map, (struct range){page, page + PAGE}, info, 1)) return 0;
    }
    part.start = at;
    changed = now;
  }
  return 1;
}
static int add_region_of_kind(struct memory_map *map, struct range range, const region_info *info, int system_idle) {
  const vm_prot_t both = VM_PROT_READ | VM_PROT_WRITE;
  const struct range program = {(uint64_t)program_header(), (uint64_t)minibun_image};
  if (info->is_submap || info->user_wired_count || !info->protection || (info->protection & VM_PROT_EXECUTE)) return 1;
  if (is_heap(info->user_tag)) {
    return info->external_pager || info->protection != both || add_mapping(map, range, info, 0);
  }
  if (!system_idle || (info->max_protection & both) != both) return 1;
  if (is_malloc(info->user_tag)) return add_mapping(map, range, info, 1);
  return (!is_in(libraries, range.start) && !is_in(program, range.start)) || add_variables(map, range, info);
}
int read_mappings(struct memory_map *map) {
  region_info info;
  mach_vm_size_t size = 0;
  int system_idle = is_system_idle();
  map->mapping_count = clean_count = 0;
  for (mach_vm_address_t at = 0; (size = next_mapping(&at, &info)); at += size) {
    if (!add_region_of_kind(map, (struct range){at, at + size}, &info, system_idle)) return 0;
  }
  return 1;
}
struct memory_map *open_memory_map(void) { return allocate(sizeof(struct memory_map)); } // our own is never listed
void close_memory_map(struct memory_map *map) { release(map, sizeof *map); }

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
  if (mach_vm_protect(mach_task_self(), start, size, FALSE, (vm_prot_t)protection)) die();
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
  if (!copy_out(address, page, PAGE)) die();
}
int copy_in(void *to, uint64_t from, uint64_t size) {
  mach_vm_size_t copied = 0;
  return !mach_vm_read_overwrite(mach_task_self(), from, size, (mach_vm_address_t)to, &copied) && copied == size;
}
/** No advice makes the kernel do that at once, but putting new memory there does. */
void discard(uint64_t start, uint64_t size) {
  region_info info;
  mach_vm_address_t at = start;
  if (!next_mapping(&at, &info) || at > start) die();
  at = start;
  int flags = VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE | (int)VM_MAKE_TAG(info.user_tag);
  if (mach_vm_map(mach_task_self(), &at, size, 0, flags, MEMORY_OBJECT_NULL, 0, FALSE, info.protection,
                  info.max_protection, info.inheritance))
    die();
}
int open_memory(void) {
  find_libraries();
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
static void add_code(const struct segment_command_64 *s, uint64_t slide) {
  uint64_t start = s->vmaddr + slide;
  if (!s->filesize || (s->maxprot & VM_PROT_WRITE) || start >= (uint64_t)minibun_image || code_count == MAX_CODE)
    return;
  code[code_count++] = (struct code){start, start + PAGE_UP(s->filesize), s->fileoff, s->initprot};
}
void find_code(void) {
  const struct mach_header_64 *header = (const struct mach_header_64 *)program_header();
  const uint8_t *at = (const uint8_t *)(header + 1);
  uint64_t slide = 0;
  if (program_file >= 0) return;
  program_file = open_program();
  if (program_file < 0) return;
  for (uint32_t i = 0; i < header->ncmds; i++) {
    const struct segment_command_64 *s = (const struct segment_command_64 *)at;
    at += s->cmdsize;
    if (s->cmd != LC_SEGMENT_64) continue;
    if (!s->fileoff && s->filesize) slide = (uint64_t)header - s->vmaddr; // the header is at the start of the file
    add_code(s, slide);
  }
}
/** Mapping the same again leaves nothing resident. Threads that are running there only notice a delay. */
void drop_code(void) {
  for (uint32_t i = 0; i < code_count; i++) {
    const struct code *c = &code[i];
    if (mmap((void *)c->start, c->end - c->start, c->protection, MAP_PRIVATE | MAP_FIXED, program_file,
             (off_t)c->offset) != (void *)c->start)
      die();
  }
}
void track_code(int on) { (void)on; } // the kernel brings in no more than what is used
