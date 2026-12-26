// The dynamic linker calls this in place of main(). It starts threads of our own, and goes on to the program.
#include "../compression/page_codec.h"
#include "../freezing/idle_detector.h"
#include "../freezing/page_restoring.h"
#include "../interception/system_calls.h"
#include "../interception/touched_pages.h"
#include "../target_program/memory_map.h"
#include "entry_point.h"

#include <dlfcn.h>
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <mach/mach.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

typedef int main_function(int argc, char **argv, char **environment, char **apple);
typedef void *find_function(void *library, const char *name);

enum { NAMES_SIZE = 4096 };
/** Filled in by the patcher (see src/patcher/macho.cpp). Addresses count from minibun_image. */
__attribute__((used, section("__TEXT,__minibun"))) static const volatile struct {
  char magic[8];
  int64_t program;        // where its header is
  int64_t main;           // its own one
  int64_t find;           // where the program has the address of dlsym()
  int64_t known;          // whether the patcher knows all functions that it imports
  int64_t operators;      // whether it has operators new and delete of its own, for libraries too
  char names[NAMES_SIZE]; // of the functions that we import
} header = {.magic = {'m', 'i', 'n', 'i', 'b', 'u', 'n', '1'}};

extern HIDDEN uint64_t imports[] __asm("section$start$__DATA_CONST$__got");
extern HIDDEN uint64_t imports_end[] __asm("section$end$__DATA_CONST$__got");

const uint8_t *program_header(void) { return minibun_image + header.program; }
int is_program_known(void) { return header.known != 0; }

/** The dynamic linker doesn't know that we import anything. The patcher has left the place of each name instead. */
static void link_imports(void) {
  find_function *find = *(find_function *const *)(minibun_image + header.find);
  for (uint64_t *import = imports; import < imports_end; import++) {
    *import = (uint64_t)find(RTLD_DEFAULT, (const char *)header.names + *import);
  }
}

/** The dynamic linker would have libraries use the program's operators new and delete, all of those that the system
 * has, loaded or not, which takes 7 MB. So the patcher tells it not to, and we do the same only for those that are
 * loaded. */
static const char operators[][40] = {
    "_Znwm",
    "_ZnwmRKSt9nothrow_t",
    "_ZnwmSt11align_val_t",
    "_ZnwmSt11align_val_tRKSt9nothrow_t",
    "_Znam",
    "_ZnamRKSt9nothrow_t",
    "_ZnamSt11align_val_t",
    "_ZnamSt11align_val_tRKSt9nothrow_t",
    "_ZdlPv",
    "_ZdlPvRKSt9nothrow_t",
    "_ZdlPvSt11align_val_t",
    "_ZdlPvSt11align_val_tRKSt9nothrow_t",
    "_ZdaPv",
    "_ZdaPvRKSt9nothrow_t",
    "_ZdaPvSt11align_val_t",
    "_ZdaPvSt11align_val_tRKSt9nothrow_t",
    "_ZdlPvm",
    "_ZdaPvm",
    "_ZdlPvmSt11align_val_t",
    "_ZdaPvmSt11align_val_t",
};
enum { OPERATORS = sizeof operators / sizeof *operators };
static struct {
  uint64_t system, program;
} addresses[OPERATORS];

static uint64_t replacement_of(uint64_t address) {
  for (uint32_t i = 0; i < OPERATORS; i++) {
    if (address == addresses[i].system) return addresses[i].program;
  }
  return 0;
}
static void replace_operators_in(const struct segment_command_64 *segment, uint64_t start, void *unused) {
  (void)unused;
  if (!(segment->maxprot & VM_PROT_WRITE) || start % WORD) return;
  for (uint64_t at = start; at < start + segment->filesize; at += WORD) {
    uint64_t program = replacement_of(*(const uint64_t *)at);
    if (!program) continue;
    int constant = segment->flags & SG_READ_ONLY || strstr(segment->segname, "_CONST");
    if (constant) protect(PAGE_DOWN(at), PAGE, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY);
    *(uint64_t *)at = program;
    if (constant) protect(PAGE_DOWN(at), PAGE, VM_PROT_READ);
  }
}
/** The dynamic linker calls this for each library that is there, and later before each new one starts. */
static void replace_operators(const struct mach_header *library, intptr_t slide) {
  (void)slide;
  if ((const uint8_t *)library != program_header())
    for_each_segment((const struct mach_header_64 *)library, replace_operators_in, 0);
}
static void find_operators(void) {
  void *library = dlopen("/usr/lib/libc++.1.dylib", RTLD_NOLOAD | RTLD_LAZY);
  for (uint32_t i = 0; library && i < OPERATORS; i++) {
    addresses[i].program = (uint64_t)dlsym(RTLD_MAIN_ONLY, operators[i]);
    if (addresses[i].program) addresses[i].system = (uint64_t)dlsym(library, operators[i]);
  }
  _dyld_register_func_for_add_image(replace_operators);
}

static void *run_detector(void *unused) {
  (void)unused;
  pthread_setname_np("minibun");
  detect_idle();
}
static void start(void) {
  uint64_t seed = 0;
  arc4random_buf(&seed, sizeof seed);
  if (!open_memory() || !prepare_frozen_memory(seed)) return;
  // The program's signal handlers must not run on our threads.
  sigset_t all = 0;
  sigset_t old = 0;
  pthread_t thread = 0;
  sigfillset(&all);
  pthread_sigmask(SIG_SETMASK, &all, &old);
  catch_touched_pages();
  catch_system_calls();
  find_code();
  if (!pthread_create(&thread, 0, run_detector, 0)) pthread_detach(thread);
  pthread_sigmask(SIG_SETMASK, &old, 0);
}
__attribute__((visibility("default"))) int minibun_main(int argc, char **argv, char **environment, char **apple);
int minibun_main(int argc, char **argv, char **environment, char **apple) {
  link_imports();
  if (header.operators) find_operators();
  const char *setting = getenv("MINIBUN"); // NOLINT(concurrency-mt-unsafe): there is one thread
  if (!setting || strcmp(setting, "0") != 0) start();
  return ((main_function *)(minibun_image + header.main))(argc, argv, environment, apple);
}
