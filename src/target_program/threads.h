// The threads of the program we are in: how to stop all of them for a moment, and what that takes.
#pragma once
#include "memory_map.h"

#include <stdint.h>

/** Gets every thread to take part in a freeze. From then on, its system calls are caught. Returns 0 if one of them has
 *  something else to do. */
int stop_threads(struct memory_map *map, uint32_t freeze_number);
/** Pins what the threads need while they sleep. `again` if this isn't the first pass of the freeze. Returns 0 if one of
 *  them isn't asleep any more. */
int pin_threads(struct memory_map *map, uint32_t freeze_number, int again);
/** Stops all threads until resume_threads(), and pins what they need. Returns 0 if one of them isn't asleep. */
int pause_threads(struct memory_map *map);
void resume_threads(void);
#ifdef __APPLE__
/** Whether the system had threads ready to run code of its own, when we stopped them last. */
int has_idle_workers(void);
/** Whether stacks of threads that wait can be evicted. */
int can_evict_stacks(void);
#endif
/** System calls work as usual again. */
void release_threads(void);

#define US 1000UL // nanoseconds
uint64_t now_ns(void);
/** Processor time that all threads have used. */
uint64_t cpu_ns(void);
void sleep_ns(uint64_t duration);
/** Sleeps until wake_waiter(), unless *value is something else already. May also return for no reason. */
void wait_while(const int *value, int expected);
void wait_for_change(const int *value, int expected, uint64_t at_most_ns);
void wake_waiter(const int *value);
