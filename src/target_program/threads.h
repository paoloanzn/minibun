// The threads of the program we are in: how to stop all of them for a moment, and what that takes.
#pragma once
#include "memory_map.h"

#include <stdint.h>

struct lock {
  int taken;
  uint32_t waiting; // program threads that want it
};
void take_lock(struct lock *lock);
/** For program threads: tells a freeze in progress that someone is waiting. */
void take_lock_urgently(struct lock *lock);
/** Lets the program's threads go first. */
void take_lock_patiently(struct lock *lock);
void release_lock(struct lock *lock);

/** Gets every thread to take part in a freeze. From then on, its system calls are caught. Returns 0 if one of them has
 *  something else to do. */
int stop_threads(struct memory_map *map, uint32_t freeze_number);
/** Pins what the threads need while they sleep. `again` if this isn't the first pass of the freeze. Returns 0 if one of
 *  them isn't asleep any more. */
int pin_threads(struct memory_map *map, uint32_t freeze_number, int again);
/** System calls work as usual again. */
void release_threads(void);
/** How much thread-local memory the program itself has. */
void set_thread_local_size(uint64_t size);

/** What a thread does when a signal asks it to take part. Returns 0 if the signal wasn't about that. */
struct signal_info;
struct signal_context;
int take_part(const struct signal_info *info, struct signal_context *context);

#define US 1000UL // nanoseconds
uint64_t now_ns(void);
/** Processor time that all threads have used. */
uint64_t cpu_ns(void);
void sleep_ns(uint64_t duration);
