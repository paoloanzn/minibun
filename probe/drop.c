// What can a process do about its own clean and private pages, also inside of the shared region?
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <dlfcn.h>
#include <netdb.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <time.h>
extern const void *_dyld_get_shared_cache_range(size_t *);
#define P 16384ULL
static mach_port_t self;
static long trap(long n, long a, long b, long c, long d, long e, long f) {
  register long x16 __asm("x16") = n, x0 __asm("x0") = a, x1 __asm("x1") = b, x2 __asm("x2") = c, x3 __asm("x3") = d, x4 __asm("x4") = e, x5 __asm("x5") = f;
  __asm volatile("svc #0x80" : "+r"(x0), "+r"(x1) : "r"(x16), "r"(x2), "r"(x3), "r"(x4), "r"(x5) : "memory", "cc", "x17");
  return x0;
}
static long prot(uint64_t a, uint64_t s, int p) { return trap(-14, self, a, s, 0, p, 0); }
static task_vm_info_data_t now(void) { task_vm_info_data_t v; mach_msg_type_number_t c = TASK_VM_INFO_COUNT; task_info(self, TASK_VM_INFO, (task_info_t)&v, &c); return v; }
static struct r { uint64_t a, s; int prot, max, tag, share, ext, sub, cached; long e1, e2, dext, dint; } r[8192]; static int n;
static void show(const char *t) { task_vm_info_data_t v = now(); printf("%-34s resident %5llu KB private %5llu files %5llu footprint %5llu\n", t, v.resident_size >> 10, v.internal >> 10, v.external >> 10, v.phys_footprint >> 10); }
static int critical(uint64_t a, uint64_t e) { // data of the libraries that this very code needs
  static const void *f[] = {(void *)mach_msg, (void *)memcpy, (void *)pthread_self, (void *)_dyld_image_count, (void *)printf, (void *)malloc};
  for (int i = 0; i < 6; i++) { Dl_info d; if (!dladdr(f[i], &d)) continue; const struct mach_header_64 *h = d.dli_fbase; const uint8_t *at = (void *)(h + 1); uint64_t slide = 0;
    for (uint32_t k = 0; k < h->ncmds; k++) { const struct segment_command_64 *s = (void *)at; at += s->cmdsize; if (s->cmd != LC_SEGMENT_64) continue; if (!strcmp(s->segname, "__TEXT")) { slide = (uint64_t)h - s->vmaddr; continue; } if (!strcmp(s->segname, "__LINKEDIT")) continue;
      if (s->vmaddr + slide < e && s->vmaddr + slide + s->vmsize > a) return 1; } }
  return 0;
}
static struct b { uint64_t a; long e, f; struct r *x; } bads[256]; static int nb;
int main(void) {
  self = mach_task_self(); size_t cs; uint64_t cache = (uint64_t)_dyld_get_shared_cache_range(&cs);
  setvbuf(stdout, 0, _IONBF, 0);
  show("start");
  mach_vm_address_t a = 0; mach_vm_size_t s; natural_t depth = 0;
  for (;; a += s) { struct vm_region_submap_info_64 i; mach_msg_type_number_t c = VM_REGION_SUBMAP_INFO_COUNT_64; if (mach_vm_region_recurse(self, &a, &s, &depth, (void *)&i, &c)) break; if (i.is_submap) { depth++; s = 0; continue; }
    if (n < 8192) r[n++] = (struct r){a, s, i.protection, i.max_protection, i.user_tag, i.share_mode, i.external_pager, depth, a >= cache && a < cache + cs}; }
  show("listed");
  { long k = 0; uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW); for (int i = 0; i < n; i++) { struct r *x = &r[i]; if (x->sub || !x->cached || (x->prot & 4) || !x->prot) continue; prot(x->a, x->s, 0); prot(x->a, x->s, x->prot); k++; } printf("%ld regions protected and back in %llu us\n", k, (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0) / 1000); }
  static int q[65536]; static uint8_t copy[P]; 
  for (int pass = 0; pass < 2; pass++) { // first only what is mapped from files outside of the cache, then the cache
    for (int i = 0; i < n; i++) { struct r *x = &r[i]; if (x->sub || x->cached != pass || (x->prot & VM_PROT_EXECUTE) || !x->prot || (!pass && !x->ext)) continue;
      if (pass && x->s > 65536 * P) continue;
      task_vm_info_data_t v = now(); x->e1 = prot(x->a, x->s, 0); if (!x->e1) x->e2 = prot(x->a, x->s, x->prot); task_vm_info_data_t w = now(); x->dext = (long)(v.external - w.external) / 1024; x->dint = (long)(v.internal - w.internal) / 1024; }
    show(pass ? "cache protected and back" : "files protected and back");
  }
  for (int i = 0; i < n; i++) if (r[i].dext > 0 || r[i].dint > 0 || r[i].e1 || r[i].e2) printf("  %llx %6lluK prot %d max %d tag %d share %d ext %d depth %d cache %d: %lx %lx files -%ld private -%ld\n", r[i].a, r[i].s >> 10, r[i].prot, r[i].max, r[i].tag, r[i].share, r[i].ext, r[i].sub, r[i].cached, r[i].e1, r[i].e2, r[i].dext, r[i].dint);
  int done = 0, skipped = 0; long bad = 0;
  for (int i = 0; i < n; i++) { struct r *x = &r[i]; if (x->sub || !x->cached || (x->prot & VM_PROT_EXECUTE) || !x->prot || x->s > 65536 * P) continue;
    mach_vm_size_t k = x->s / P; if (mach_vm_page_range_query(self, x->a, x->s, (mach_vm_address_t)q, &k)) continue;
    for (uint64_t j = 0; j < k; j++) { if (!(q[j] & VM_PAGE_QUERY_PAGE_PRESENT) || (q[j] & VM_PAGE_QUERY_PAGE_EXTERNAL)) continue; uint64_t at = x->a + j * P; if (critical(at, at + P)) { skipped++; continue; }
      for (int b = 0; b < (int)P; b += 8) *(volatile uint64_t *)(copy + b) = *(volatile uint64_t *)(at + b);
      static uint64_t where; where = at; long e = trap(-15, self, (long)&where, P, 0, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE | VM_MAKE_TAG(250), 3); if (e) { bad = e; bads[nb++ & 255] = (struct b){at, e, 0, x}; continue; }
      for (int b = 0; b < (int)P; b += 8) *(volatile uint64_t *)(at + b) = *(volatile uint64_t *)(copy + b);
      long f = prot(at, P, x->prot); if (f) { bad = f; bads[nb++ & 255] = (struct b){at, e, f, x}; } done++; } }
  printf("replaced %d private cache pages by our own with the same contents, skipped %d, last error %lx\n", done, skipped, bad); show("replaced");
  for (int i = 0; i < nb && i < 256; i++) printf("  refused %llx map %lx protect %lx: region %llx %lluK prot %d max %d tag %d share %d\n", bads[i].a, bads[i].e, bads[i].f, bads[i].x->a, bads[i].x->s >> 10, bads[i].x->prot, bads[i].x->max, bads[i].x->tag, bads[i].x->share);
  struct addrinfo *res = 0; printf("getaddrinfo %d\n", getaddrinfo("localhost", "80", 0, &res));
  printf("dlopen %p\n", dlopen("/System/Library/Frameworks/Security.framework/Security", RTLD_NOW)); setlocale(0, ""); free(malloc(1 << 20)); show("after some work");
}
