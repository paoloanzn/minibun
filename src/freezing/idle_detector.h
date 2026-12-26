// Decides when saving memory is worth it, and does it.
#pragma once
#include <stdnoreturn.h>

/** What our own thread does. */
noreturn void detect_idle(void);
