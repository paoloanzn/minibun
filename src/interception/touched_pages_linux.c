#include "../freezing/page_restoring.h"
#include "system_calls_linux.h"
#include "touched_pages.h"

#include <signal.h>
#include <stdint.h>
#include <sys/syscall.h>

static struct signal_action next_handler; // the program's own

static void on_access(int number, struct signal_info *info, struct signal_context *context) {
  struct frozen_memory *f = frozen_memory();
  const struct touch touch = {(uint64_t)info->address, context->rip, (uint32_t)CALL1(SYS_gettid, 0)};
  take_lock_urgently(&f->lock);
  int ours = restore_touched(f, &touch);
  struct signal_action action = next_handler;
  release_lock(&f->lock);
  if (!ours) pass_on(action, number, info, context);
}
void catch_touched_pages(void) { take_over(SIGSEGV, on_access, &next_handler); }
