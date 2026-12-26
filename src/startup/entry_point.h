// Where minibun is: its variables, then its code on Linux, and the other way round on macOS. Both are one block next to
// the program, which the patcher makes room for.
#pragma once
#include <stdint.h>

#define HIDDEN __attribute__((visibility("hidden")))
#ifdef __APPLE__
extern HIDDEN const uint8_t minibun_image[] __asm("segment$start$__TEXT");
extern HIDDEN const uint8_t minibun_image_end[] __asm("segment$end$__DATA");
/** The program's Mach-O header, which is the start of it. We come right after its end. */
const uint8_t *program_header(void);
#else
extern HIDDEN const uint8_t minibun_data[];
extern HIDDEN const uint8_t minibun_image[], minibun_image_end[];
#endif
