// Repeats (LZ77) and literals, both in Huffman codes. The codes are fixed, made from many real heap pages, so there
// is no table to store with each page. A page is a series of
//   literal count, literals, match length, match distance
// where numbers are a code for their magnitude, then the bits below the highest one.
#include "page_codec.h"

#include <stdint.h>
#include <string.h>

enum { SIZE_BITS = 4, BYTE_BITS = 8, WORD_BITS = 64 };
enum { LITERALS = 256, COUNTS = 14, LENGTHS = 25, DISTANCES = 26, LITERAL_BITS = 11, NUMBER_BITS = 9 };
enum { MIN_MATCH = 4, MIN_REPEAT = 2, SMALL_LENGTHS = 16, SMALL_BITS = 4, FIRST_UNALIGNED = 12 };
/** The longest runs that there are symbols for. Only pages of more than 4 KB can have longer ones. */
enum { MAX_LITERALS = 8191, MAX_MATCH = 8192 };
enum { HASH_BITS = 12, MAX_CHAIN = 6, NOWHERE = 0xffff };

/** How many bits each symbol takes. */
static const uint8_t literal_sizes[LITERALS] = {
    4, 6, 6,  7, 6, 7,  7,  7,  7, 7, 8,  8,  8,  8,  8,  8,  6, 8, 8, 8,  7, 8,  8,  8,  7, 8, 8,  8,  8,  8,  8,  8,
    5, 8, 8,  8, 8, 9,  9,  9,  8, 9, 9,  9,  9,  9,  9,  9,  7, 9, 9, 9,  8, 8,  9,  9,  8, 9, 9,  9,  9,  9,  9,  9,
    5, 8, 8,  8, 8, 8,  8,  8,  7, 8, 9,  9,  8,  9,  9,  8,  7, 9, 8, 8,  8, 8,  9,  9,  8, 9, 9,  9,  9,  9,  9,  8,
    6, 7, 9,  8, 8, 7,  9,  9,  8, 7, 9,  9,  8,  8,  8,  8,  7, 9, 7, 8,  7, 8,  9,  9,  8, 9, 9,  9,  9,  9,  8,  8,
    5, 9, 9,  9, 8, 9,  9,  9,  8, 8, 9,  8,  9,  9,  9,  9,  7, 9, 9, 9,  8, 10, 9,  10, 8, 9, 10, 9,  9,  9,  10, 8,
    6, 9, 10, 9, 9, 9,  10, 10, 8, 9, 10, 10, 10, 10, 10, 10, 7, 8, 9, 9,  9, 10, 9,  9,  8, 9, 9,  9,  10, 10, 10, 9,
    6, 9, 9,  9, 9, 10, 9,  9,  8, 9, 10, 10, 9,  10, 9,  10, 7, 9, 9, 10, 9, 10, 10, 10, 8, 9, 10, 10, 10, 9,  10, 10,
    6, 9, 10, 9, 9, 9,  10, 9,  8, 9, 9,  9,  9,  9,  9,  9,  7, 8, 9, 9,  8, 9,  8,  9,  8, 8, 9,  8,  9,  10, 8,  7,
};
static const uint8_t count_sizes[COUNTS] = {
    3, 1, 2, 4, 5, 6, 9, 9, 9, 9, 9, 9, 9, 9,
};
static const uint8_t length_sizes[LENGTHS] = {
    5, 5, 4, 4, 3, 2, 4, 5, 7, 6, 6, 7, 6, 5, 5, 8, 3, 4, 6, 9, 9, 9, 9, 9, 9,
};
static const uint8_t distance_sizes[DISTANCES] = {
    1, 5, 5, 4, 4, 4, 5, 5, 6, 7, 9, 9, 4, 9, 7, 6, 6, 7, 6, 7, 7, 7, 8, 9, 9, 9,
};
struct codes {
  uint16_t literals[LITERALS], counts[COUNTS], lengths[LENGTHS], distances[DISTANCES];
};
/** For any next bits, the symbol they start with, and its size in the lowest SIZE_BITS bits. */
struct decoder {
  uint16_t literals[1 << LITERAL_BITS], counts[1 << NUMBER_BITS], lengths[1 << NUMBER_BITS],
      distances[1 << NUMBER_BITS];
};

static uint32_t reverse_bits(uint32_t code, uint32_t size) {
  uint32_t reversed = 0;
  for (uint32_t bit = 0; bit < size; bit++) reversed |= (code >> bit & 1) << (size - 1 - bit);
  return reversed;
}
/** Codes are given out in order of size, then symbol. They are stored with the first bit lowest. */
struct code_maker {
  const uint8_t *sizes; // one per symbol
  uint32_t count, max_size;
  uint16_t *codes, *decoder; // what to fill. One of them can be 0.
};
static void add_code(const struct code_maker *m, uint32_t symbol, uint32_t code) {
  uint32_t size = m->sizes[symbol];
  if (m->codes) m->codes[symbol] = (uint16_t)code;
  for (uint32_t i = code; m->decoder && i < 1U << m->max_size; i += 1U << size) {
    m->decoder[i] = (uint16_t)(symbol << SIZE_BITS | size);
  }
}
static void make_codes(struct code_maker m) {
  uint32_t code = 0;
  for (uint32_t size = 1; size <= m.max_size; size++, code <<= 1) {
    for (uint32_t symbol = 0; symbol < m.count; symbol++) {
      if (m.sizes[symbol] == size) add_code(&m, symbol, reverse_bits(code++, size));
    }
  }
}
static void make_encoder(struct codes *c) {
  make_codes((struct code_maker){literal_sizes, LITERALS, LITERAL_BITS, c->literals, 0});
  make_codes((struct code_maker){count_sizes, COUNTS, NUMBER_BITS, c->counts, 0});
  make_codes((struct code_maker){length_sizes, LENGTHS, NUMBER_BITS, c->lengths, 0});
  make_codes((struct code_maker){distance_sizes, DISTANCES, NUMBER_BITS, c->distances, 0});
}
static struct decoder decoder;
void prepare_unpacking(void) {
  struct decoder *d = &decoder;
  make_codes((struct code_maker){literal_sizes, LITERALS, LITERAL_BITS, 0, d->literals});
  make_codes((struct code_maker){count_sizes, COUNTS, NUMBER_BITS, 0, d->counts});
  make_codes((struct code_maker){length_sizes, LENGTHS, NUMBER_BITS, 0, d->lengths});
  make_codes((struct code_maker){distance_sizes, DISTANCES, NUMBER_BITS, 0, d->distances});
}

/** Position of the highest bit set. */
static uint32_t highest_bit(uint32_t value) { return (uint32_t)__builtin_clz(1) - (uint32_t)__builtin_clz(value); }
static uint32_t load32(const uint8_t *p) {
  uint32_t value = 0;
  __builtin_memcpy(&value, p, sizeof value);
  return value;
}

static void store64(uint8_t *p, uint64_t value) { __builtin_memcpy(p, &value, sizeof value); }

struct packer {
  const uint8_t *page;
  uint8_t *out;
  uint64_t bits;
  uint32_t bit_count;
  uint32_t distance; // the last one
  struct codes codes;
  uint16_t newest[1 << HASH_BITS]; // position with this hash
  uint16_t older[PAGE];            // the one before each position with the same hash
};
_Static_assert(sizeof(struct packer) <= PACKER_SIZE, "PACKER_SIZE is too small");
void prepare_packer(void *memory) { make_encoder(&((struct packer *)memory)->codes); }

struct match {
  uint32_t length, distance;
};

static void put_bits(struct packer *p, uint32_t value, uint32_t count) {
  p->bits |= (uint64_t)value << p->bit_count;
  p->bit_count += count;
  __builtin_memcpy(p->out, &p->bits, sizeof p->bits);
  p->out += p->bit_count / 8;
  p->bits >>= p->bit_count & ~7U;
  p->bit_count &= 7;
}
/** The bits below the highest one. */
static void put_rest(struct packer *p, uint32_t value) {
  uint32_t count = highest_bit(value);
  put_bits(p, value & ((1U << count) - 1), count);
}
static void put_literals(struct packer *p, uint32_t start, uint32_t end) {
  uint32_t count = end - start;
  uint32_t symbol = count ? highest_bit(count) + 1 : 0;
  put_bits(p, p->codes.counts[symbol], count_sizes[symbol]);
  if (count) put_rest(p, count);
  for (uint32_t i = start; i < end; i++) put_bits(p, p->codes.literals[p->page[i]], literal_sizes[p->page[i]]);
}
/** Distances are often multiples of 8, or the same as before. */
static uint32_t distance_symbol(const struct packer *p, uint32_t distance) {
  if (distance == p->distance) return 0;
  return distance % WORD ? FIRST_UNALIGNED + highest_bit(distance) : 1 + highest_bit(distance / WORD);
}
static void put_match(struct packer *p, struct match m) {
  uint32_t length = m.length - MIN_REPEAT;
  uint32_t symbol = length < SMALL_LENGTHS ? length : SMALL_LENGTHS + highest_bit(length) - SMALL_BITS;
  put_bits(p, p->codes.lengths[symbol], length_sizes[symbol]);
  if (length >= SMALL_LENGTHS) put_rest(p, length);
  symbol = distance_symbol(p, m.distance);
  put_bits(p, p->codes.distances[symbol], distance_sizes[symbol]);
  if (symbol) put_rest(p, symbol < FIRST_UNALIGNED ? m.distance / WORD : m.distance);
  p->distance = m.distance;
}

static uint32_t match_length(const uint8_t *page, uint32_t a, uint32_t b) {
  uint32_t start = b;
  uint32_t end = PAGE - start < MAX_MATCH ? PAGE : start + MAX_MATCH;
  while (b + WORD <= end) {
    uint64_t difference = load64(page + a) ^ load64(page + b);
    if (difference) return b - start + (uint32_t)__builtin_ctzl(difference) / 8;
    a += WORD;
    b += WORD;
  }
  while (b < end && page[a] == page[b]) a++, b++;
  return b - start;
}
static uint16_t *hash_slot(struct packer *p, uint32_t at) {
  const uint32_t multiplier = 2654435761U; // 2^32 divided by the golden ratio
  return &p->newest[load32(p->page + at) * multiplier >> (32 - HASH_BITS)];
}
static void remember(struct packer *p, uint32_t at) {
  if (at + MIN_MATCH > PAGE) return;
  uint16_t *slot = hash_slot(p, at);
  p->older[at] = *slot;
  *slot = (uint16_t)at;
}
/** Roughly how many bits a match saves. */
static long gain(const struct packer *p, struct match m) {
  const long literal_cost = 4;
  const long match_cost = 8;
  return (long)m.length * literal_cost -
         (m.distance == p->distance ? match_cost / 2 : match_cost + (long)highest_bit(m.distance));
}
static struct match find_match(struct packer *p, uint32_t at) {
  struct match best = {0, 1};
  long best_gain = 0;
  if (at >= p->distance) {
    struct match m = {match_length(p->page, at - p->distance, at), p->distance};
    if (m.length >= MIN_REPEAT && gain(p, m) > 0) best = m, best_gain = gain(p, m);
  }
  if (at + MIN_MATCH > PAGE) return best;
  uint32_t candidate = *hash_slot(p, at);
  for (uint32_t i = 0; i < MAX_CHAIN && candidate != NOWHERE; i++, candidate = p->older[candidate]) {
    struct match m = {match_length(p->page, candidate, at), at - candidate};
    if (m.length >= MIN_MATCH && gain(p, m) > best_gain) best = m, best_gain = gain(p, m);
  }
  return best;
}
/** Makes what is in a match available to later ones. */
static void remember_match(struct packer *p, uint32_t at, uint32_t length) {
  // Most of what is worth finding again starts at a multiple of 8.
  uint32_t step = length < SMALL_LENGTHS ? 1 : WORD;
  for (uint32_t i = step == 1 ? at : (at + WORD - 1) / WORD * WORD; i < at + length; i += step) remember(p, i);
}
/** For pages that don't get smaller. */
static uint32_t copy_page(const uint8_t *page, uint8_t *out) {
  memcpy(out, page, PAGE);
  return PAGE;
}
uint32_t pack_page(void *memory, const uint8_t *page, uint8_t *out) {
  struct packer *p = memory;
  uint32_t literals = 0;
  p->page = page;
  p->out = out;
  p->bits = p->bit_count = 0;
  p->distance = WORD;
  for (uint32_t i = 0; i < 1 << HASH_BITS; i++) p->newest[i] = NOWHERE;
  for (uint32_t at = 0; at < PAGE;) {
    struct match m = find_match(p, at);
    if (!m.length) {
      remember(p, at++);
      if (at - literals > MAX_LITERALS) return copy_page(page, out);
      continue;
    }
    put_literals(p, literals, at);
    put_match(p, m);
    remember_match(p, at, m.length);
    at += m.length;
    literals = at;
  }
  if (literals < PAGE) put_literals(p, literals, PAGE);
  uint32_t size = (uint32_t)(p->out - out) + (p->bit_count ? 1 : 0);
  return size < PAGE ? size : copy_page(page, out);
}

struct unpacker {
  const uint8_t *in;
  uint64_t bits;
  uint32_t bit_count;
};
static void refill_bits(struct unpacker *u) {
  u->bits |= load64(u->in) << u->bit_count;
  u->in += (WORD_BITS - 1 - u->bit_count) / BYTE_BITS;
  u->bit_count |= WORD_BITS - BYTE_BITS;
}
static uint32_t take_bits(struct unpacker *u, uint32_t count) {
  uint32_t value = (uint32_t)(u->bits & ((1UL << count) - 1));
  u->bits >>= count;
  u->bit_count -= count;
  return value;
}
static uint32_t take_symbol(struct unpacker *u, const uint16_t *codes, uint32_t max_size) {
  uint16_t found = codes[u->bits & ((1U << max_size) - 1)];
  take_bits(u, found & ((1U << SIZE_BITS) - 1));
  return found >> SIZE_BITS;
}
static uint32_t take_rest(struct unpacker *u, uint32_t highest) { return 1U << highest | take_bits(u, highest); }
static uint32_t take_literals(struct unpacker *u, const struct decoder *d, uint8_t *page, uint32_t at) {
  uint32_t symbol = take_symbol(u, d->counts, NUMBER_BITS);
  uint32_t end = at + (symbol ? take_rest(u, symbol - 1) : 0);
  while (at < end) {
    refill_bits(u);
    // Five of them fit.
    for (uint32_t i = 0; i < 5 && at < end; i++) page[at++] = (uint8_t)take_symbol(u, d->literals, LITERAL_BITS);
  }
  return end;
}
static struct match take_match(struct unpacker *u, const struct decoder *d, uint32_t distance) {
  uint32_t length = take_symbol(u, d->lengths, NUMBER_BITS);
  if (length >= SMALL_LENGTHS) length = take_rest(u, length - SMALL_LENGTHS + SMALL_BITS);
  uint32_t symbol = take_symbol(u, d->distances, NUMBER_BITS);
  if (symbol >= FIRST_UNALIGNED) distance = take_rest(u, symbol - FIRST_UNALIGNED);
  else if (symbol) distance = take_rest(u, symbol - 1) * WORD;
  return (struct match){length + MIN_REPEAT, distance};
}
static void copy_match(uint8_t *page, uint32_t at, struct match m) {
  uint32_t end = at + m.length;
  if (m.distance >= WORD) {
    for (; at < end; at += WORD) store64(page + at, load64(page + at - m.distance));
  } else {
    for (; at < end; at++) page[at] = page[at - m.distance];
  }
}
void unpack_page(const uint8_t *in, uint32_t size, uint8_t *page) {
  const struct decoder *d = &decoder;
  struct unpacker u = {in, 0, 0};
  struct match m = {0, WORD};
  if (size == PAGE) {
    memcpy(page, in, PAGE);
    return;
  }
  for (uint32_t at = 0; at < PAGE;) {
    refill_bits(&u);
    at = take_literals(&u, d, page, at);
    if (at == PAGE) return;
    refill_bits(&u);
    m = take_match(&u, d, m.distance);
    copy_match(page, at, m);
    at += m.length;
  }
}
int is_zero_page(const uint8_t *page) {
  for (uint32_t i = 0; i < PAGE; i += 2 * WORD) {
    if (load64(page + i) | load64(page + i + WORD)) return 0;
  }
  return 1;
}
