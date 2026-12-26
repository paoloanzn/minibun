// Where minibun is: its variables, then its code. Both are one block next to the program, which the patcher makes room
// for.
#pragma once
#include <stdint.h>

#define HIDDEN __attribute__((visibility("hidden")))
extern HIDDEN const uint8_t minibun_data[];
extern HIDDEN const uint8_t minibun_image[], minibun_image_end[];
