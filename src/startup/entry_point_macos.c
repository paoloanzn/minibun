// The dynamic linker calls this in place of main(). It starts threads of our own, and goes on to the program.
#include "../freezing/idle_detector.h"
#include "../freezing/page_restoring.h"
#include "../interception/system_calls.h"
#include "../interception/touched_pages.h"
#include "../target_program/memory_map.h"
#include "entry_point.h"

#include <dlfcn.h>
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
  const char *setting = getenv("MINIBUN"); // NOLINT(concurrency-mt-unsafe): there is one thread
  if (!setting || strcmp(setting, "0") != 0) start();
  return ((main_function *)(minibun_image + header.main))(argc, argv, environment, apple);
}
