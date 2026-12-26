// sudo ./pages <pid> [detail]: what a process has in memory, page by page, and which library it belongs to.
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <mach-o/loader.h>
#include <mach-o/dyld_images.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <uuid/uuid.h>
struct info { unsigned version, versionAlt; uint64_t textOffset, textSize; uuid_t uuid; const char *path, *installName; };
struct cinfo { unsigned version; uuid_t dylibUuid; const char *path; uint64_t textSegmentOffset, textSegmentSize; };
extern int dyld_shared_cache_iterate_text(const uuid_t, void (^)(const struct cinfo *));
extern bool _dyld_get_shared_cache_uuid(uuid_t);
extern const void *_dyld_get_shared_cache_range(size_t *);
#define P 16384ULL
struct seg { uint64_t s, e; char name[17]; const char *lib; int loaded; } *segs; int nseg;
static int cmp(const void *a, const void *b) { const struct seg *x = a, *y = b; return x->s < y->s ? -1 : x->s > y->s; }
static uint64_t loaded[4096]; static int nloaded;
static void add(const struct mach_header_64 *h, const char *path) {
  const uint8_t *at = (const uint8_t *)(h + 1); uint64_t slide = 0; int l = 0;
  for (int i = 0; i < nloaded; i++) l |= loaded[i] == (uint64_t)h;
  for (uint32_t i = 0; i < h->ncmds; i++) {
    const struct segment_command_64 *s = (const void *)at; at += s->cmdsize;
    if (s->cmd != LC_SEGMENT_64) continue;
    if (!strcmp(s->segname, "__TEXT")) slide = (uint64_t)h - s->vmaddr;
    if (!strcmp(s->segname, "__TEXT") || !strcmp(s->segname, "__LINKEDIT")) continue;
    segs = realloc(segs, (nseg + 1) * sizeof *segs);
    struct seg *n = &segs[nseg++]; memset(n, 0, sizeof *n);
    n->s = s->vmaddr + slide; n->e = n->s + s->vmsize; memcpy(n->name, s->segname, 16); n->lib = path; n->loaded = l;
  }
}
struct group { char key[64]; uint64_t internal, external, dirty, paged, absent; } g[400]; int ng;
static struct group *group(const char *k) { for (int i = 0; i < ng; i++) if (!strcmp(g[i].key, k)) return &g[i]; strlcpy(g[ng].key, k, 64); return &g[ng++]; }
int main(int n, char **v) {
  task_t t; int pid = atoi(v[1]); kern_return_t e = task_for_pid(mach_task_self(), pid, &t);
  if (e) { printf("task_for_pid: %s\n", mach_error_string(e)); return 1; }
  struct task_dyld_info di; mach_msg_type_number_t c = TASK_DYLD_INFO_COUNT; task_info(t, TASK_DYLD_INFO, (task_info_t)&di, &c);
  struct dyld_all_image_infos ai; mach_vm_size_t got;
  mach_vm_read_overwrite(t, di.all_image_info_addr, sizeof ai, (mach_vm_address_t)&ai, &got);
  for (uint32_t i = 0; i < ai.infoArrayCount && i < 4096; i++) { struct dyld_image_info ii; if (!mach_vm_read_overwrite(t, (mach_vm_address_t)(ai.infoArray + i), sizeof ii, (mach_vm_address_t)&ii, &got)) loaded[nloaded++] = (uint64_t)ii.imageLoadAddress; }
  size_t cs; const uint8_t *cache = _dyld_get_shared_cache_range(&cs); uuid_t u; _dyld_get_shared_cache_uuid(u);
  dyld_shared_cache_iterate_text(u, ^(const struct cinfo *ci) { add((const void *)(cache + ci->textSegmentOffset), strdup(ci->path)); });
  qsort(segs, nseg, sizeof *segs, cmp);
  task_vm_info_data_t vi; c = TASK_VM_INFO_COUNT; task_info(t, TASK_VM_INFO, (task_info_t)&vi, &c);
  printf("resident %llu KB: private %llu, files %llu; compressed %llu; footprint %llu; page tables %lld; images %d\n", vi.resident_size >> 10, vi.internal >> 10, vi.external >> 10, vi.compressed >> 10, vi.phys_footprint >> 10, vi.ledger_tag_neural_footprint >= 0 ? (long long)(vi.phys_footprint - vi.internal - vi.compressed) >> 10 : 0, nloaded);
  mach_vm_address_t a = 0; mach_vm_size_t s; natural_t depth = 0;
  for (;; a += s) {
    struct vm_region_submap_info_64 r; c = VM_REGION_SUBMAP_INFO_COUNT_64;
    if (mach_vm_region_recurse(t, &a, &s, &depth, (void *)&r, &c)) break;
    if (r.is_submap) { depth++; s = 0; continue; }
    int cached = a >= (uint64_t)cache && a < (uint64_t)cache + cs;
    if (cached && (r.protection & VM_PROT_EXECUTE)) continue;
    static int d[65536];
    for (uint64_t o = 0; o < s; o += 65536 * P) {
      uint64_t k = (s - o < 65536 * P ? s - o : 65536 * P) / P; mach_vm_size_t kk = k;
      if (mach_vm_page_range_query(t, a + o, k * P, (mach_vm_address_t)d, &kk)) break;
      for (uint64_t i = 0; i < k; i++) {
        if (!(d[i] & (VM_PAGE_QUERY_PAGE_PRESENT | VM_PAGE_QUERY_PAGE_PAGED_OUT))) continue;
        uint64_t at = a + o + i * P; char key[64]; const struct seg *f = 0; int others = 0;
        if (cached) for (int j = 0; j < nseg && segs[j].s < at + P; j++) if (segs[j].e > at) { if (!f || (!f->loaded && segs[j].loaded)) f = &segs[j]; others++; }
        if (cached) snprintf(key, 64, "cache %s %s", f ? f->name : "?", f && f->loaded ? "loaded" : "unused");
        else snprintf(key, 64, "tag %d prot %d%s", r.user_tag, r.protection, r.external_pager ? " file" : "");
        struct group *w = group(key); int priv = !(d[i] & VM_PAGE_QUERY_PAGE_EXTERNAL);
        if (d[i] & VM_PAGE_QUERY_PAGE_PAGED_OUT) w->paged++; else if (priv) w->internal++; else w->external++;
        if (d[i] & VM_PAGE_QUERY_PAGE_DIRTY) w->dirty++;
        if (n > 2 && priv) printf("  %llx %-28s %x depth %d share %d ref %d %s\n", at, key, d[i], depth, r.share_mode, r.ref_count, f ? strrchr(f->lib, '/') + 1 : "");
      }
    }
  }
  for (int i = 0; i < ng; i++) printf("%-40s private %6llu KB  file %6llu KB  dirty %6llu KB  out %llu\n", g[i].key, g[i].internal * 16, g[i].external * 16, g[i].dirty * 16, g[i].paged * 16);
}
