// Compresses the program's private memory, and makes it inaccessible.
#pragma once
#include "../target_program/memory_map.h"

/** Evicts everything, or what has come back if it is frozen already. Returns 0 if the program did something. */
int freeze(void);
/** Keeps a range accessible if a freeze is in progress. Returns 0 if there are too many of them. The caller holds the
 *  lock. */
int keep_accessible(struct range range);
/** The compressed pages are kept after waking up, until this. */
void forget_archive(void);
