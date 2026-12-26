// Reads the files in which Linux describes a process.
#pragma once
#include <stdint.h>

struct reader {
  long file;
  uint32_t size, at;
  uint8_t buffer[1024];
};
void open_reader(struct reader *r, const char *path);
/** "/proc/self/task/<id>/<file>" */
void open_thread_file(struct reader *r, uint32_t id, const char *file);
void close_reader(struct reader *r);
int digit(int c);
/** Reads a number, and the character after it into *end. Accepts 0x. */
uint64_t next_number(struct reader *r, uint32_t base, int *end);
int skip_to(struct reader *r, int wanted);
