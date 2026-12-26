// While pages are evicted, a system call would fail where the program itself would be sent a signal. So system calls
// are caught too, and what they are about to access is put back first.
#pragma once

/** Must be called before each freeze: the program may have installed signal handlers since. */
void catch_system_calls(void);
