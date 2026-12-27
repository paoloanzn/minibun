// What the threads of a Mac program may do while memory is evicted.
#pragma once
#include "../target_program/memory_map.h"
#include "system_calls.h" // IWYU pragma: export

#include <stdint.h>

/** Whether a thread that is stopped at this instruction is in a system call, or has just left one. */
int is_after_system_call(uint64_t instruction);
/** Finds what a system call accesses. Returns 0 if that isn't known. */
int find_accesses(int call, const uint64_t *arguments, struct range *found);
/** Whether libraries make this system call with memory that we can't find out about. */
int uses_hidden_memory(int call);
/** Whether a thread is in a system function that may access any memory. */
int is_in_unknown_call(void);
/** Between these two, everything is accessible, and nothing is evicted. */
void begin_unknown_call(void);
void end_unknown_call(void);
void pin_signal_stacks(struct memory_map *map);
/** Whether the program wants to know about signals, other than those of a crash. Then the kernel may write to the stack
 *  of any thread at any time. */
int handles_signals(void);
