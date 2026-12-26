#include "../freezing/page_restoring.h"
#include "../target_program/memory_map.h"
#include "../target_program/threads.h"
#include "system_calls_linux.h"
#include "touched_pages.h"

#include <signal.h>
#include <stdint.h>
#include <sys/syscall.h>

static struct signal_action next_handler; // the program's own

/** Another thread may have put the page back between the fault and here. So a fault that isn't ours is tried once
 *  more, before we believe it. */
static int seen_before(uint64_t address, uint64_t instruction) {
  enum { SLOTS = 16 };
  static struct {
    uint64_t address, instruction;
    uint32_t thread, wake_ups;
  } seen[SLOTS];
  uint32_t wake_ups = frozen_memory()->wake_ups;
  uint32_t thread = (uint32_t)CALL1(SYS_gettid, 0);
  uint32_t slot = thread % SLOTS;
  int same = seen[slot].thread == thread && seen[slot].address == address && seen[slot].instruction == instruction &&
             seen[slot].wake_ups == wake_ups;
  seen[slot].thread = thread;
  seen[slot].address = address;
  seen[slot].instruction = instruction;
  seen[slot].wake_ups = wake_ups;
  return same;
}
static void on_access(int number, struct signal_info *info, struct signal_context *context) {
  struct frozen_memory *f = frozen_memory();
  uint64_t address = (uint64_t)info->address;
  take_lock_urgently(&f->lock);
  const struct mapping *region = f->frozen ? find_region(f, address) : 0;
  int ours = 1;
  if (region) {
    restore_page(f, region, address);
    wake_if_expensive(f);
  } else if (f->wake_ups && !seen_before(address, context->rip)) {
    ours = 1;
  } else {
    wake(f); // the program's handler can't be interrupted by another SIGSEGV
    ours = 0;
  }
  struct signal_action action = next_handler;
  release_lock(&f->lock);
  if (!ours) pass_on(action, number, info, context);
}
void catch_touched_pages(void) { take_over(SIGSEGV, on_access, &next_handler); }
