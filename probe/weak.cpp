// Where does the dynamic linker replace operator new and delete in the system's libraries?
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cstdint>
#include <new>
#include <string>
#include <map>
#include <dlfcn.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <mach/mach_time.h>
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <ptrauth.h>
#ifdef OVERRIDE
#define X __attribute__((visibility("default")))
X void *operator new(std::size_t n) { return malloc(n); }
X void operator delete(void *p) noexcept { free(p); }
X void operator delete(void *p, std::size_t) noexcept { free(p); }
#endif
extern "C" const void *_dyld_get_shared_cache_range(size_t *);
int main() {
  size_t cs; uint64_t cache = (uint64_t)_dyld_get_shared_cache_range(&cs);
  void *lib = dlopen("/usr/lib/libc++.1.dylib", RTLD_NOLOAD | RTLD_NOW), *abi = dlopen("/usr/lib/libc++abi.dylib", RTLD_NOLOAD | RTLD_NOW);
  const char *names[] = {"_Znwm", "_ZdlPv", "_ZdlPvm"}; uint64_t theirs[3], mine[3];
  for (int i = 0; i < 3; i++) { theirs[i] = (uint64_t)dlsym(lib, names[i]); mine[i] = (uint64_t)dlsym(RTLD_DEFAULT, names[i]); printf("%s libc++ %llx abi %p default %llx\n", names[i], theirs[i], dlsym(abi, names[i]), mine[i]); }
  std::map<std::string, int> found;
  uint64_t main_start = (uint64_t)_dyld_get_image_header(0), t0 = mach_absolute_time();
  int total = 0, shown = 0; uint64_t bytes = 0;
  for (uint32_t k = 1; k < _dyld_image_count(); k++) {
    auto h = (const mach_header_64 *)_dyld_get_image_header(k); if ((uint64_t)h < cache || (uint64_t)h >= cache + cs) continue;
    const char *at = (const char *)(h + 1); uint64_t slide = 0;
    for (uint32_t i = 0; i < h->ncmds; i++) { auto s = (const segment_command_64 *)at; at += s->cmdsize; if (s->cmd != LC_SEGMENT_64) continue; if (!strcmp(s->segname, "__TEXT")) { slide = (uint64_t)h - s->vmaddr; continue; } if (!strcmp(s->segname, "__LINKEDIT")) continue;
      auto c = (const section_64 *)(s + 1);
      for (uint32_t j = 0; j < s->nsects; j++) { if ((c[j].flags & SECTION_TYPE) == S_ZEROFILL) continue; if (c[j].size > 4 << 20) { printf("big %s %.16s,%.16s %llu\n", strrchr(_dyld_get_image_name(k), '/'), c[j].segname, c[j].sectname, c[j].size); continue; } bytes += c[j].size;
        for (uint64_t a = (c[j].addr + slide + 7) & ~7ull, e = c[j].addr + slide + c[j].size; a + 8 <= e; a += 8) { uint64_t raw = *(uint64_t *)a, v = raw & 0x7fffffffffull; int w = -1; const char *who = "";
          for (int q = 0; q < 3; q++) { if (v == (theirs[q] & 0x7fffffffffull)) w = q, who = "theirs"; if (v == (mine[q] & 0x7fffffffffull) && mine[q] != theirs[q]) w = q, who = "mine"; }
          if (w < 0) continue; total++; char key[200]; snprintf(key, 200, "%s %.16s,%.16s type %x %s %s", strrchr(_dyld_get_image_name(k), '/') + 1, c[j].segname, c[j].sectname, c[j].flags & SECTION_TYPE, names[w], who); found[key]++;
          if (shown++ < 4) printf("raw %llx at %llx\n", raw, a); } } } }
  printf("scan of %llu KB took %llu us, %d uses in %u images\n", bytes >> 10, (mach_absolute_time() - t0) * 125 / 3000, total, _dyld_image_count());
  for (auto &f : found) printf("  %4d %s\n", f.second, f.first.c_str());
  // the same over everything that is private in the cache
  mach_vm_address_t a = cache; mach_vm_size_t s; natural_t depth = 0; static int d[65536]; int pages = 0, uses = 0, inside = 0;
  for (; a < cache + cs; a += s) { vm_region_submap_info_data_64_t r; mach_msg_type_number_t c = VM_REGION_SUBMAP_INFO_COUNT_64; if (mach_vm_region_recurse(mach_task_self(), &a, &s, &depth, (vm_region_recurse_info_t)&r, &c)) break; if (r.is_submap) { depth++; s = 0; continue; } if (r.protection & 4 || !(r.protection & 1)) continue;
    for (uint64_t o = 0; o < s; o += 65536ull << 14) { uint64_t k = s - o < 65536ull << 14 ? s - o : 65536ull << 14; mach_vm_size_t n = k >> 14; if (mach_vm_page_range_query(mach_task_self(), a + o, k, (mach_vm_address_t)d, &n)) break;
      for (uint64_t i = 0; i < k >> 14; i++) { if (!(d[i] & VM_PAGE_QUERY_PAGE_PRESENT) || d[i] & VM_PAGE_QUERY_PAGE_EXTERNAL) continue; pages++; uint64_t *w = (uint64_t *)(a + o + (i << 14)); int any = 0;
        for (int j = 0; j < 2048; j++) { uint64_t v = w[j] & 0x7fffffffffull; if (v >= main_start && v < main_start + 0x100000) { uses++; any = 1; } } inside += any; } } }
  printf("private cache pages %d, of which with pointers into the program %d, pointers %d\n", pages, inside, uses);
}
