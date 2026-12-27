// When the program touches an evicted page, it is put back, and the program goes on as if nothing had happened.
#pragma once
#include <stdint.h>
#ifdef __APPLE__
#include <mach/mach.h>
#endif

/** Must be called before each freeze: the program may have installed signal handlers since. */
void catch_touched_pages(void);
#ifdef __APPLE__
/** Whether it is the thread that puts pages back there. */
int is_our_thread(uint32_t thread);
/** An address in its stack. */
uint64_t our_stack(void);
/** That thread is a danger to itself where even its own libraries can become inaccessible. */
void pause_answers(void);
void resume_answers(void);
/** For the program to call instead: it wants to know about some accesses too, but we have to look first. */
kern_return_t our_thread_set_exception_ports(thread_act_t thread, exception_mask_t mask, mach_port_t port,
                                             exception_behavior_t behavior, thread_state_flavor_t flavor);
#endif
