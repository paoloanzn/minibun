#include "idle_detector.h"

#include "../compression/page_codec.h"
#include "../target_program/memory_map.h"
#include "../target_program/threads.h"
#include "page_eviction.h"
#include "page_restoring.h"

#include <stdint.h>
#include <stdnoreturn.h>

enum {
  BUSY_SHARE = 20,          // the program works if it uses more than one part in this many of a processor
  CODE_PAGE_NS = 500,       // estimated cost of mapping a page of code again
  FORGET_AFTER_US = 300000, // forget the compressed pages once the program has worked this long after waking up
  CODE_GROWTH_PAGES = 1024 / (PAGE / 4096), // give code pages back when this many came in, while busy
  CODE_IDLE_PAGES = 64 / (PAGE / 4096),     // or when idle
  FREEZE_PAGE_NS = 60000 * (PAGE / 4096),   // estimated cost per page of compressing everything, and putting it back
};
/** When to do something about memory. */
#ifndef MINIBUN_EAGER
enum {
  TICK_BUSY_US = 5000,     // how often to look while the program works
  TICK_IDLE_US = 100000,   // and at most how long to wait when it doesn't
  TICK_FROZEN_US = 250000, // and once it is frozen
  TICK_TOUCHED_US = 5000,  // unless it does something
  QUIET_US = 250000,       // freeze when the program used less than one part in QUIET_SHARE of this time
  QUIET_SHARE = 50,
  CREDIT_SHARE = 20,                   // but spend at most one part in this many of the time on it, and on upkeep
  MAX_CREDIT_US = 100000,              // which can be saved up
  REFREEZE_PAGES = 16 / (PAGE / 4096), // evict what has come back when it is more than this
  REFREEZE_SHARE = 64,                 // and more than one part in this many of all evicted pages
  REFREEZE_US = 20000,                 // but not more often than this
};
#else
/** For tests: at every opportunity, whatever it costs. */
enum {
  TICK_BUSY_US = 2000,
  TICK_IDLE_US = 5000,
  TICK_FROZEN_US = 5000,
  TICK_TOUCHED_US = 2000,
  QUIET_US = 15000,
  QUIET_SHARE = 2,
  CREDIT_SHARE = 1,
  MAX_CREDIT_US = 100000000,
  REFREEZE_PAGES = 0,
  REFREEZE_SHARE = 1 << 30,
  REFREEZE_US = 5000,
};
#endif

struct detector {
  uint64_t tick_us, last_cpu, last_time;
  uint64_t quiet_since, quiet_cpu; // CPU time used when the quiet spell started
  uint64_t code_floor;             // resident file pages after the last trim
  long credit_ns;                  // CPU time that may be spent on freezing
  long upkeep_ns;                  // and on keeping it that way. One freeze can use up the other for seconds.
  int was_frozen;
  uint64_t last_freeze;
  uint64_t awake_cpu; // CPU time used when the program last woke up
};

static void trim_code(struct detector *d, uint64_t growth) {
  uint64_t all = 0;
  uint64_t file = 0;
  resident_pages(&all, &file);
  if (file < d->code_floor) d->code_floor = file;
  if (file <= d->code_floor + growth) return;
  drop_code();
  d->upkeep_ns -= (long)((file - d->code_floor) * CODE_PAGE_NS);
  resident_pages(&all, &d->code_floor);
}
static void start_quiet(struct detector *d, uint64_t now) {
  d->quiet_since = now;
  d->quiet_cpu = cpu_ns();
}
static void go_to_sleep(struct frozen_memory *f, struct detector *d, uint64_t now) {
  uint64_t before = cpu_ns();
  find_code();
  int done = freeze();
  d->credit_ns -= (long)(cpu_ns() - before) * 2; // waking costs something too
  start_quiet(d, now);
  if (!done) return;
  f->tolerable = max(REFREEZE_PAGES, f->archive.count / REFREEZE_SHARE);
  d->was_frozen = 1;
  d->last_freeze = now;
  track_code(1);
  d->code_floor = 0;
  trim_code(d, 0);
}
/** If the program is in the middle of something, the next look at it is a new chance. */
static void freeze_again(struct detector *d) {
  uint64_t before = cpu_ns();
  int done = freeze();
  drop_code(); // it costs little on top
  d->upkeep_ns -= (long)(cpu_ns() - before);
  if (done) d->last_freeze = now_ns();
}
/** What to do once the program has woken up. */
static void after_waking(struct frozen_memory *f, struct detector *d, uint64_t now, uint64_t cpu) {
  if (d->was_frozen) {
    track_code(0);
    d->was_frozen = 0;
    d->awake_cpu = cpu;
    start_quiet(d, now);
  }
  if (f->archive.area_size && cpu - d->awake_cpu > FORGET_AFTER_US * US) forget_archive();
}
static int came_back(const struct frozen_memory *f, const struct detector *d, uint64_t now) {
  return f->restored_pages > f->tolerable && now - d->last_freeze > REFREEZE_US * US;
}
/** Freezing pays off if the program stays quiet for longer than it takes. Nobody knows, but if it has been quiet for
 * that long already, it is likely. Otherwise, a program that waits for something while it starts would be frozen there.
 */
static uint64_t patience_ns(void) {
  uint64_t all = 0;
  uint64_t file = 0;
  resident_pages(&all, &file);
  return max(QUIET_US * US, (all - min(file, all)) * FREEZE_PAGE_NS);
}
/** Saves memory where it is worth it. */
static void save_memory(struct frozen_memory *f, struct detector *d, uint64_t now, int busy) {
  int frozen = d->was_frozen;
  int affordable = d->upkeep_ns > 0;
  // Few pages of code come in while it is frozen or does little, so there it costs next to nothing.
  if (frozen || affordable || !busy) trim_code(d, busy && !frozen ? CODE_GROWTH_PAGES : CODE_IDLE_PAGES);
  if (f->hopeless) return;
  if (frozen && affordable && !busy && came_back(f, d, now)) freeze_again(d);
  if (!frozen && d->credit_ns > 0 && now - d->quiet_since > patience_ns()) go_to_sleep(f, d, now);
}
static long add_credit(long credit, uint64_t passed) {
  credit += (long)(passed / CREDIT_SHARE);
  return credit < (long)(MAX_CREDIT_US * US) ? credit : (long)(MAX_CREDIT_US * US);
}
static void tick(struct frozen_memory *f, struct detector *d) {
  uint64_t now = now_ns();
  uint64_t cpu = cpu_ns();
  uint64_t passed = now - d->last_time;
  int busy = cpu - d->last_cpu > passed / BUSY_SHARE;
  __atomic_store_n(&f->spent_ns, 0, __ATOMIC_RELAXED);
  if (!__atomic_load_n(&f->frozen, __ATOMIC_ACQUIRE)) after_waking(f, d, now, cpu);
  if (cpu - d->quiet_cpu > max(QUIET_US * US, now - d->quiet_since) / QUIET_SHARE) start_quiet(d, now);
  d->credit_ns = add_credit(d->credit_ns, passed);
  d->upkeep_ns = add_credit(d->upkeep_ns, passed);
  d->tick_us = busy ? TICK_BUSY_US : min(d->tick_us * 2, d->was_frozen ? TICK_FROZEN_US : TICK_IDLE_US);
  d->last_time = now;
  save_memory(f, d, now, busy);
  d->last_cpu = cpu_ns(); // what we used ourselves doesn't make the program busy
}
/** While it is frozen, there is nothing to do until the program touches something. */
static void wait_for_tick(struct frozen_memory *f, struct detector *d) {
  if (d->was_frozen && !__atomic_load_n(&f->touched, __ATOMIC_RELAXED)) {
    wait_for_change(&f->touched, 0, TICK_FROZEN_US * US);
    if (!__atomic_load_n(&f->touched, __ATOMIC_RELAXED)) return;
    d->tick_us = TICK_TOUCHED_US;
  }
  sleep_ns(d->tick_us * US);
}
noreturn void detect_idle(void) {
  struct frozen_memory *f = frozen_memory();
  struct detector d = {.tick_us = TICK_BUSY_US, .last_cpu = cpu_ns(), .last_time = now_ns()};
  start_quiet(&d, d.last_time);
  d.credit_ns = d.upkeep_ns = (long)(MAX_CREDIT_US * US);
  for (;;) {
    wait_for_tick(f, &d);
    tick(f, &d);
  }
}
