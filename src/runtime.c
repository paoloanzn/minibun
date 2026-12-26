// Runs inside a patched Bun executable, next to the program. It has no libc and no writable globals: the patcher
// appends it to the executable as one block of code, and all state lives in a block just below it.
//
// While the program works, its heap is left alone. Only code pages that have not been used for a while are given
// back, which is cheap because the kernel keeps them in its file cache.
//
// When the program goes quiet, it is frozen:
//  1. Private pages (JS heap, malloc, data) are compressed into a store in memory, and given back. Their address
//     range is made inaccessible.
//  2. A thread that touches such a page gets SIGSEGV. The handler puts that page back, and the thread goes on.
//  3. The kernel would fail with EFAULT instead of a signal. So every system call is trapped while frozen (Linux
//     "syscall user dispatch"). The handler first puts back what the call will access.
//  4. If the program does more than a little, everything is put back at once, and it runs at full speed again.
//
// Nothing is ever written to disk. If the kernel lacks something this needs, the heap simply stays as it is.

// NOLINTBEGIN(misc-include-cleaner): there are no headers. Everything it asks for is declared here.

typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;
typedef unsigned long u64;

// ---------------------------------------------------------------- settings

enum {
  MAX_THREADS = 256,
  MAX_MAPPINGS = 2048,
  MAX_REGIONS = 8192,
  MAX_CODE = 64,
  MAX_PINS = MAX_THREADS * 6,
  MAX_RETRIES = 16,
  BUSY_SHARE = 20,          // the program works if it uses more than one part in this many of a processor
  CODE_PAGE_NS = 500,       // estimated cost of mapping a page of code again
  FORGET_AFTER_US = 300000, // forget the compressed pages once the program has worked this long after waking up
  READY_POLL_US = 50,       // look this often whether all threads have reacted, when freezing starts
  READY_POLLS = 40,         // and at most this many times
  BATCH_PAGES = 32,         // freeze this many at once. The program may have to wait for one batch.
  SMALL_WINDOW = 128,       // address range to look at once, in pages, where there is something
  CODE_GROWTH_PAGES = 1024, // give code pages back when this many came in, while busy
  CODE_IDLE_PAGES = 64,     // or when idle
  FREEZE_PAGE_NS = 60000,   // estimated cost per page of compressing everything, and putting it back
  WAKE_PAGE_NS = 10000,     // estimated cost per page of putting everything back
  MIN_WAKE_PAGES = 512,
  FAULT_NS = 11000, // of putting back one page on demand
  TRAP_NS = 1300,   // and of trapping a system call
};

/** When to do something about memory. */
#ifndef MINIBUN_EAGER
enum {
  TICK_BUSY_US = 5000,     // how often to look while the program works
  TICK_IDLE_US = 100000,   // and at most how long to wait when it doesn't
  TICK_FROZEN_US = 250000, // and once it is frozen
  QUIET_US = 250000,       // freeze when the program used less than one part in QUIET_SHARE of this time
  QUIET_SHARE = 50,
  CREDIT_SHARE = 20,      // but spend at most one part in this many of the time on saving memory
  MAX_CREDIT_US = 100000, // which can be saved up
  REFREEZE_PAGES = 64,    // evict what has come back when it is more than this
  REFREEZE_US = 400000,   // but not more often than this
};
#else
/** For tests: at every opportunity, whatever it costs. */
enum {
  TICK_BUSY_US = 2000,
  TICK_IDLE_US = 5000,
  TICK_FROZEN_US = 5000,
  QUIET_US = 15000,
  QUIET_SHARE = 2,
  CREDIT_SHARE = 1,
  MAX_CREDIT_US = 100000000,
  REFREEZE_PAGES = 0,
  REFREEZE_US = 5000,
};
#endif

// ---------------------------------------------------------------- the kernel's interface

enum {
  SYS_READ = 0,
  SYS_WRITE = 1,
  SYS_OPEN = 2,
  SYS_CLOSE = 3,
  SYS_STAT = 4,
  SYS_FSTAT = 5,
  SYS_LSTAT = 6,
  SYS_POLL = 7,
  SYS_LSEEK = 8,
  SYS_MMAP = 9,
  SYS_MPROTECT = 10,
  SYS_MUNMAP = 11,
  SYS_RT_SIGACTION = 13,
  SYS_RT_SIGPROCMASK = 14,
  SYS_RT_SIGRETURN = 15,
  SYS_IOCTL = 16,
  SYS_PREAD64 = 17,
  SYS_PWRITE64 = 18,
  SYS_ACCESS = 21,
  SYS_SCHED_YIELD = 24,
  SYS_MADVISE = 28,
  SYS_NANOSLEEP = 35,
  SYS_GETPID = 39,
  SYS_SENDTO = 44,
  SYS_RECVFROM = 45,
  SYS_EXIT = 60,
  SYS_FCNTL = 72,
  SYS_READLINK = 89,
  SYS_GETRUSAGE = 98,
  SYS_RT_SIGSUSPEND = 130,
  SYS_SIGALTSTACK = 131,
  SYS_PRCTL = 157,
  SYS_GETTID = 186,
  SYS_FUTEX = 202,
  SYS_GETDENTS64 = 217,
  SYS_CLOCK_GETTIME = 228,
  SYS_CLOCK_NANOSLEEP = 230,
  SYS_EXIT_GROUP = 231,
  SYS_EPOLL_WAIT = 232,
  SYS_EPOLL_CTL = 233,
  SYS_TGKILL = 234,
  SYS_OPENAT = 257,
  SYS_NEWFSTATAT = 262,
  SYS_READLINKAT = 267,
  SYS_FACCESSAT = 269,
  SYS_EPOLL_PWAIT = 281,
  SYS_TIMERFD_SETTIME = 286,
  SYS_RT_TGSIGQUEUEINFO = 297,
  SYS_USERFAULTFD = 323,
  SYS_STATX = 332,
  SYS_FACCESSAT2 = 439,
  SYS_EPOLL_PWAIT2 = 441,
};
enum { PROT_NONE = 0, PROT_READ = 1, PROT_WRITE = 2, PROT_EXEC = 4 };
enum { MAP_PRIVATE = 2, MAP_ANONYMOUS = 0x20, MAP_NORESERVE = 0x4000, MAP_FIXED_NOREPLACE = 0x100000 };
enum { MADV_DONTNEED = 4, MADV_FREE = 8, MADV_NOHUGEPAGE = 15, MADV_DONTDUMP = 16, MADV_DODUMP = 17 };
enum { O_RDWR = 2, O_DIRECTORY = 0x10000, O_CLOEXEC = 0x80000 };
enum { SIGSEGV = 11, SIGSYS = 31, SIGNAL_COUNT = 64 };
enum { FROM_QUEUE = -1, FROM_DISPATCH = 2 }; // signal_info.code
enum { SA_SIGINFO = 4, SA_RESTORER = 0x4000000, SA_ONSTACK = 0x8000000, SA_RESTART = 0x10000000 };
enum { SELECTOR_ALLOW = 0, SELECTOR_BLOCK = 1 };

struct signal_action {
  void *handler;
  u64 flags;
  void (*restorer)(void);
  u64 mask;
};
struct signal_info {
  int number, error, code, padding;
  union {
    void *address; // SIGSEGV
    struct {       // SIGSYS
      void *call_address;
      int system_call;
    } trap;
    struct { // queued signals
      int pid, uid;
      u64 value;
    } queued;
  };
  u8 rest[128 - 32];
};
struct signal_stack {
  u64 start;
  int flags;
  u64 size;
};
enum { SIGNAL_CONTEXT_OTHER = 15 };
struct signal_context {
  u64 flags;
  void *link;
  struct signal_stack stack;
  u64 r8, r9, r10, r11, r12, r13, r14, r15, rdi, rsi, rbp, rbx, rdx, rax, rcx, rsp, rip;
  u64 other[SIGNAL_CONTEXT_OTHER];
  u64 mask; // blocked signals once the handler returns
};
typedef void signal_handler(int, struct signal_info *, struct signal_context *);
struct program_header {
  u32 type, flags;
  u64 offset, address, physical_address, file_size, memory_size, alignment;
};
struct timespec {
  long seconds, nanoseconds;
};

// NOLINTNEXTLINE(readability-function-size): six arguments and a number is what the kernel takes
static inline long system_call(long number, u64 a, u64 b, u64 c, u64 d, u64 e, u64 f) {
  register u64 r10 __asm__("r10") = d;
  register u64 r8 __asm__("r8") = e;
  register u64 r9 __asm__("r9") = f;
  long result = 0;
  __asm__ volatile("syscall"
                   : "=a"(result)
                   : "a"(number), "D"(a), "S"(b), "d"(c), "r"(r10), "r"(r8), "r"(r9)
                   : "rcx", "r11", "memory");
  return result;
}
#define CALL1(n, a) system_call(n, (u64)(a), 0, 0, 0, 0, 0)
#define CALL2(n, a, b) system_call(n, (u64)(a), (u64)(b), 0, 0, 0, 0)
#define CALL3(n, a, b, c) system_call(n, (u64)(a), (u64)(b), (u64)(c), 0, 0, 0)
#define CALL4(n, a, b, c, d) system_call(n, (u64)(a), (u64)(b), (u64)(c), (u64)(d), 0, 0)
#define CALL5(n, a, b, c, d, e) system_call(n, (u64)(a), (u64)(b), (u64)(c), (u64)(d), (u64)(e), 0)

#define PAGE 4096UL
#define PAGE_DOWN(x) ((u64)(x) & ~(PAGE - 1))
#define PAGE_UP(x) PAGE_DOWN((u64)(x) + PAGE - 1)

/** The compiler may call these. */
void *memcpy(void *to, const void *from, u64 size);
void *memset(void *to, int value, u64 size);
__attribute__((used)) void *memcpy(void *restrict to, const void *restrict from, u64 size) {
  void *result = to;
  __asm__ volatile("rep movsb" : "+D"(to), "+S"(from), "+c"(size) : : "memory");
  return result;
}
__attribute__((used)) void *memset(void *to, int value, u64 size) {
  void *result = to;
  __asm__ volatile("rep stosb" : "+D"(to), "+c"(size) : "a"(value) : "memory");
  return result;
}

// ---------------------------------------------------------------- compressing a page

// Repeats (LZ77) and literals, both in Huffman codes. The codes are fixed, made from many real heap pages, so there
// is no table to store with each page. A page is a series of
//   literal count, literals, match length, match distance
// where numbers are a code for their magnitude, then the bits below the highest one.

enum { SIZE_BITS = 4, BYTE_BITS = 8, WORD_BITS = 64 };
enum { LITERALS = 256, COUNTS = 14, LENGTHS = 25, DISTANCES = 26, LITERAL_BITS = 11, NUMBER_BITS = 9 };
enum { MIN_MATCH = 4, MIN_REPEAT = 2, SMALL_LENGTHS = 16, SMALL_BITS = 4, FIRST_UNALIGNED = 12, WORD = 8 };
enum { HASH_BITS = 12, MAX_CHAIN = 6, NOWHERE = 0xffff };

/** How many bits each symbol takes. */
static const u8 literal_sizes[LITERALS] = {
    4, 6, 6,  7, 6, 7,  7,  7,  7, 7, 8,  8,  8,  8,  8,  8,  6, 8, 8, 8,  7, 8,  8,  8,  7, 8, 8,  8,  8,  8,  8,  8,
    5, 8, 8,  8, 8, 9,  9,  9,  8, 9, 9,  9,  9,  9,  9,  9,  7, 9, 9, 9,  8, 8,  9,  9,  8, 9, 9,  9,  9,  9,  9,  9,
    5, 8, 8,  8, 8, 8,  8,  8,  7, 8, 9,  9,  8,  9,  9,  8,  7, 9, 8, 8,  8, 8,  9,  9,  8, 9, 9,  9,  9,  9,  9,  8,
    6, 7, 9,  8, 8, 7,  9,  9,  8, 7, 9,  9,  8,  8,  8,  8,  7, 9, 7, 8,  7, 8,  9,  9,  8, 9, 9,  9,  9,  9,  8,  8,
    5, 9, 9,  9, 8, 9,  9,  9,  8, 8, 9,  8,  9,  9,  9,  9,  7, 9, 9, 9,  8, 10, 9,  10, 8, 9, 10, 9,  9,  9,  10, 8,
    6, 9, 10, 9, 9, 9,  10, 10, 8, 9, 10, 10, 10, 10, 10, 10, 7, 8, 9, 9,  9, 10, 9,  9,  8, 9, 9,  9,  10, 10, 10, 9,
    6, 9, 9,  9, 9, 10, 9,  9,  8, 9, 10, 10, 9,  10, 9,  10, 7, 9, 9, 10, 9, 10, 10, 10, 8, 9, 10, 10, 10, 9,  10, 10,
    6, 9, 10, 9, 9, 9,  10, 9,  8, 9, 9,  9,  9,  9,  9,  9,  7, 8, 9, 9,  8, 9,  8,  9,  8, 8, 9,  8,  9,  10, 8,  7,
};
static const u8 count_sizes[COUNTS] = {
    3, 1, 2, 4, 5, 6, 9, 9, 9, 9, 9, 9, 9, 9,
};
static const u8 length_sizes[LENGTHS] = {
    5, 5, 4, 4, 3, 2, 4, 5, 7, 6, 6, 7, 6, 5, 5, 8, 3, 4, 6, 9, 9, 9, 9, 9, 9,
};
static const u8 distance_sizes[DISTANCES] = {
    1, 5, 5, 4, 4, 4, 5, 5, 6, 7, 9, 9, 4, 9, 7, 6, 6, 7, 6, 7, 7, 7, 8, 9, 9, 9,
};
struct codes {
  u16 literals[LITERALS], counts[COUNTS], lengths[LENGTHS], distances[DISTANCES];
};
/** For any next bits, the symbol they start with, and its size in the lowest SIZE_BITS bits. */
struct decoder {
  u16 literals[1 << LITERAL_BITS], counts[1 << NUMBER_BITS], lengths[1 << NUMBER_BITS], distances[1 << NUMBER_BITS];
};

static u32 reverse_bits(u32 code, u32 size) {
  u32 reversed = 0;
  for (u32 bit = 0; bit < size; bit++) reversed |= (code >> bit & 1) << (size - 1 - bit);
  return reversed;
}
/** Codes are given out in order of size, then symbol. They are stored with the first bit lowest. */
struct code_maker {
  const u8 *sizes; // one per symbol
  u32 count, max_size;
  u16 *codes, *decoder; // what to fill. One of them can be 0.
};
static void add_code(const struct code_maker *m, u32 symbol, u32 code) {
  u32 size = m->sizes[symbol];
  if (m->codes) m->codes[symbol] = (u16)code;
  for (u32 i = code; m->decoder && i < 1U << m->max_size; i += 1U << size) {
    m->decoder[i] = (u16)(symbol << SIZE_BITS | size);
  }
}
static void make_codes(struct code_maker m) {
  u32 code = 0;
  for (u32 size = 1; size <= m.max_size; size++, code <<= 1) {
    for (u32 symbol = 0; symbol < m.count; symbol++) {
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
static void make_decoder(struct decoder *d) {
  make_codes((struct code_maker){literal_sizes, LITERALS, LITERAL_BITS, 0, d->literals});
  make_codes((struct code_maker){count_sizes, COUNTS, NUMBER_BITS, 0, d->counts});
  make_codes((struct code_maker){length_sizes, LENGTHS, NUMBER_BITS, 0, d->lengths});
  make_codes((struct code_maker){distance_sizes, DISTANCES, NUMBER_BITS, 0, d->distances});
}

/** Position of the highest bit set. */
static u32 highest_bit(u32 value) { return (u32)__builtin_clz(1) - (u32)__builtin_clz(value); }
static u32 load32(const u8 *p) {
  u32 value = 0;
  __builtin_memcpy(&value, p, sizeof value);
  return value;
}
static u64 load64(const u8 *p) {
  u64 value = 0;
  __builtin_memcpy(&value, p, sizeof value);
  return value;
}

static void store64(u8 *p, u64 value) { __builtin_memcpy(p, &value, sizeof value); }

struct packer {
  const u8 *page;
  u8 *out;
  u64 bits;
  u32 bit_count;
  u32 distance; // the last one
  struct codes codes;
  u16 newest[1 << HASH_BITS]; // position with this hash
  u16 older[PAGE];            // the one before each position with the same hash
};
struct match {
  u32 length, distance;
};

static void put_bits(struct packer *p, u32 value, u32 count) {
  p->bits |= (u64)value << p->bit_count;
  p->bit_count += count;
  __builtin_memcpy(p->out, &p->bits, sizeof p->bits);
  p->out += p->bit_count / 8;
  p->bits >>= p->bit_count & ~7U;
  p->bit_count &= 7;
}
/** The bits below the highest one. */
static void put_rest(struct packer *p, u32 value) {
  u32 count = highest_bit(value);
  put_bits(p, value & ((1U << count) - 1), count);
}
static void put_literals(struct packer *p, u32 start, u32 end) {
  u32 count = end - start;
  u32 symbol = count ? highest_bit(count) + 1 : 0;
  put_bits(p, p->codes.counts[symbol], count_sizes[symbol]);
  if (count) put_rest(p, count);
  for (u32 i = start; i < end; i++) put_bits(p, p->codes.literals[p->page[i]], literal_sizes[p->page[i]]);
}
/** Distances are often multiples of 8, or the same as before. */
static u32 distance_symbol(const struct packer *p, u32 distance) {
  if (distance == p->distance) return 0;
  return distance % WORD ? FIRST_UNALIGNED + highest_bit(distance) : 1 + highest_bit(distance / WORD);
}
static void put_match(struct packer *p, struct match m) {
  u32 length = m.length - MIN_REPEAT;
  u32 symbol = length < SMALL_LENGTHS ? length : SMALL_LENGTHS + highest_bit(length) - SMALL_BITS;
  put_bits(p, p->codes.lengths[symbol], length_sizes[symbol]);
  if (length >= SMALL_LENGTHS) put_rest(p, length);
  symbol = distance_symbol(p, m.distance);
  put_bits(p, p->codes.distances[symbol], distance_sizes[symbol]);
  if (symbol) put_rest(p, symbol < FIRST_UNALIGNED ? m.distance / WORD : m.distance);
  p->distance = m.distance;
}

static u32 match_length(const u8 *page, u32 a, u32 b) {
  u32 start = b;
  while (b + WORD <= PAGE) {
    u64 difference = load64(page + a) ^ load64(page + b);
    if (difference) return b - start + (u32)__builtin_ctzl(difference) / 8;
    a += WORD;
    b += WORD;
  }
  while (b < PAGE && page[a] == page[b]) a++, b++;
  return b - start;
}
static u16 *hash_slot(struct packer *p, u32 at) {
  const u32 multiplier = 2654435761U; // 2^32 divided by the golden ratio
  return &p->newest[load32(p->page + at) * multiplier >> (32 - HASH_BITS)];
}
static void remember(struct packer *p, u32 at) {
  if (at + MIN_MATCH > PAGE) return;
  u16 *slot = hash_slot(p, at);
  p->older[at] = *slot;
  *slot = (u16)at;
}
/** Roughly how many bits a match saves. */
static long gain(const struct packer *p, struct match m) {
  const long literal_cost = 4;
  const long match_cost = 8;
  return (long)m.length * literal_cost -
         (m.distance == p->distance ? match_cost / 2 : match_cost + (long)highest_bit(m.distance));
}
static struct match find_match(struct packer *p, u32 at) {
  struct match best = {0, 1};
  long best_gain = 0;
  if (at >= p->distance) {
    struct match m = {match_length(p->page, at - p->distance, at), p->distance};
    if (m.length >= MIN_REPEAT && gain(p, m) > 0) best = m, best_gain = gain(p, m);
  }
  if (at + MIN_MATCH > PAGE) return best;
  u32 candidate = *hash_slot(p, at);
  for (u32 i = 0; i < MAX_CHAIN && candidate != NOWHERE; i++, candidate = p->older[candidate]) {
    struct match m = {match_length(p->page, candidate, at), at - candidate};
    if (m.length >= MIN_MATCH && gain(p, m) > best_gain) best = m, best_gain = gain(p, m);
  }
  return best;
}
/** Makes what is in a match available to later ones. */
static void remember_match(struct packer *p, u32 at, u32 length) {
  // Most of what is worth finding again starts at a multiple of 8.
  u32 step = length < SMALL_LENGTHS ? 1 : WORD;
  for (u32 i = step == 1 ? at : (at + WORD - 1) / WORD * WORD; i < at + length; i += step) remember(p, i);
}
static u32 finish_packing(struct packer *p, const u8 *page, u8 *out) {
  u32 size = (u32)(p->out - out) + (p->bit_count ? 1 : 0);
  if (size < PAGE) return size;
  memcpy(out, page, PAGE);
  return PAGE;
}
/** Returns the compressed size: PAGE if it wasn't worth it. *out needs room for MAX_PACKED bytes. */
enum { MAX_PACKED = PAGE * 2 };
static u32 pack_page(struct packer *p, const u8 *page, u8 *out) {
  u32 literals = 0;
  p->page = page;
  p->out = out;
  p->bits = p->bit_count = 0;
  p->distance = WORD;
  for (u32 i = 0; i < 1 << HASH_BITS; i++) p->newest[i] = NOWHERE;
  for (u32 at = 0; at < PAGE;) {
    struct match m = find_match(p, at);
    if (!m.length) {
      remember(p, at++);
      continue;
    }
    put_literals(p, literals, at);
    put_match(p, m);
    remember_match(p, at, m.length);
    at += m.length;
    literals = at;
  }
  if (literals < PAGE) put_literals(p, literals, PAGE);
  return finish_packing(p, page, out);
}

struct unpacker {
  const u8 *in;
  u64 bits;
  u32 bit_count;
};
static void refill_bits(struct unpacker *u) {
  u->bits |= load64(u->in) << u->bit_count;
  u->in += (WORD_BITS - 1 - u->bit_count) / BYTE_BITS;
  u->bit_count |= WORD_BITS - BYTE_BITS;
}
static u32 take_bits(struct unpacker *u, u32 count) {
  u32 value = (u32)(u->bits & ((1UL << count) - 1));
  u->bits >>= count;
  u->bit_count -= count;
  return value;
}
static u32 take_symbol(struct unpacker *u, const u16 *decoder, u32 max_size) {
  u16 found = decoder[u->bits & ((1U << max_size) - 1)];
  take_bits(u, found & ((1U << SIZE_BITS) - 1));
  return found >> SIZE_BITS;
}
static u32 take_rest(struct unpacker *u, u32 highest) { return 1U << highest | take_bits(u, highest); }
static u32 take_literals(struct unpacker *u, const struct decoder *d, u8 *page, u32 at) {
  u32 symbol = take_symbol(u, d->counts, NUMBER_BITS);
  u32 end = at + (symbol ? take_rest(u, symbol - 1) : 0);
  while (at < end) {
    refill_bits(u);
    // Five of them fit.
    for (u32 i = 0; i < 5 && at < end; i++) page[at++] = (u8)take_symbol(u, d->literals, LITERAL_BITS);
  }
  return end;
}
static struct match take_match(struct unpacker *u, const struct decoder *d, u32 distance) {
  u32 length = take_symbol(u, d->lengths, NUMBER_BITS);
  if (length >= SMALL_LENGTHS) length = take_rest(u, length - SMALL_LENGTHS + SMALL_BITS);
  u32 symbol = take_symbol(u, d->distances, NUMBER_BITS);
  if (symbol >= FIRST_UNALIGNED) distance = take_rest(u, symbol - FIRST_UNALIGNED);
  else if (symbol) distance = take_rest(u, symbol - 1) * WORD;
  return (struct match){length + MIN_REPEAT, distance};
}
static void copy_match(u8 *page, u32 at, struct match m) {
  u32 end = at + m.length;
  if (m.distance >= WORD) {
    for (; at < end; at += WORD) store64(page + at, load64(page + at - m.distance));
  } else {
    for (; at < end; at++) page[at] = page[at - m.distance];
  }
}
/** Reads up to 8 bytes past the end of *in, and writes as many past the end of *page. */
static void unpack_page(const struct decoder *d, const u8 *in, u32 size, u8 *page) {
  struct unpacker u = {in, 0, 0};
  struct match m = {0, WORD};
  if (size == PAGE) {
    memcpy(page, in, PAGE);
    return;
  }
  for (u32 at = 0; at < PAGE;) {
    refill_bits(&u);
    at = take_literals(&u, d, page, at);
    if (at == PAGE) return;
    refill_bits(&u);
    m = take_match(&u, d, m.distance);
    copy_match(page, at, m);
    at += m.length;
  }
}
static int is_zero_page(const u8 *page) {
  for (u32 i = 0; i < PAGE; i += 2 * WORD) {
    if (load64(page + i) | load64(page + i + WORD)) return 0;
  }
  return 1;
}

// ---------------------------------------------------------------- state

struct range {
  u64 start, end;
};
/** A mapping, or the part of one that is evicted. */
struct mapping {
  u64 start, end;
  u32 protection;
  u16 anonymous; // pages read as zero once given back
  u16 guarded;   // nothing can grow or merge into it from below
};
struct thread {
  u32 id;
  u8 selector;    // SELECTOR_BLOCK: the kernel traps its system calls. It reads this itself.
  u8 armed;       // the kernel does so
  u32 asked;      // the last freeze this thread was asked to take part in
  u32 ready;      // the last one it did. Then selector is set, and our signals aren't blocked until it wakes up.
  u64 start_time; // with the id, unique
  struct range stack;
  u64 stack_pointer,
      pointer; // the latter is the address of its control block, which follows its thread-local variables
  struct range signal_stack;
};
enum { PAGE_BITS = 36, OFFSET_BITS = 27, MAX_ARCHIVE = 1 << OFFSET_BITS };
/** One compressed page. */
struct entry {
  u64 page : PAGE_BITS;
  u64 restored : 1;
  u64 offset : OFFSET_BITS;
};
/** The compressed pages. Kept for a while after waking up, because most pages will be the same next time. */
struct archive {
  struct entry *entries; // sorted
  u64 *hashes;           // of the contents, one per entry
  u16 *sizes;            // of the compressed data, one per entry. 0 for a page of zeros.
  u8 *data;
  u64 count, max_count, size, capacity;
  u64 area_size; // of all of the above, starting at `entries`. 0 if there is none.
};

/** Only needed while freezing, then given back. */
enum { PAGEMAP_WINDOW = 4096 };
struct workspace {
  struct mapping mappings[MAX_MAPPINGS];
  struct range pins[MAX_PINS];
  u64 pagemap[PAGEMAP_WINDOW];
  u32 mapping_count, pin_count;
  u32 asked; // threads, in the current round
  long pagemap_file;
  int again;  // everything is evicted already, but some pages have come back
  u64 window; // how much of the address space to look at next, in pages
  struct packer packer;
};

struct state {
  int lock;
  int woken_by; // system call, for debugging
  u32 waiting;  // a program thread wants the lock
  u8 frozen;
  u8 hopeless; // the kernel lacks something
  u32 generation;
  int memory_file, tracker;
  u64 thread_locals; // size of the program's own thread-local variables

  struct workspace *workspace; // while freezing is in progress
  struct archive archive, previous;
  struct mapping *regions; // evicted address ranges, sorted
  u64 region_count, hash_seed;
  u64 restored_pages; // one by one, since the last pass
  u32 freeze_number;
  u64 spent_ns; // on demand paging since the last tick

  u32 code_count, thread_count;
  struct range code[MAX_CODE];
  struct thread threads[MAX_THREADS];
  struct signal_action next_segv, next_sys; // the program's own handlers
  struct {
    u64 address, instruction;
    u32 thread, generation;
  } retries[MAX_RETRIES];
  struct decoder decoder;
  u8 page[PAGE];
  u8 unused[PAGE * 2]; // to try things on at startup
};

#define STATE_SIZE 0x20000UL // the trimming thread's stack is at the end of it
_Static_assert(sizeof(struct state) < STATE_SIZE - 0x8000, "no room for the stack");

/** Filled in by the patcher. */
struct image_header {
  u64 magic, image_address, original_entry;
};
__asm__(".pushsection .head,\"ax\"\n"
        ".globl slim_image\n"
        "slim_image:\n"
        "  jmp slim_entry\n"
        "  .org slim_image + 16\n"
        "slim_header:\n"
        "  .ascii \"minibun1\"\n  .quad 0, 0\n"
        "slim_entry:\n"
        "  push %rdx\n" // the dynamic linker's exit hook
        "  lea 8(%rsp), %rdi\n  mov %rsp, %rbx\n  and $-16, %rsp\n"
        "  call slim_start\n"
        "  mov %rbx, %rsp\n  pop %rdx\n  xor %ebx, %ebx\n  jmp *%rax\n"
        // Runs a trapped system call. The handler left the return address below the red zone.
        "slim_resume:\n  syscall\n  ret $128\n"
        "slim_signal_return:\n  mov $15, %eax\n  syscall\n"
        // (stack): starts the trimming thread on it. Flags: CLONE_VM|FS|FILES|SIGHAND|THREAD|SYSVSEM
        "slim_start_thread:\n  mov %rdi, %rsi\n  mov $0x50f00, %edi\n"
        "  xor %edx, %edx\n  xor %r10d, %r10d\n  xor %r8d, %r8d\n  mov $56, %eax\n  syscall\n"
        "  test %eax, %eax\n  jnz 1f\n  xor %ebp, %ebp\n  call slim_trimmer\n1: ret\n"
        ".popsection\n");
#define HIDDEN __attribute__((visibility("hidden")))
extern HIDDEN const u8 slim_image[], slim_image_end[];
extern HIDDEN const struct image_header slim_header;
extern HIDDEN void slim_resume(void), slim_signal_return(void), slim_start_thread(u64 stack);

static inline struct state *get_state(void) {
  u64 image = (u64)slim_image;
  __asm__("" : "+r"(image)); // or the compiler thinks this is an access out of bounds
  return (struct state *)(image - STATE_SIZE);
}

// ---------------------------------------------------------------- helpers

enum { FUTEX_WAIT_PRIVATE = 128, FUTEX_WAKE_PRIVATE = 129 };
static u64 min(u64 a, u64 b) { return a < b ? a : b; }
static u64 max(u64 a, u64 b) { return a > b ? a : b; }
static long min_signed(long a, long b) { return a < b ? a : b; }
static int is_error(long result) { return (u64)result > -PAGE; }

static void take_lock(struct state *s) {
  int expected = 0;
  if (__atomic_compare_exchange_n(&s->lock, &expected, 1, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return;
  while (__atomic_exchange_n(&s->lock, 2, __ATOMIC_ACQUIRE)) CALL4(SYS_FUTEX, &s->lock, FUTEX_WAIT_PRIVATE, 2, 0);
}
static void release_lock(struct state *s) {
  if (__atomic_exchange_n(&s->lock, 0, __ATOMIC_RELEASE) == 2) CALL3(SYS_FUTEX, &s->lock, FUTEX_WAKE_PRIVATE, 1);
}
/** For program threads: tells a freeze in progress that someone is waiting. */
static void take_lock_urgently(struct state *s) {
  __atomic_fetch_add(&s->waiting, 1, __ATOMIC_SEQ_CST);
  take_lock(s);
  __atomic_fetch_sub(&s->waiting, 1, __ATOMIC_SEQ_CST);
}

#define US 1000UL // nanoseconds
static u64 clock_ns(int clock) {
  struct timespec t = {0, 0};
  CALL2(SYS_CLOCK_GETTIME, clock, &t);
  return (u64)t.seconds * 1000000000UL + (u64)t.nanoseconds;
}
static u64 now_ns(void) { return clock_ns(1); }
static u64 cpu_ns(void) { return clock_ns(2); }

// ---------------------------------------------------------------- reading /proc

struct reader {
  long file;
  u32 size, at;
  u8 buffer[1024];
};
static void open_reader(struct reader *r, const char *path) {
  r->file = CALL2(SYS_OPEN, path, O_CLOEXEC);
  r->size = r->at = 0;
}
static void close_reader(struct reader *r) {
  if (r->file >= 0) CALL1(SYS_CLOSE, r->file);
}
/** The next character without going past it, or -1. */
static int peek(struct reader *r) {
  if (r->at == r->size) {
    long size = r->file < 0 ? 0 : CALL3(SYS_READ, r->file, r->buffer, sizeof r->buffer);
    if (size <= 0) return -1;
    r->size = (u32)size;
    r->at = 0;
  }
  return r->buffer[r->at];
}
/** The next character, or -1. */
static int next(struct reader *r) {
  int c = peek(r);
  if (c >= 0) r->at++;
  return c;
}
static int digit(int c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  return -1;
}
/** Reads a number, and the character after it into *end. Accepts 0x. */
static u64 next_number(struct reader *r, u32 base, int *end) {
  u64 value = 0;
  for (;;) {
    int c = next(r);
    int d = digit(c);
    if (d >= 0) value = value * base + (u64)d;
    else if (c != 'x') {
      *end = c;
      return value;
    }
  }
}
static int skip_to(struct reader *r, int wanted) {
  int c = next(r);
  while (c >= 0 && c != wanted) c = next(r);
  return c;
}

/** "/proc/self/task/<id>/<file>" */
static void open_thread_file(struct reader *r, u32 id, const char *file) {
  enum { MAX_DIGITS = 10 };
  char path[64] = "/proc/self/task/";
  char digits[MAX_DIGITS];
  u32 length = 0;
  u32 count = 0;
  for (; id; id /= 10) digits[count++] = (char)('0' + id % 10);
  while (path[length]) length++;
  while (count) path[length++] = digits[--count];
  while (*file) path[length++] = *file++;
  path[length] = 0;
  open_reader(r, path);
}

/** Resident pages: all, and those from files. */
static void resident_pages(u64 *all, u64 *file) {
  struct reader r;
  int c = 0;
  open_reader(&r, "/proc/self/statm");
  next_number(&r, 10, &c);
  *all = next_number(&r, 10, &c);
  *file = next_number(&r, 10, &c);
  close_reader(&r);
}

/** What else a line of /proc/self/maps says: whether it is shared, how the name starts, and how the part of it in
 *  brackets starts, if there is one. */
struct line {
  int shared, name, kind;
};
static int next_mapping(struct reader *r, struct mapping *m, struct line *line) {
  int c = 0;
  m->start = next_number(r, 16, &c);
  if (c != '-') return 0;
  m->end = next_number(r, 16, &c);
  m->protection = next(r) == 'r' ? PROT_READ : 0;
  m->protection |= next(r) == 'w' ? PROT_WRITE : 0;
  m->protection |= next(r) == 'x' ? PROT_EXEC : 0;
  line->shared = next(r) != 'p';
  next(r);
  next_number(r, 16, &c); // offset
  skip_to(r, ' ');        // device
  m->anonymous = next_number(r, 10, &c) == 0;
  while (c == ' ') c = next(r);
  line->name = c;
  line->kind = 0;
  for (; c >= 0 && c != '\n'; c = next(r)) {
    if (c == '[' && !line->kind) line->kind = c = next(r);
  }
  return 1;
}

// ---------------------------------------------------------------- putting pages back (caller holds the lock)

static struct mapping *find_region(struct state *s, u64 address) {
  u64 low = 0;
  u64 high = s->region_count;
  while (low < high) {
    u64 middle = (low + high) / 2;
    if (address >= s->regions[middle].end) low = middle + 1;
    else high = middle;
  }
  return low < s->region_count && s->regions[low].start <= address ? &s->regions[low] : 0;
}
/** The first one that isn't below `page`. */
static struct entry *first_entry(const struct archive *a, u64 page) {
  u64 low = 0;
  u64 high = a->count;
  while (low < high) {
    u64 middle = (low + high) / 2;
    if (a->entries[middle].page < page) low = middle + 1;
    else high = middle;
  }
  return &a->entries[low];
}

__attribute__((noreturn)) static void die(void) {
  static const char message[] = "minibun: can't restore a memory page\n";
  CALL3(SYS_WRITE, 2, message, sizeof message - 1);
  for (;;) CALL1(SYS_EXIT_GROUP, 134);
}

/** Fills a page that is still inaccessible to everyone else, so nobody can see it half done. */
static void refill(struct state *s, struct entry *e) {
  if (e->restored) return;
  unpack_page(&s->decoder, s->archive.data + e->offset, s->archive.sizes[e - s->archive.entries], s->page);
  if (CALL4(SYS_PWRITE64, s->memory_file, s->page, PAGE, (u64)e->page * PAGE) != PAGE) die();
  e->restored = 1;
}
static void restore_page(struct state *s, const struct mapping *region, u64 address) {
  struct entry *e = first_entry(&s->archive, address / PAGE);
  if (e->page == address / PAGE) refill(s, e); // there is always one more entry than counted
  if (CALL3(SYS_MPROTECT, PAGE_DOWN(address), PAGE, region->protection)) die();
  s->spent_ns += FAULT_NS;
  s->restored_pages++;
}
static void restore_range(struct state *s, u64 start, u64 size);
/** Copies memory that the program gave us the address of. That may be wrong, so don't access it directly. */
static int copy_in(struct state *s, void *to, u64 from, u64 size) {
  return CALL4(SYS_PREAD64, s->memory_file, to, size, from) == (long)size;
}
static int copy_out(struct state *s, u64 to, const void *from, u64 size) {
  return CALL4(SYS_PWRITE64, s->memory_file, from, size, to) == (long)size;
}
/** The size of a string, which may be evicted itself. */
static u64 text_size(struct state *s, u64 start) {
  u64 at = start;
  while (at < start + PAGE) {
    u64 length = PAGE - at % PAGE;
    restore_range(s, at, length);
    if (!copy_in(s, s->page, at, length)) break;
    for (u64 i = 0; i < length; i++, at++) {
      if (!s->page[i]) return at - start + 1;
    }
  }
  return at - start;
}
static void restore_range(struct state *s, u64 start, u64 size) {
  if (!size || start + size < start) return;
  for (u64 page = PAGE_DOWN(start); page < start + size; page += PAGE) {
    const struct mapping *region = find_region(s, page);
    if (region) restore_page(s, region, page);
  }
}

/** The program is about to discard this range, so it must read as zero from now on. */
static void forget_range(struct state *s, u64 start, u64 size) {
  for (struct entry *e = first_entry(&s->archive, start / PAGE); e->page < PAGE_UP(start + size) / PAGE; e++)
    e->restored = 1;
}

static void thaw(struct state *s);
static void wake(struct state *s) {
  if (!s->frozen) return;
  for (u64 i = 0; i < s->archive.count; i++) refill(s, &s->archive.entries[i]);
  thaw(s);
}
/** Makes everything accessible, and leaves the frozen state. */
static void thaw(struct state *s) {
  for (u64 i = 0; i < s->region_count; i++) {
    const struct mapping *m = &s->regions[i];
    if (CALL3(SYS_MPROTECT, m->start, m->end - m->start, m->protection)) die();
  }
  s->region_count = 0;
  s->frozen = 0;
  s->generation++;
  for (u32 i = 0; i < s->thread_count; i++) __atomic_store_n(&s->threads[i].selector, SELECTOR_ALLOW, __ATOMIC_SEQ_CST);
}
/** Putting back page by page is only worth it for a few of them. */
static void wake_if_expensive(struct state *s) {
  if (s->spent_ns > max(s->archive.count, MIN_WAKE_PAGES) * WAKE_PAGE_NS) wake(s);
}

// ---------------------------------------------------------------- which memory system calls access

/** Argument number `argument` points to `size` bytes, times argument number `count` if that isn't NONE. TEXT is a
 *  size too: that of a string, which is at most that long. */
struct access {
  u16 call;
  u8 argument, count;
  u16 size;
};
enum { NONE = 255, TIME = 16, ADDRESS = 128, STATUS = 144, TEXT = 0xffff };
static const struct access accesses[] = {
    {SYS_FUTEX, 0, NONE, 4},
    {SYS_FUTEX, 3, NONE, TIME},
    {SYS_FUTEX, 4, NONE, 4},
    {SYS_EPOLL_WAIT, 1, 2, 12},
    {SYS_EPOLL_PWAIT, 1, 2, 12},
    {SYS_EPOLL_PWAIT, 4, NONE, 8},
    {SYS_EPOLL_PWAIT2, 1, 2, 12},
    {SYS_EPOLL_PWAIT2, 3, NONE, TIME},
    {SYS_EPOLL_PWAIT2, 4, NONE, 8},
    {SYS_EPOLL_CTL, 3, NONE, 12},
    {SYS_POLL, 0, 1, 8},
    {SYS_READ, 1, 2, 1},
    {SYS_WRITE, 1, 2, 1},
    {SYS_SENDTO, 1, 2, 1},
    {SYS_SENDTO, 4, NONE, ADDRESS},
    {SYS_RECVFROM, 1, 2, 1},
    {SYS_RECVFROM, 4, NONE, ADDRESS},
    {SYS_RECVFROM, 5, NONE, 4},
    {SYS_NANOSLEEP, 0, NONE, TIME},
    {SYS_NANOSLEEP, 1, NONE, TIME},
    {SYS_CLOCK_NANOSLEEP, 2, NONE, TIME},
    {SYS_CLOCK_NANOSLEEP, 3, NONE, TIME},
    {SYS_CLOCK_GETTIME, 1, NONE, TIME},
    {SYS_TIMERFD_SETTIME, 2, NONE, 32},
    {SYS_TIMERFD_SETTIME, 3, NONE, 32},
    {SYS_FCNTL, 2, NONE, 32},
    {SYS_CLOSE, 0, NONE, 0},
    {SYS_GETPID, 0, NONE, 0},
    {SYS_GETTID, 0, NONE, 0},
    {SYS_SCHED_YIELD, 0, NONE, 0},
    {SYS_EXIT_GROUP, 0, NONE, 0},
    {SYS_EXIT, 0, NONE, 0}, // the kernel also clears the thread's id, which is in its control block
    {SYS_OPENAT, 1, NONE, TEXT},
    {SYS_FSTAT, 1, NONE, STATUS},
    {SYS_STAT, 0, NONE, TEXT},
    {SYS_STAT, 1, NONE, STATUS},
    {SYS_LSTAT, 0, NONE, TEXT},
    {SYS_LSTAT, 1, NONE, STATUS},
    {SYS_NEWFSTATAT, 1, NONE, TEXT},
    {SYS_NEWFSTATAT, 2, NONE, STATUS},
    {SYS_STATX, 1, NONE, TEXT},
    {SYS_STATX, 4, NONE, 256},
    {SYS_ACCESS, 0, NONE, TEXT},
    {SYS_FACCESSAT, 1, NONE, TEXT},
    {SYS_FACCESSAT2, 1, NONE, TEXT},
    {SYS_READLINK, 0, NONE, TEXT},
    {SYS_READLINK, 1, 2, 1},
    {SYS_READLINKAT, 1, NONE, TEXT},
    {SYS_READLINKAT, 2, 3, 1},
    {SYS_GETDENTS64, 1, 2, 1},
    {SYS_GETRUSAGE, 1, NONE, STATUS},
    {SYS_PREAD64, 1, 2, 1},
    {SYS_LSEEK, 0, NONE, 0},
    {SYS_TGKILL, 0, NONE, 0},
    {SYS_RT_SIGPROCMASK, 1, NONE, 8},
    {SYS_RT_SIGPROCMASK, 2, NONE, 8},
    {SYS_RT_SIGSUSPEND, 0, NONE, 8},
    {SYS_RT_SIGRETURN, 0, NONE, 0},
};
static const u64 address_end = 1UL << 47;
enum { ACCESS_COUNT = sizeof accesses / sizeof *accesses, MAX_POINTERS = 3 };

/** Finds what a system call accesses. Returns 0 if that isn't known. */
static int find_accesses(long call, const u64 *arguments, struct range *found) {
  int count = 0;
  int known = 0;
  for (u32 i = 0; i < ACCESS_COUNT; i++) {
    const struct access *a = &accesses[i];
    if (a->call != call) continue;
    known = 1;
    u64 start = arguments[a->argument];
    u64 size = a->count == NONE ? a->size : (u64)a->size * (u32)arguments[a->count];
    // Unused arguments can be anything. The kernel refuses addresses that programs can't have.
    if (start && size && start < address_end - size) found[count++] = (struct range){start, start + size};
  }
  while (count < MAX_POINTERS) found[count++] = (struct range){0, 0};
  return known;
}

/** Signals that must never be blocked while frozen. */
static const u64 our_signals = 1UL << (SIGSEGV - 1) | 1UL << (SIGSYS - 1);

static void pin(struct workspace *w, u64 start, u64 end) {
  if (start >= end || w->pin_count == MAX_PINS) return;
  w->pins[w->pin_count++] = (struct range){PAGE_DOWN(start), PAGE_UP(end)};
}
// ---------------------------------------------------------------- signal handlers, on the program's threads

enum { SYSCALL_SIZE = 2 /* of the instruction */, RED_ZONE = 128 /* what a function may use below its stack */ };

/** Gives back what earlier, deeper calls left on this thread's stack. Only the thread itself can do that safely. */
static void discard_dead_stack(const struct range *stack, u64 stack_pointer) {
  u64 here = (u64)__builtin_frame_address(0);
  // Signal handlers may run on a stack of their own.
  if (here < stack->start || here >= stack->end) here = stack_pointer;
  u64 end = PAGE_DOWN(here - 1024);
  if (here < stack->start || here >= stack->end || end <= stack->start) return;
  CALL3(SYS_MADVISE, stack->start, end - stack->start, MADV_DONTNEED);
}
/** A system call that slim_resume was about to run, or that the kernel starts again there after a signal, isn't
 * trapped. That is only right in the freeze it was prepared for. So this goes back to where the program made the call.
 */
static void undo_resume(struct signal_context *context) {
  if (context->rip != (u64)slim_resume) return;
  context->rip = *(const u64 *)context->rsp - SYSCALL_SIZE;
  context->rsp += RED_ZONE + sizeof(u64);
}
/** Tells the kernel to trap this thread's system calls whenever its selector says so. */
static int arm_this_thread(struct state *s, struct thread *t) {
  const long set_dispatch = 59; // PR_SET_SYSCALL_USER_DISPATCH
  if (CALL5(SYS_PRCTL, set_dispatch, 1, slim_image, slim_image_end - slim_image, &t->selector)) s->hopeless = 1;
  return !s->hopeless;
}
/** Runs on each thread at the start of a freeze. From here on, its system calls are trapped.
 *  Only the thread can do that safely: the kernel kills a program if it traps a call while SIGSYS is blocked. But then
 *  this would not have been called, and to block it from now on takes a system call. */
static void take_part(struct state *s, struct thread *t, struct signal_context *context) {
  struct signal_stack alternate = {0, 0, 0};
  CALL2(SYS_SIGALTSTACK, 0, &alternate);
  int on_signal_stack = context->rsp >= alternate.start && context->rsp < alternate.start + alternate.size;
  take_lock_urgently(s);
  if (s->frozen && t->asked == s->freeze_number && !on_signal_stack && (t->armed || arm_this_thread(s, t))) {
    discard_dead_stack(&t->stack, context->rsp);
    __asm__("mov %%fs:0, %0" : "=r"(t->pointer));
    t->armed = 1;
    t->stack_pointer = context->rsp;
    t->signal_stack = (struct range){alternate.start, alternate.start + alternate.size};
    context->mask &= ~our_signals;
    undo_resume(context);
    __atomic_store_n(&t->selector, SELECTOR_BLOCK, __ATOMIC_SEQ_CST);
    __atomic_store_n(&t->ready, s->freeze_number, __ATOMIC_RELEASE);
  }
  release_lock(s);
}

/** Passes a signal that isn't ours on to the program. */
static void pass_on(struct signal_action action, int number, struct signal_info *info, struct signal_context *context) {
  if ((u64)action.handler > 1) {
    ((signal_handler *)action.handler)(number, info, context);
    return;
  }
  action.handler = 0;
  CALL4(SYS_RT_SIGACTION, number, &action, 0, sizeof action.mask); // so that it happens again, for good
}

/** Makes a range accessible until the program wakes up. */
static void keep_range(struct state *s, struct range range) {
  if (range.end - range.start == TEXT) range.end = range.start + text_size(s, range.start);
  restore_range(s, range.start, range.end - range.start);
  if (!s->workspace || range.start == range.end) return;
  pin(s->workspace, range.start, range.end);
  if (s->workspace->pin_count == MAX_PINS) wake(s);
}
/** What programs tell the kernel about their memory while idle: that it may go, or that it needn't be in core dumps. */
static int is_known_advice(long call, const u64 *arguments) {
  u64 advice = arguments[2];
  if (call != SYS_MADVISE) return 0;
  return advice == MADV_DONTNEED || advice == MADV_FREE || advice == MADV_DONTDUMP || advice == MADV_DODUMP;
}
static void advise(struct state *s, const u64 *arguments, struct signal_context *context) {
  if (arguments[2] == MADV_DONTNEED || arguments[2] == MADV_FREE) forget_range(s, arguments[0], arguments[1]);
  context->rax = (u64)CALL3(SYS_MADVISE, arguments[0], arguments[1], arguments[2]);
}
/** What sigprocmask() would change the mask to. */
static u64 changed_mask(u64 mask, u64 how, u64 change) {
  enum { BLOCK, UNBLOCK };
  if (how == BLOCK) return mask | change;
  return how == UNBLOCK ? mask & ~change : change;
}
/** Does what sigprocmask() does, but never blocks our signals. Returns 0 or an error, like the kernel. */
static long change_mask(struct state *s, const u64 *arguments, struct signal_context *context) {
  const long invalid = -22; // EINVAL
  const long fault = -14;   // EFAULT
  u64 before = context->mask;
  u64 change = 0;
  if (arguments[3] != sizeof before) return invalid;
  if (arguments[1]) {
    if (!copy_in(s, &change, arguments[1], sizeof change)) return fault;
    if (arguments[0] > 2) return invalid;
    context->mask = changed_mask(before, arguments[0], change) & ~our_signals;
  }
  return arguments[2] && !copy_out(s, arguments[2], &before, sizeof before) ? fault : 0;
}
/** Makes the thread run its system call when it returns from the handler, where that isn't trapped. */
static void run_system_call(struct state *s, long call, const u64 *arguments, struct signal_context *context) {
  context->rax = (u64)call; // the kernel had set it to an error already
  if (call == SYS_RT_SIGRETURN) {
    context->rip = (u64)slim_signal_return;
    struct signal_context *interrupted = (struct signal_context *)context->rsp;
    interrupted->mask &= ~our_signals;
    undo_resume(interrupted);
    return;
  }
  if (call == SYS_RT_SIGSUSPEND) {
    u64 mask = 0;
    if (copy_in(s, &mask, arguments[0], sizeof mask)) {
      mask &= ~our_signals;
      copy_out(s, arguments[0], &mask, sizeof mask); // the program may keep it in read-only memory
    }
  }
  u64 *stack = (u64 *)(context->rsp - RED_ZONE - sizeof(u64));
  *stack = context->rip;
  context->rsp = (u64)stack;
  context->rip = (u64)slim_resume;
}
/** Goes on after a trapped system call, in the way that suits it. The caller holds the lock. */
static void resume(struct state *s, long call, const u64 *arguments, struct signal_context *context) {
  if (!s->frozen) {
    context->rax = (u64)call;
    context->rip -= SYSCALL_SIZE; // it works now
  } else if (call == SYS_MADVISE) {
    advise(s, arguments, context);
  } else if (call == SYS_RT_SIGPROCMASK) {
    context->rax = (u64)change_mask(s, arguments, context);
  } else {
    run_system_call(s, call, arguments, context);
  }
}
static void on_trapped_call(struct state *s, long call, struct signal_context *context) {
  const u64 arguments[] = {context->rdi, context->rsi, context->rdx, context->r10, context->r8, context->r9};
  struct range used[MAX_POINTERS];
  take_lock_urgently(s);
  s->spent_ns += TRAP_NS;
  if (!find_accesses(call, arguments, used) && !is_known_advice(call, arguments)) {
    s->woken_by = (int)call;
    wake(s);
  }
  wake_if_expensive(s);
  for (u32 i = 0; i < MAX_POINTERS && s->frozen; i++) keep_range(s, used[i]);
  resume(s, call, arguments, context);
  release_lock(s);
}
static void on_system_call(int number, struct signal_info *info, struct signal_context *context) {
  struct state *s = get_state();
  // Freezing starts with this signal too: some of Bun's threads block all others.
  u64 thread = info->queued.value - (u64)s->threads;
  if (info->code == FROM_DISPATCH) {
    on_trapped_call(s, info->trap.system_call, context);
  } else if (info->code == FROM_QUEUE && thread < sizeof s->threads) {
    take_part(s, &s->threads[thread / sizeof(struct thread)], context);
  } else {
    pass_on(s->next_sys, number, info, context);
  }
}

/** Another thread may have put the page back between the fault and here. So a fault that isn't ours is tried once
 *  more, before we believe it. */
static int seen_before(struct state *s, u64 address, u64 instruction) {
  u32 thread = (u32)CALL1(SYS_GETTID, 0);
  u32 slot = thread % MAX_RETRIES;
  int same = s->retries[slot].thread == thread && s->retries[slot].address == address &&
             s->retries[slot].instruction == instruction && s->retries[slot].generation == s->generation;
  s->retries[slot].thread = thread;
  s->retries[slot].address = address;
  s->retries[slot].instruction = instruction;
  s->retries[slot].generation = s->generation;
  return same;
}
static void on_segv(int number, struct signal_info *info, struct signal_context *context) {
  struct state *s = get_state();
  u64 address = (u64)info->address;
  take_lock_urgently(s);
  const struct mapping *region = s->frozen ? find_region(s, address) : 0;
  int ours = 1;
  if (region) {
    restore_page(s, region, address);
    wake_if_expensive(s);
  } else if (s->generation && !seen_before(s, address, context->rip)) {
    ours = 1;
  } else {
    wake(s); // the program's handler can't be interrupted by another SIGSEGV
    ours = 0;
  }
  struct signal_action action = s->next_segv;
  release_lock(s);
  if (!ours) pass_on(action, number, info, context);
}

static void install_handler(int number, signal_handler *handler, u64 flags) {
  struct signal_action action;
  action.handler = (void *)handler;
  action.flags = flags | SA_SIGINFO | SA_RESTORER;
  action.restorer = slim_signal_return;
  action.mask = -1UL;
  CALL4(SYS_RT_SIGACTION, number, &action, 0, sizeof action.mask);
}
static void take_over(int number, signal_handler *handler, struct signal_action *next) {
  struct signal_action action = {0};
  CALL4(SYS_RT_SIGACTION, number, 0, &action, sizeof action.mask);
  if (action.handler == (void *)handler) return;
  *next = action;
  install_handler(number, handler, SA_ONSTACK | SA_RESTART);
}
/** The program may have installed handlers since last time. */
static void take_over_signals(struct state *s) {
  take_over(SIGSEGV, on_segv, &s->next_segv);
  take_over(SIGSYS, on_system_call, &s->next_sys);
  // Its handlers may touch evicted memory too, so they must not block our signals.
  for (int i = 1; i <= SIGNAL_COUNT; i++) {
    struct signal_action action = {0};
    CALL4(SYS_RT_SIGACTION, i, 0, &action, sizeof action.mask);
    if ((u64)action.handler <= 1 || i == SIGSEGV || i == SIGSYS || !(action.mask & our_signals)) continue;
    action.mask &= ~our_signals;
    CALL4(SYS_RT_SIGACTION, i, &action, 0, sizeof action.mask);
  }
}

// ---------------------------------------------------------------- the program's memory

static const struct mapping *mapping_at(const struct workspace *w, u64 address) {
  for (u32 i = 0; i < w->mapping_count; i++) {
    if (address >= w->mappings[i].start && address < w->mappings[i].end) return &w->mappings[i];
  }
  return 0;
}

/** Whether the program may have something here that can be evicted. */
static int is_private_memory(const struct mapping *m, const struct line *line) {
  return !line->shared && line->kind != 'v' /* [vdso] and so on */ && (m->protection & PROT_READ);
}
/** Lists the private mappings. Returns 0 if there is anything we can't deal with. */
static int read_mappings(struct workspace *w) {
  struct reader r;
  struct mapping m = {0};
  struct line line = {0};
  u64 guard_end = 0;
  int fine = 1;
  w->mapping_count = 0;
  open_reader(&r, "/proc/self/maps");
  while (fine && next_mapping(&r, &m, &line)) {
    m.guarded = m.start == guard_end || line.kind == 's' /* [stack] */;
    if (!m.protection) guard_end = m.end;
    // The kernel accesses the buffers of [io_uring] at any time.
    fine = !(line.kind == 'i' && line.shared) && w->mapping_count < MAX_MAPPINGS;
    if (fine && is_private_memory(&m, &line)) w->mappings[w->mapping_count++] = m;
  }
  close_reader(&r);
  return fine;
}
static struct workspace *open_workspace(void) {
  long area =
      system_call(SYS_MMAP, 0, sizeof(struct workspace), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1UL, 0);
  if (is_error(area)) return 0;
  struct workspace *w = (struct workspace *)area;
  w->pagemap_file = CALL2(SYS_OPEN, "/proc/self/pagemap", O_CLOEXEC);
  return w;
}
static void close_workspace(struct workspace *w) {
  if (w->pagemap_file >= 0) CALL1(SYS_CLOSE, w->pagemap_file);
  CALL2(SYS_MUNMAP, w, sizeof *w);
}

enum { PAGE_PRESENT = 63, PAGE_SWAPPED = 62, PAGE_FILE = 61 };
static int is_resident_page(u64 pagemap) { return (pagemap >> PAGE_PRESENT & 1) != 0; }
static int is_private_page(u64 pagemap) { return (pagemap >> PAGE_PRESENT & 1) && !(pagemap >> PAGE_FILE & 1); }

typedef int page_visitor(struct state *s, struct workspace *w, const struct mapping *m, u64 address);
/** Calls `visit` for each resident private page of a mapping, until it returns 0. */
static int for_each_page(struct state *s, struct workspace *w, const struct mapping *m, page_visitor *visit) {
  const u64 capacity = sizeof w->pagemap / sizeof *w->pagemap;
  for (u64 start = m->start; start < m->end; start += capacity * PAGE) {
    u64 count = min(capacity, (m->end - start) / PAGE);
    if (CALL4(SYS_PREAD64, w->pagemap_file, w->pagemap, count * sizeof(u64), start / PAGE * sizeof(u64)) < 0) return 0;
    for (u64 i = 0; i < count; i++) {
      if (is_private_page(w->pagemap[i]) && !visit(s, w, m, start + i * PAGE)) return 0;
    }
  }
  return 1;
}
static int find_any(struct state *s, struct workspace *w, const struct mapping *m, u64 address) {
  (void)s, (void)w, (void)m, (void)address;
  return 0;
}
// ---------------------------------------------------------------- the program's threads

typedef int thread_visitor(struct state *s, struct workspace *w, u32 id);
/** What the kernel says about a file in a directory. */
struct directory_entry {
  u64 inode, offset;
  u16 size;
  u8 type;
  char name[5];
};
enum { DIRECTORY_WORDS = 256 };
/** Calls `visit` for the threads in a list, except thread `self`, until it returns 0. */
static int visit_threads(struct state *s, struct workspace *w, thread_visitor *visit, u32 self, const u64 *list,
                         u64 size) {
  for (u64 at = 0; at < size;) {
    const struct directory_entry *e = (const struct directory_entry *)(list + at / sizeof *list);
    u32 id = 0;
    for (const char *name = e->name; digit(*name) >= 0; name++) id = id * 10 + (u32)digit(*name);
    if (id && id != self && !visit(s, w, id)) return 0;
    at += e->size;
  }
  return 1;
}
/** Calls `visit` for each thread but this one, until it returns 0. */
static int for_each_thread(struct state *s, struct workspace *w, thread_visitor *visit) {
  u64 list[DIRECTORY_WORDS] = {0};
  u32 self = (u32)CALL1(SYS_GETTID, 0);
  long directory = CALL2(SYS_OPEN, "/proc/self/task", O_DIRECTORY | O_CLOEXEC);
  if (directory < 0) return 0;
  long size = 0;
  int fine = 1;
  while (fine && (size = CALL3(SYS_GETDENTS64, directory, list, sizeof list)) > 0) {
    fine = visit_threads(s, w, visit, self, list, (u64)size);
  }
  CALL1(SYS_CLOSE, directory);
  return fine;
}

static u64 thread_start_time(u32 id) {
  struct reader r;
  int c = 0;
  open_thread_file(&r, id, "/stat");
  skip_to(&r, ')');
  enum { FIELD = 22, AFTER_NAME = 3 };
  for (int i = AFTER_NAME; i <= FIELD; i++) skip_to(&r, ' ');
  u64 time = next_number(&r, 10, &c);
  close_reader(&r);
  return time;
}
static struct thread *find_thread(struct state *s, u32 id) {
  u64 time = thread_start_time(id);
  for (u32 i = 0; i < s->thread_count; i++) {
    if (s->threads[i].id == id && s->threads[i].start_time == time) return &s->threads[i];
  }
  return 0;
}
static struct thread *add_thread(struct state *s, u32 id) {
  u32 slot = 0;
  while (slot < s->thread_count && s->threads[slot].id) slot++;
  if (slot == MAX_THREADS) return 0;
  if (slot == s->thread_count) s->thread_count++;
  s->threads[slot] = (struct thread){.id = id, .start_time = thread_start_time(id)};
  return &s->threads[slot];
}
/** The system call a thread is asleep in. Returns -1 if it isn't, or if we don't know what that call accesses. */
static long sleeping_call(u32 id, struct range *used, u64 *stack) {
  struct reader r;
  u64 arguments[6];
  int c = 0;
  open_thread_file(&r, id, "/syscall");
  long call = (long)next_number(&r, 10, &c);
  if (c == ' ') {
    for (u32 i = 0; i < 6; i++) arguments[i] = next_number(&r, 16, &c);
    *stack = next_number(&r, 16, &c);
  }
  close_reader(&r);
  return c == ' ' && find_accesses(call, arguments, used) ? call : -1;
}
/** Asks a thread to take part in a freeze, if it hasn't been. This interrupts its system call, which is only right in
 *  calls whose callers have to expect that. */
static int ask_thread(struct state *s, struct workspace *w, u32 id) {
  struct range used[MAX_POINTERS];
  u64 stack = 0;
  struct thread *t = find_thread(s, id);
  if (!t) t = add_thread(s, id);
  if (!t) return 0;
  if (t->asked == s->freeze_number) return 1;
  long call = sleeping_call(id, used, &stack);
  if (call < 0 || call == SYS_RT_SIGSUSPEND) return 0;
  const struct mapping *m = mapping_at(w, stack);
  t->stack = m && m->guarded ? (struct range){m->start, m->end} : (struct range){0, 0};
  t->asked = s->freeze_number;
  w->asked++;
  struct signal_info info = {.number = SIGSYS, .code = FROM_QUEUE};
  info.queued.pid = (int)CALL1(SYS_GETPID, 0);
  info.queued.value = (u64)t;
  return !CALL4(SYS_RT_TGSIGQUEUEINFO, info.queued.pid, id, SIGSYS, &info);
}
static int all_ready(const struct state *s) {
  for (u32 i = 0; i < s->thread_count; i++) {
    const struct thread *t = &s->threads[i];
    if (t->asked == s->freeze_number && __atomic_load_n(&t->ready, __ATOMIC_ACQUIRE) != t->asked) return 0;
  }
  return 1;
}
static int wait_until_ready(const struct state *s) {
  const struct timespec pause = {0, READY_POLL_US * US};
  for (int i = 0; i < READY_POLLS; i++) {
    if (all_ready(s)) return 1;
    CALL2(SYS_NANOSLEEP, &pause, 0);
  }
  return all_ready(s);
}
static void forget_ended_threads(struct state *s) {
  for (u32 i = 0; i < s->thread_count; i++) {
    if (s->threads[i].asked != s->freeze_number) s->threads[i] = (struct thread){0};
  }
}
/** Gets every thread to take part. Returns 0 if one of them has something else to do. */
static int gather_threads(struct state *s, struct workspace *w) {
  do {
    w->asked = 0;
    if (!for_each_thread(s, w, ask_thread) || !wait_until_ready(s)) return 0;
  } while (w->asked); // until there is nobody left who could have started another one
  forget_ended_threads(s);
  return 1;
}

// ---------------------------------------------------------------- freezing

/** Keeps what the kernel may access while the thread sleeps, and what signal delivery needs. */
static int pin_thread(struct state *s, struct workspace *w, u32 id) {
  struct range used[MAX_POINTERS] = {{0, 0}};
  u64 stack = 0;
  const struct thread *t = find_thread(s, id);
  if (!t || t->ready != s->freeze_number) return 0;
  // Buffers of system calls since this freeze started are pinned already, but not those from before this pass.
  if (w->again && sleeping_call(id, used, &stack) < 0) return 0;
  for (u32 i = 0; i < MAX_POINTERS; i++) pin(w, used[i].start, used[i].end);
  pin(w, t->signal_stack.start, t->signal_stack.end);
  const struct mapping *stack_mapping = mapping_at(w, t->stack_pointer);
  const struct mapping *control = mapping_at(w, t->pointer);
  if (!stack_mapping || !control) return 0;
  if (stack_mapping != control) pin(w, stack_mapping->start, stack_mapping->end);
  // The program's thread-local variables are right below the control block. Those can go.
  u64 variables = min(PAGE_UP(t->pointer - s->thread_locals), PAGE_DOWN(t->pointer));
  pin(w, control->start, max(variables, control->start));
  pin(w, PAGE_DOWN(t->pointer), control->end);
  return w->pin_count < MAX_PINS;
}

/** The first part of [*start, end) that isn't pinned. */
static u64 unpinned_part(const struct workspace *w, u64 *start, u64 end) {
  for (u32 i = 0; i < w->pin_count; i++) {
    if (*start >= w->pins[i].start && *start < w->pins[i].end) {
      *start = w->pins[i].end;
      i = -1U; // from the beginning
    }
  }
  for (u32 i = 0; i < w->pin_count; i++) {
    if (w->pins[i].start > *start) end = min(end, w->pins[i].start);
  }
  return end;
}

static struct entry make_entry(u64 address, int restored, u64 offset) {
  return (struct entry){.page = address / PAGE & ((1UL << PAGE_BITS) - 1),
                        .restored = restored != 0,
                        .offset = offset & ((1UL << OFFSET_BITS) - 1)};
}
/** Marks the end of the entries, so that nobody has to check the count. */
static void end_archive(struct archive *a) { a->entries[a->count] = make_entry(-1UL, 1, 0); }
static u64 mix(u64 a, u64 b) {
  unsigned __int128 product = (unsigned __int128)a * b;
  return (u64)product ^ (u64)(product >> 64);
}
/** With a random seed, different contents have a chance of about 1 in 2^64 to get the same one. */
static u64 hash_page(const u8 *page, u64 seed) {
  enum { PAIR = 2 * WORD };
  const u64 odd = 0xe7037ed1a0b428dbUL;
  u64 a = seed;
  u64 b = ~seed;
  for (const u8 *at = page; at < page + PAGE; at += PAIR) {
    a = mix(load64(at) ^ odd, load64(at + WORD) ^ a);
    at += PAIR;
    b = mix(load64(at) ^ odd, load64(at + WORD) ^ b);
  }
  return mix(a ^ odd, b);
}
/** The compressed size of a page that is the same as last time, or 0. Copies its data. */
static u32 reuse_packed(const struct archive *previous, u64 page, u64 hash, u8 *out) {
  if (!previous->area_size) return 0;
  const struct entry *e = first_entry(previous, page);
  if (e->page != page || previous->hashes[e - previous->entries] != hash) return 0;
  u32 size = previous->sizes[e - previous->entries];
  memcpy(out, previous->data + e->offset, size);
  return size;
}
/** Whether one more page fits. Nobody knows in advance how many there will be: the program may still touch new ones. */
static int has_room(const struct archive *a) {
  return a->count + 1 < a->max_count && a->size + (u64)MAX_PACKED <= a->capacity;
}
/** Compresses one page. */
static void store_page(struct state *s, struct packer *p, const struct mapping *m, u64 address) {
  const u8 *page = (const u8 *)address;
  struct archive *a = &s->archive;
  u64 hash = 0;
  u32 size = 0;
  // Pages that read as zero once given back need no data.
  if (!m->anonymous || !is_zero_page(page)) {
    hash = hash_page(page, s->hash_seed);
    size = reuse_packed(&s->previous, address / PAGE, hash, a->data + a->size);
    if (!size) size = pack_page(p, page, a->data + a->size);
  }
  a->hashes[a->count] = hash;
  a->sizes[a->count] = (u16)size;
  a->entries[a->count++] = make_entry(address, !size, a->size);
  a->size += size;
  end_archive(a);
}
/** Compresses a page that was evicted before. Returns 0 if it wasn't. */
static int store_page_again(struct state *s, struct packer *p, u64 address) {
  const u8 *page = (const u8 *)address;
  struct archive *a = &s->archive;
  struct entry *e = first_entry(a, address / PAGE);
  if (e->page != address / PAGE) return 0;
  u64 index = (u64)(e - a->entries);
  u64 hash = hash_page(page, s->hash_seed);
  if (!a->sizes[index] || hash != a->hashes[index]) {
    u32 size = pack_page(p, page, s->unused);
    if (size > a->sizes[index]) {
      *e = make_entry(address, 1, a->size);
      a->size += size;
    }
    memcpy(a->data + e->offset, s->unused, size);
    a->sizes[index] = (u16)size;
    a->hashes[index] = hash;
  }
  e->restored = 0;
  return 1;
}
/** Gives back a range, except pages marked as swapped out: those haven't been stored. */
static void drop_pages(const u64 *pagemap, u64 start, u64 count) {
  for (u64 i = 0; i < count; i++) {
    u64 first = i;
    while (i < count && !(pagemap[i] >> PAGE_SWAPPED & 1)) i++;
    if (i > first) CALL3(SYS_MADVISE, start + first * PAGE, (i - first) * PAGE, MADV_DONTNEED);
  }
}
/** Which pages of a range are resident. Returns 0 if it fails. */
static int read_pagemap(struct workspace *w, u64 start, u64 count) {
  return CALL4(SYS_PREAD64, w->pagemap_file, w->pagemap, count * sizeof(u64), start / PAGE * sizeof(u64)) ==
         (long)(count * sizeof(u64));
}
/** Adds an address range to the evicted ones. Returns 0 if there is no room. */
static int add_region(struct state *s, struct mapping part) {
  if (s->region_count) {
    struct mapping *last = &s->regions[s->region_count - 1];
    if (last->end == part.start && last->protection == part.protection) {
      last->end = part.end;
      return 1;
    }
  }
  if (s->region_count == MAX_REGIONS) return 0;
  s->regions[s->region_count++] = part;
  return 1;
}
/** Compresses the private pages of a range, as listed in w->pagemap. */
static void store_range(struct state *s, struct workspace *w, const struct mapping *part) {
  for (u64 i = 0; i < (part->end - part->start) / PAGE; i++) {
    u64 page = part->start + i * PAGE;
    if (!is_private_page(w->pagemap[i])) continue;
    int stored = has_room(&s->archive);
    if (stored && w->again) stored = store_page_again(s, &w->packer, page);
    else if (stored) store_page(s, &w->packer, part, page);
    if (!stored) w->pagemap[i] |= 1UL << PAGE_SWAPPED; // so it stays
  }
}
/** Evicts the resident pages of a range. */
static void evict_range(struct state *s, struct workspace *w, struct mapping part) {
  u64 size = part.end - part.start;
  if (!w->again && !add_region(s, part)) return;
  // It is read by no one but us while we have the lock, unless a thread wakes up. Then it can go on reading. When it
  // writes, it gets SIGSEGV and waits for the lock.
  if (CALL3(SYS_MPROTECT, part.start, size, PROT_READ)) die();
  // Until now, pages could change from the file's to private ones.
  int known = read_pagemap(w, part.start, size / PAGE);
  if (known) store_range(s, w, &part);
  if (CALL3(SYS_MPROTECT, part.start, size, PROT_NONE)) die();
  if (known) drop_pages(w->pagemap, part.start, size / PAGE);
}

/** Finds what to evict at once in `count` pages of w->pagemap. The result counts pages from there too. */
static struct range find_resident(const u64 *pagemap, u64 count) {
  struct range batch = {0, 0};
  u32 found = 0;
  for (u64 i = 0; i < count && found < BATCH_PAGES; i++) {
    if (!is_resident_page(pagemap[i])) continue;
    if (!found++) batch.start = i;
    batch.end = i + 1;
  }
  return batch;
}
/** Whether a page is still evicted. If it is resident all the same, then only because the kernel fills up to 16 KB
 *  around a page that is put back. It contains zeros, which nobody may see. */
static int is_evicted(const struct state *s, u64 address) {
  const struct entry *e = first_entry(&s->archive, address / PAGE);
  return e->page == address / PAGE && !e->restored;
}
/** The first pages of a batch that are all resident, and either all evicted or all put back. */
static struct range similar_part(const struct state *s, const struct workspace *w, u64 start, struct range batch) {
  int evicted = is_evicted(s, start + batch.start * PAGE);
  u64 end = batch.start;
  while (end < batch.end && is_resident_page(w->pagemap[end]) && is_evicted(s, start + end * PAGE) == evicted) end++;
  return (struct range){batch.start, end};
}
static struct range choose_batch(const struct state *s, const struct workspace *w, u64 start, u64 count,
                                 int anonymous) {
  struct range batch = find_resident(w->pagemap, count);
  if (w->again) {
    batch = similar_part(s, w, start, batch);
  } else if (!anonymous) {
    // Include what isn't resident, or the kernel reads that from the file whenever something close to it is touched.
    batch.start = 0;
    if (batch.end < BATCH_PAGES) batch.end = min(count, BATCH_PAGES);
  }
  return batch;
}
/** Looks at the part of mapping `m` from `start`, evicts at most one batch of it, and returns where to go on. */
static u64 evict_batch(struct state *s, struct workspace *w, const struct mapping *m, u64 start) {
  u64 end = unpinned_part(w, &start, m->end);
  if (start >= m->end) return m->end;
  u64 count = min((end - start) / PAGE, w->window);
  if (!read_pagemap(w, start, count)) return m->end;
  struct range batch = choose_batch(s, w, start, count, m->anonymous);
  w->window = batch.end ? SMALL_WINDOW : PAGEMAP_WINDOW;
  if (!batch.end) return start + count * PAGE;
  struct mapping part = *m;
  part.start = start + batch.start * PAGE;
  part.end = start + batch.end * PAGE;
  if (w->again && is_evicted(s, part.start)) CALL3(SYS_MADVISE, part.start, part.end - part.start, MADV_DONTNEED);
  else evict_range(s, w, part);
  return part.end;
}
/** Lets the program's threads go first. */
static void take_lock_patiently(struct state *s) {
  const struct timespec pause = {0, 20000};
  while (__atomic_load_n(&s->waiting, __ATOMIC_RELAXED)) CALL2(SYS_NANOSLEEP, &pause, 0);
  take_lock(s);
}
/** Returns 0 if the program woke up meanwhile. */
static int evict_all(struct state *s, struct workspace *w, const struct mapping *mappings, u64 count) {
  for (u64 i = 0; i < count; i++) {
    const struct mapping m = mappings[i];
    for (u64 at = m.start; at < m.end;) {
      take_lock_patiently(s);
      int frozen = s->frozen;
      if (frozen) at = evict_batch(s, w, &m, at);
      release_lock(s);
      if (!frozen) return 0;
    }
  }
  return 1;
}

static void free_archive(struct archive *a) {
  if (a->area_size) CALL2(SYS_MUNMAP, a->entries, a->area_size);
  *a = (struct archive){0};
}
/** Reserves room for as many pages as there can be. */
static int allocate_archive(struct archive *a) {
  u64 all = 0;
  u64 file = 0;
  resident_pages(&all, &file);
  u64 pages = (all - min(file, all) + 1024) * 2;
  u64 entries = PAGE_UP(pages * sizeof(struct entry));
  u64 hashes = PAGE_UP(pages * sizeof(u64));
  u64 sizes = PAGE_UP(pages * sizeof(u16));
  u64 capacity = min(pages * PAGE, MAX_ARCHIVE);
  u64 size = entries + hashes + sizes + capacity;
  long area =
      system_call(SYS_MMAP, 0, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1UL, 0);
  if (is_error(area)) return 0;
  *a = (struct archive){.entries = (struct entry *)area, .area_size = size, .capacity = capacity, .max_count = pages};
  a->hashes = (u64 *)(area + (long)entries);
  a->sizes = (u16 *)(area + (long)(entries + hashes));
  a->data = (u8 *)(area + (long)(entries + hashes + sizes));
  end_archive(a);
  return 1;
}
static void pin_archive(struct workspace *w, const struct archive *a) {
  pin(w, (u64)a->entries, (u64)a->entries + a->area_size);
}
/** Gets ready for a freeze. From here on, `frozen` is set, though nothing is evicted yet. */
static int begin_freeze(struct state *s, struct workspace *w) {
  free_archive(&s->previous);
  s->previous = s->archive;
  if (!allocate_archive(&s->archive)) return 0;
  s->spent_ns = 0;
  s->freeze_number++;
  s->frozen = 1;
  pin(w, (u64)s, (u64)slim_image_end);
  pin(w, (u64)w, (u64)(w + 1));
  pin(w, (u64)s->regions, (u64)(s->regions + MAX_REGIONS));
  pin_archive(w, &s->archive);
  pin_archive(w, &s->previous);
  return 1;
}
/** Programs can ask the kernel to never let memory become executable again (PR_SET_MDWE). Then code can't be made
 *  inaccessible for a while, and stays as it is. */
static void pin_locked_code(struct workspace *w) {
  const long get_policy = 66; // PR_GET_MDWE. Older kernels don't know it, and return an error.
  const long refuse_gain = 1; // PR_MDWE_REFUSE_EXEC_GAIN
  long policy = CALL5(SYS_PRCTL, get_policy, 0, 0, 0, 0);
  if (is_error(policy) || !(policy & refuse_gain)) return;
  for (u32 i = 0; i < w->mapping_count; i++) {
    const struct mapping *m = &w->mappings[i];
    if (m->protection & PROT_EXEC) pin(w, m->start, m->end);
  }
}
/** Everything before the first page can go. The caller holds the lock, but it is released in between. Returns 0 if the
 *  program isn't as quiet as it seemed. */
static int prepare_freeze(struct state *s, struct workspace *w) {
  if (w->pagemap_file < 0 || !read_mappings(w)) return 0;
  if (!w->again) {
    take_over_signals(s); // each time: there may be new ones
    if (!begin_freeze(s, w)) return 0;
    release_lock(s);
    int ready = gather_threads(s, w);
    take_lock(s);
    // The threads may have changed something until they took part.
    if (!ready || !s->frozen || !read_mappings(w)) return 0;
    pin_locked_code(w);
  }
  return for_each_thread(s, w, pin_thread);
}
/** Evicts everything, or what has come back if it is frozen already. Returns 0 if the program did something. */
static int freeze(struct state *s) {
  struct workspace *w = open_workspace();
  if (!w) return 0;
  w->window = PAGEMAP_WINDOW;
  make_encoder(&w->packer.codes);
  take_lock(s);
  w->again = s->frozen;
  s->workspace = w;
  s->restored_pages = 0;
  int done = prepare_freeze(s, w);
  if (!done && !w->again && s->frozen) thaw(s);
  release_lock(s);
  if (done && w->again) done = evict_all(s, w, s->regions, s->region_count);
  else if (done) done = evict_all(s, w, w->mappings, w->mapping_count);
  take_lock(s);
  s->workspace = 0;
  free_archive(&s->previous);
  release_lock(s);
  close_workspace(w);
  return done;
}

// ---------------------------------------------------------------- code

/** Moves a file descriptor out of the way: programs expect theirs to start at 3. */
static int move_high(long file) {
  if (file < 0) return -1;
  long high = CALL3(SYS_FCNTL, file, 1030 /* F_DUPFD_CLOEXEC */, 512);
  CALL1(SYS_CLOSE, file);
  return (int)high;
}
/** The kernel maps 16 pages around each one touched, but not where writes are tracked. So ask for that, of the kind
 *  that needs no handler (Linux 6.7). Without it, a few more pages than needed stay resident. */
static int open_tracker(void) {
  enum { USER_MODE_ONLY = 1, API = 0xaa, WP_ASYNC = 1 << 15 };
  int file = move_high(CALL1(SYS_USERFAULTFD, O_CLOEXEC | USER_MODE_ONLY));
  u64 api[3] = {API, WP_ASYNC, 0};
  if (file < 0 || !CALL3(SYS_IOCTL, file, 0xc018aa3f /* UFFDIO_API */, api)) return file;
  CALL1(SYS_CLOSE, file);
  return -1;
}
static void track_code(struct state *s, int on) {
  for (u32 i = 0; i < s->code_count && s->tracker >= 0; i++) {
    u64 argument[4] = {s->code[i].start, s->code[i].end - s->code[i].start, 2 /* WP */, 0};
    CALL3(SYS_IOCTL, s->tracker, on ? 0xc020aa00 /* UFFDIO_REGISTER */ : 0x8010aa01 /* UFFDIO_UNREGISTER */, argument);
  }
}
static void drop_code(struct state *s) {
  for (u32 i = 0; i < s->code_count; i++) {
    CALL3(SYS_MADVISE, s->code[i].start, s->code[i].end - s->code[i].start, MADV_DONTNEED);
  }
}
/** Everything mapped from a file that nobody writes to. Programs may map more of it later. */
static void find_code(struct state *s) {
  struct reader r;
  struct mapping m;
  struct line line;
  struct workspace *w = open_workspace();
  if (!w) return;
  s->code_count = 0;
  open_reader(&r, "/proc/self/maps");
  while (s->code_count < MAX_CODE && next_mapping(&r, &m, &line)) {
    int constant = line.name == '/' && (m.protection & PROT_READ) && !(m.protection & PROT_WRITE);
    if (!constant || w->pagemap_file < 0 || m.start == (u64)slim_image) continue;
    // Private pages mean that the dynamic linker has written to it.
    if (!for_each_page(s, w, &m, find_any)) continue;
    s->code[s->code_count++] = (struct range){m.start, m.end};
    CALL3(SYS_MADVISE, m.start, m.end - m.start, MADV_NOHUGEPAGE); // or touching one byte brings in 2 MB
  }
  close_reader(&r);
  close_workspace(w);
}

// ---------------------------------------------------------------- the trimming thread

struct trimmer {
  u64 tick_us, last_cpu, last_time;
  u64 quiet_since, quiet_cpu; // CPU time used when the quiet spell started
  u64 code_floor;             // resident file pages after the last trim
  long credit_ns;             // CPU time that may be spent on saving memory
  int was_frozen;
  u64 last_freeze;
  u64 awake_cpu; // CPU time used when the program last woke up
};

static void trim_code(struct state *s, struct trimmer *t, u64 growth) {
  u64 all = 0;
  u64 file = 0;
  resident_pages(&all, &file);
  if (file < t->code_floor) t->code_floor = file;
  if (file <= t->code_floor + growth) return;
  drop_code(s);
  t->credit_ns -= (long)((file - t->code_floor) * CODE_PAGE_NS);
  resident_pages(&all, &t->code_floor);
}
static void start_quiet(struct trimmer *t, u64 now) {
  t->quiet_since = now;
  t->quiet_cpu = cpu_ns();
}
static void free_archive_safely(struct state *s) {
  take_lock(s);
  if (!s->frozen) free_archive(&s->archive);
  release_lock(s);
}
static void go_to_sleep(struct state *s, struct trimmer *t, u64 now) {
  u64 before = cpu_ns();
  find_code(s);
  int done = freeze(s);
  t->credit_ns -= (long)(cpu_ns() - before) * 2; // waking costs something too
  start_quiet(t, now);
  if (!done) return;
  t->was_frozen = 1;
  t->last_freeze = now;
  track_code(s, 1);
  t->code_floor = 0;
  trim_code(s, t, 0);
}
static void freeze_again(struct state *s, struct trimmer *t) {
  u64 before = cpu_ns();
  freeze(s);
  t->credit_ns -= (long)(cpu_ns() - before);
  t->last_freeze = now_ns();
}
/** What to do once the program has woken up. */
static void after_waking(struct state *s, struct trimmer *t, u64 now, u64 cpu) {
  if (t->was_frozen) {
    track_code(s, 0);
    t->was_frozen = 0;
    t->awake_cpu = cpu;
    start_quiet(t, now);
  }
  if (s->archive.area_size && cpu - t->awake_cpu > FORGET_AFTER_US * US) free_archive_safely(s);
}
static int came_back(const struct state *s, const struct trimmer *t, u64 now) {
  return s->restored_pages > REFREEZE_PAGES && now - t->last_freeze > REFREEZE_US * US;
}
/** Freezing pays off if the program stays quiet for longer than it takes. Nobody knows, but if it has been quiet for
 * that long already, it is likely. Otherwise, a program that waits for something while it starts would be frozen there.
 */
static u64 patience_ns(void) {
  u64 all = 0;
  u64 file = 0;
  resident_pages(&all, &file);
  return max(QUIET_US * US, (all - min(file, all)) * FREEZE_PAGE_NS);
}
/** Saves memory where it is worth it. */
static void save_memory(struct state *s, struct trimmer *t, u64 now, int busy) {
  int frozen = t->was_frozen;
  int affordable = t->credit_ns > 0;
  // Few pages of code come in while it is frozen or does little, so there it costs next to nothing.
  if (frozen || affordable || !busy) trim_code(s, t, busy ? CODE_GROWTH_PAGES : CODE_IDLE_PAGES);
  if (!affordable || s->hopeless) return;
  if (frozen && came_back(s, t, now)) freeze_again(s, t);
  if (!frozen && now - t->quiet_since > patience_ns()) go_to_sleep(s, t, now);
}
static void tick(struct state *s, struct trimmer *t) {
  u64 now = now_ns();
  u64 cpu = cpu_ns();
  u64 passed = now - t->last_time;
  int busy = cpu - t->last_cpu > passed / BUSY_SHARE;
  __atomic_store_n(&s->spent_ns, 0, __ATOMIC_RELAXED);
  if (!__atomic_load_n(&s->frozen, __ATOMIC_ACQUIRE)) after_waking(s, t, now, cpu);
  if (cpu - t->quiet_cpu > max(QUIET_US * US, now - t->quiet_since) / QUIET_SHARE) start_quiet(t, now);
  t->credit_ns = min_signed(t->credit_ns + (long)(passed / CREDIT_SHARE), (long)(MAX_CREDIT_US * US));
  t->tick_us = busy ? TICK_BUSY_US : min(t->tick_us * 2, t->was_frozen ? TICK_FROZEN_US : TICK_IDLE_US);
  t->last_cpu = cpu;
  t->last_time = now;
  save_memory(s, t, now, busy);
}
__attribute__((used, noreturn)) static void slim_trimmer(void) {
  struct state *s = get_state();
  struct trimmer t = {.tick_us = TICK_BUSY_US, .last_cpu = cpu_ns(), .last_time = now_ns()};
  start_quiet(&t, t.last_time);
  t.credit_ns = (long)(MAX_CREDIT_US * US);
  for (;;) {
    struct timespec pause = {0, (long)t.tick_us * 1000};
    CALL2(SYS_NANOSLEEP, &pause, 0);
    tick(s, &t);
  }
}

// ---------------------------------------------------------------- startup

static int equal(const char *a, const char *b) {
  while (*a && *a == *b) a++, b++;
  return *a == *b;
}
/** Changing an inaccessible page through /proc/self/mem is what everything relies on. Some systems forbid it. */
static int can_refill(int file, u8 *scratch) {
  const u8 value = 42;
  if (CALL3(SYS_MPROTECT, scratch, PAGE, PROT_NONE)) return 0;
  int written = CALL4(SYS_PWRITE64, file, &value, 1, scratch) == 1;
  CALL3(SYS_MPROTECT, scratch, PAGE, PROT_READ | PROT_WRITE);
  return written && *scratch == value;
}
static const u8 *random_bytes(const u64 *auxiliary) {
  enum { AT_RANDOM = 25 };
  while (auxiliary[0] && auxiliary[0] != AT_RANDOM) auxiliary += 2;
  return auxiliary[0] ? (const u8 *)auxiliary[1] : slim_image;
}
static u64 thread_local_size(const u64 *auxiliary) {
  const struct program_header *headers = 0;
  u64 count = 0;
  for (; auxiliary[0]; auxiliary += 2) {
    if (auxiliary[0] == 3 /* AT_PHDR */) headers = (const struct program_header *)auxiliary[1];
    if (auxiliary[0] == 5 /* AT_PHNUM */) count = auxiliary[1];
  }
  for (u64 i = 0; headers && i < count; i++) {
    if (headers[i].type == 7 /* PT_TLS */) return headers[i].memory_size;
  }
  return 0;
}
/** Called before the program's own entry point, with the stack as the kernel set it up. Returns that entry point. */
__attribute__((used)) static u64 slim_start(const u64 *stack) {
  u64 entry = (u64)slim_image - slim_header.image_address + slim_header.original_entry;
  const u64 *item = stack + 2 + stack[0]; // skip the arguments
  for (; *item; item++) {
    if (equal((const char *)*item, "MINIBUN=0")) return entry;
  }
  struct state *s = get_state();
  long mapped = system_call(SYS_MMAP, (u64)s, STATE_SIZE, PROT_READ | PROT_WRITE,
                            MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1UL, 0);
  if (mapped != (long)s) return entry;
  s->thread_locals = thread_local_size(item + 1);
  s->memory_file = move_high(CALL2(SYS_OPEN, "/proc/self/mem", O_RDWR | O_CLOEXEC));
  s->hopeless = s->memory_file < 0 || !can_refill(s->memory_file, (u8 *)PAGE_UP(s->unused));
  s->tracker = open_tracker();
  make_decoder(&s->decoder);
  long regions = system_call(SYS_MMAP, 0, MAX_REGIONS * sizeof(struct mapping), PROT_READ | PROT_WRITE,
                             MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1UL, 0);
  if (is_error(regions)) return entry;
  s->regions = (struct mapping *)regions;
  s->hash_seed = now_ns() ^ load64(random_bytes(item + 1));
  find_code(s);
  // The thread starts with all signals blocked: the program's handlers must not run on its small stack.
  u64 all = -1UL;
  u64 old = 0;
  CALL4(SYS_RT_SIGPROCMASK, 2 /* SETMASK */, &all, &old, sizeof all);
  slim_start_thread((u64)s + STATE_SIZE);
  CALL4(SYS_RT_SIGPROCMASK, 2, &old, 0, sizeof old);
  return entry;
}

#ifdef MINIBUN_TEST
// ---------------------------------------------------------------- for tests/runner.cpp, which links with this file

const u8 slim_image_end[1] = {0};
u32 slim_test_pack(const u8 *page, u8 *out);
void slim_test_unpack(const u8 *in, u32 size, u8 *page);

/** *out needs room for two pages. */
u32 slim_test_pack(const u8 *page, u8 *out) {
  static struct packer packer;
  make_encoder(&packer.codes);
  return pack_page(&packer, page, out);
}
/** *page needs room for 8 bytes more. */
void slim_test_unpack(const u8 *in, u32 size, u8 *page) {
  static struct decoder decoder;
  if (!decoder.literals[0]) make_decoder(&decoder);
  unpack_page(&decoder, in, size, page);
}
#endif

// NOLINTEND(misc-include-cleaner)
