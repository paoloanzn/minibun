// Compresses the program's private memory, and makes it inaccessible.
#pragma once
#include "../target_program/memory_map.h"
#include "page_restoring.h"

#include <stdint.h>

/** Evicts everything, or what has come back if it is frozen already. Returns 0 if the program did something. */
int freeze(void);
/** Whether that is in progress. The caller holds the lock. */
int is_evicting(void);
/** Puts back what a system call is about to access, and keeps it until the program wakes up. The caller holds the lock.
 */
void keep_accessible(struct frozen_memory *f, struct range range);
/** The compressed pages are kept after waking up, until this. */
void forget_archive(void);
