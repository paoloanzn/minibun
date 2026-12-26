// When the program touches an evicted page, it is put back, and the program goes on as if nothing had happened.
#pragma once

/** Must be called before each freeze: the program may have installed signal handlers since. */
void catch_touched_pages(void);
