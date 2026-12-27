// macOS can't tell us about system calls. But programs only make them through the functions of the system's libraries,
// and have the addresses of those in tables. We replace the ones that matter by our own, which put back what the
// function is about to access, and go on to it.
#include "system_calls_macos.h"

#include "../compression/page_codec.h"
#include "../freezing/page_eviction.h"
#include "../freezing/page_restoring.h"
#include "../startup/entry_point.h"
#include "../target_program/memory_map.h"
#include "touched_pages.h"

#include <dlfcn.h>
#include <errno.h>
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <pthread.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

enum { CALL_NS = 200 }; // estimated cost of looking after one call
enum { VARIADIC = 8 };  // the first argument after the named ones, which is on the stack
enum { MAX_NAME = 32, LONG_NAME = 80 };

// ---------------------------------------------------------------- what system functions access

/** Functions that access what their arguments say, and nothing else. */
static const struct call {
  char name[MAX_NAME];
  int16_t number; // of the system call, if a thread may wait in it for long
  struct access accesses[MAX_POINTERS];
} calls[] = {
    {"read", SYS_read, {{1, 2, 1}}},
    {"read$NOCANCEL", SYS_read_nocancel, {{1, 2, 1}}},
    {"pread", 0, {{1, 2, 1}}},
    {"pread$NOCANCEL", 0, {{1, 2, 1}}},
    {"write", SYS_write, {{1, 2, 1}}},
    {"write$NOCANCEL", SYS_write_nocancel, {{1, 2, 1}}},
    {"pwrite", 0, {{1, 2, 1}}},
    {"pwrite$NOCANCEL", 0, {{1, 2, 1}}},
    {"kevent", SYS_kevent, {{1, 2, 32}, {3, 4, 32}, {5, NONE, TIME}}},
    {"kevent64", SYS_kevent64, {{1, 2, 48}, {3, 4, 48}, {6, NONE, TIME}}},
    {"poll", SYS_poll, {{0, 1, 8}}},
    {"poll$NOCANCEL", SYS_poll_nocancel, {{0, 1, 8}}},
    {"select", SYS_select, {{1, NONE, 128}, {2, NONE, 128}, {3, NONE, 128}, {4, NONE, TIME}}},
    {"select$DARWIN_EXTSN", SYS_select_nocancel, {{1, NONE, 128}, {2, NONE, 128}, {3, NONE, 128}, {4, NONE, TIME}}},
    {"__ulock_wait", SYS_ulock_wait, {{1, NONE, 8}}},
    {"__ulock_wait2", SYS_ulock_wait2, {{1, NONE, 8}}},
    {"wait4", SYS_wait4, {{1, NONE, 4}, {3, NONE, STATUS}}},
    {"waitpid", SYS_wait4_nocancel, {{1, NONE, 4}, {3, NONE, STATUS}}},
    {"mach_msg", 0, {{0, 2, 1}, {0, 3, 1}}},
    {"", -31, {{0, 2, 1}, {0, 3, 1}}}, // mach_msg_trap
    {"", -47, {{0, 6, 1}}},            // mach_msg2_trap
    {"recv", 0, {{1, 2, 1}}},
    {"recvfrom", SYS_recvfrom, {{1, 2, 1}, {4, NONE, ADDRESS}, {5, NONE, 4}}},
    {"recvfrom$NOCANCEL", SYS_recvfrom_nocancel, {{1, 2, 1}, {4, NONE, ADDRESS}, {5, NONE, 4}}},
    {"send", 0, {{1, 2, 1}}},
    {"sendto", SYS_sendto, {{1, 2, 1}, {4, NONE, ADDRESS}}},
    {"sendto$NOCANCEL", SYS_sendto_nocancel, {{1, 2, 1}, {4, NONE, ADDRESS}}},
    {"accept", SYS_accept, {{1, NONE, ADDRESS}, {2, NONE, 4}}},
    {"connect", SYS_connect, {{1, 2, 1}}},
    {"bind", 0, {{1, 2, 1}}},
    {"getsockname", 0, {{1, NONE, ADDRESS}, {2, NONE, 4}}},
    {"getpeername", 0, {{1, NONE, ADDRESS}, {2, NONE, 4}}},
    {"getsockopt", 0, {{3, NONE, ADDRESS}, {4, NONE, 4}}},
    {"setsockopt", 0, {{3, 4, 1}}},
    {"pipe", 0, {{0, NONE, 8}}},
    {"socketpair", 0, {{3, NONE, 8}}},
    {"open", 0, {{0, NONE, TEXT}}},
    {"open$NOCANCEL", 0, {{0, NONE, TEXT}}},
    {"openat", 0, {{1, NONE, TEXT}}},
    {"openat$NOCANCEL", 0, {{1, NONE, TEXT}}},
    {"mincore", 0, {{2, NONE, 4096}}}, // one byte per page
    {"fcntl", 0, {{VARIADIC, NONE, 1024}}},
    {"ioctl", 0, {{VARIADIC, NONE, 1024}}},
    {"stat", 0, {{0, NONE, TEXT}, {1, NONE, STATUS}}},
    {"stat64", 0, {{0, NONE, TEXT}, {1, NONE, STATUS}}},
    {"lstat", 0, {{0, NONE, TEXT}, {1, NONE, STATUS}}},
    {"lstat64", 0, {{0, NONE, TEXT}, {1, NONE, STATUS}}},
    {"fstat", 0, {{1, NONE, STATUS}}},
    {"fstat64", 0, {{1, NONE, STATUS}}},
    {"fstatat", 0, {{1, NONE, TEXT}, {2, NONE, STATUS}}},
    {"chdir", 0, {{0, NONE, TEXT}}},
    {"chmod", 0, {{0, NONE, TEXT}}},
    {"mkdir", 0, {{0, NONE, TEXT}}},
    {"mkdirat", 0, {{1, NONE, TEXT}}},
    {"rmdir", 0, {{0, NONE, TEXT}}},
    {"unlink", 0, {{0, NONE, TEXT}}},
    {"unlinkat", 0, {{1, NONE, TEXT}}},
    {"rename", 0, {{0, NONE, TEXT}, {1, NONE, TEXT}}},
    {"link", 0, {{0, NONE, TEXT}, {1, NONE, TEXT}}},
    {"symlink", 0, {{0, NONE, TEXT}, {1, NONE, TEXT}}},
    {"truncate", 0, {{0, NONE, TEXT}}},
    {"access", 0, {{0, NONE, TEXT}}},
    {"faccessat", 0, {{1, NONE, TEXT}}},
    {"readlink", 0, {{0, NONE, TEXT}, {1, 2, 1}}},
    {"readlinkat", 0, {{1, NONE, TEXT}, {2, 3, 1}}},
    {"__getdirentries64", 0, {{1, 2, 1}, {3, NONE, 8}}},
    {"tcgetattr", 0, {{1, NONE, 72}}},
    {"tcsetattr", 0, {{2, NONE, 72}}},
    {"sigprocmask", 0, {{1, NONE, 4}, {2, NONE, 4}}},
    {"pthread_sigmask", 0, {{1, NONE, 4}, {2, NONE, 4}}},
    {"getattrlist", 0, {{0, NONE, TEXT}, {1, NONE, 24}, {2, 3, 1}}},
    {"pthread_setname_np", 0, {{0, NONE, TEXT}}},
    {"getentropy", 0, {{0, 1, 1}}},
    {"getrusage", 0, {{1, NONE, STATUS}}},
};
/** Functions that may access more than that, or change what is mapped. While one is running, nothing is evicted. The
 *  patcher knows those that never have the kernel access any memory. */
static const char others[][LONG_NAME] = {
    "CCRandomGenerateBytes",
    "DNSServiceCreateConnection",
    "DNSServiceProcessResult",
    "DNSServiceQueryRecord",
    "DNSServiceRefDeallocate",
    "_ZNSt3__113basic_ostreamIcNS_11char_traitsIcEEE3putEc",
    "_ZNSt3__113basic_ostreamIcNS_11char_traitsIcEEE5flushEv",
    "_ZNSt3__113basic_ostreamIcNS_11char_traitsIcEEE6sentryC1ERS3_",
    "_ZNSt3__113basic_ostreamIcNS_11char_traitsIcEEE6sentryD1Ev",
    "_ZNSt3__14__fs10filesystem16__symlink_statusERKNS1_4pathEPNS_10error_codeE",
    "_ZNSt3__14__fs10filesystem8__statusERKNS1_4pathEPNS_10error_codeE",
    "_os_signpost_emit_with_name_impl",
    "acl_get_file",
    "arc4random_buf",
    "chown",
    "chroot",
    "clonefile",
    "clonefileat",
    "confstr",
    "connectx",
    "copyfile",
    "dispatch_release",
    "dispatch_resume",
    "dispatch_source_create",
    "dlclose",
    "execve",
    "execvp",
    "exit",
    "fchmodat",
    "fclose",
    "fcopyfile",
    "fflush",
    "fgetc",
    "fgets",
    "fgetxattr",
    "flistxattr",
    "fopen",
    "fopen$DARWIN_EXTSN",
    "fprintf",
    "fputc",
    "fputs",
    "fread",
    "freopen",
    "fseek",
    "futimens",
    "fwrite",
    "getaddrinfo",
    "getc",
    "getcwd",
    "getdelim",
    "getgrnam_r",
    "getgroups",
    "gethostname",
    "getifaddrs",
    "getmntinfo",
    "getnameinfo",
    "getpeereid",
    "getpwnam_r",
    "getpwuid_r",
    "getrlimit",
    "getservbyname",
    "getservbyport",
    "getxattr",
    "gmtime_r",
    "if_indextoname",
    "if_nametoindex",
    "initgroups",
    "lchmod",
    "lchown",
    "linkat",
    "listxattr",
    "localtime",
    "localtime_r",
    "lutimes",
    "mach_port_allocate",
    "mach_port_construct",
    "mach_vm_allocate",
    "mach_vm_map",
    "mach_vm_page_range_query",
    "mach_vm_remap",
    "mkdtemp",
    "mkostemp",
    "mkostemps",
    "mktime",
    "msync",
    "notify_cancel",
    "notify_register_file_descriptor",
    "opendir",
    "openpty",
    "os_log_create",
    "os_signpost_enabled",
    "perror",
    "popen",
    "posix_spawn",
    "posix_spawnp",
    "preadv",
    "preadv$NOCANCEL",
    "printf",
    "proc_listallpids",
    "proc_listchildpids",
    "proc_pidinfo",
    "proc_pidpath",
    "pthread_getname_np",
    "putchar",
    "puts",
    "pwritev",
    "pwritev$NOCANCEL",
    "readdir_r",
    "readv",
    "readv$NOCANCEL",
    "realpath$DARWIN_EXTSN",
    "recvmsg",
    "recvmsg_x",
    "renameat",
    "renameatx_np",
    "sendfile",
    "sendmsg",
    "sendmsg_x",
    "setgroups",
    "setitimer",
    "setlocale",
    "setrlimit",
    "shm_open",
    "shm_unlink",
    "sigaction",
    "signal",
    "sigwait",
    "statfs",
    "statvfs",
    "strerror",
    "strerror_r",
    "strftime",
    "symlinkat",
    "sysconf",
    "sysctl",
    "sysctlbyname",
    "system",
    "timegm",
    "ttyname_r",
    "u_getDataVersion",
    "ubrk_countAvailable",
    "ubrk_getAvailable",
    "ubrk_open",
    "ucal_getCanonicalTimeZoneID",
    "ucal_getHostTimeZone",
    "ucal_getKeywordValuesForLocale",
    "ucal_getTZDataVersion",
    "ucal_getTimeZoneDisplayName",
    "ucal_getTimeZoneOffsetFromLocal",
    "ucal_getTimeZoneTransitionDate",
    "ucal_open",
    "ucal_openTimeZoneIDEnumeration",
    "ucal_openTimeZones",
    "ucfpos_open",
    "ucol_countAvailable",
    "ucol_getAvailable",
    "ucol_getKeywordValues",
    "ucol_getKeywordValuesForLocale",
    "ucol_open",
    "ucurr_getName",
    "ucurr_openISOCurrencies",
    "udat_format",
    "udat_formatForFields",
    "udat_open",
    "udatpg_getBestPatternWithOptions",
    "udatpg_getFieldDisplayName",
    "udatpg_getSkeleton",
    "udatpg_open",
    "udtitvfmt_open",
    "udtitvfmt_openResult",
    "ufieldpositer_open",
    "uidna_nameToASCII",
    "uidna_nameToUnicode",
    "uidna_openUTS46",
    "uldn_keyValueDisplayName",
    "uldn_localeDisplayName",
    "uldn_openForContext",
    "uldn_regionDisplayName",
    "uldn_scriptDisplayName",
    "ulistfmt_openForType",
    "ulistfmt_openResult",
    "uloc_addLikelySubtags",
    "uloc_canonicalize",
    "uloc_countAvailable",
    "uloc_forLanguageTag",
    "uloc_getAvailable",
    "uloc_getBaseName",
    "uloc_getCharacterOrientation",
    "uloc_getCountry",
    "uloc_getDefault",
    "uloc_getKeywordValue",
    "uloc_getLanguage",
    "uloc_getScript",
    "uloc_minimizeSubtags",
    "uloc_openKeywords",
    "uloc_setDefault",
    "uloc_setKeywordValue",
    "uloc_toLanguageTag",
    "uloc_toUnicodeLocaleType",
    "ulocdata_getCLDRVersion",
    "uname",
    "unorm2_getInstance",
    "unorm2_getNFCInstance",
    "unorm2_getNFDInstance",
    "unorm2_getNFKCInstance",
    "unorm2_getNFKDInstance",
    "unum_open",
    "unumf_openForSkeletonAndLocale",
    "unumf_openResult",
    "unumrf_openForSkeletonWithCollapseAndIdentityFallback",
    "unumrf_openResult",
    "unumsys_getName",
    "unumsys_isAlgorithmic",
    "unumsys_open",
    "unumsys_openAvailableNames",
    "unumsys_openByName",
    "uplrules_getKeywords",
    "uplrules_openForType",
    "uplrules_selectForRange",
    "uplrules_selectFormatted",
    "ureldatefmt_open",
    "ureldatefmt_openResult",
    "ures_getByKey",
    "ures_open",
    "utimensat",
    "utimes",
    "vfprintf",
    "vfscanf",
    "vm_inherit",
    "vprintf",
    "vscanf",
    "writev",
    "writev$NOCANCEL",
};
enum {
  CALLS = sizeof calls / sizeof *calls,
  OTHERS = sizeof others / sizeof *others,
};

/** Of calls that aren't in <sys/syscall.h>: from osfmk/mach/syscall_sw.h of the kernel. */
enum {
  SEMAPHORE_WAIT = -36,
  SEMAPHORE_WAIT_SIGNAL = -37,
  SEMAPHORE_TIMED_WAIT = -38,
  SEMAPHORE_TIMED_WAIT_SIGNAL = -39,
  THREAD_SWITCH = -61,
  CLOCK_SLEEP = -62,
};
/** System calls that only wait, or that libraries make with memory of their own. */
static int uses_no_memory(int call) {
  switch (call) {
  case SYS_psynch_mutexwait:
  case SYS_psynch_cvwait:
  case SYS_psynch_rw_rdlock:
  case SYS_psynch_rw_wrlock:
  case SYS___semwait_signal: // nanosleep() too
  case SYS___semwait_signal_nocancel:
  case SYS_workq_kernreturn:
  case SYS_kevent_qos:
  case SYS_kevent_id:
  case SEMAPHORE_WAIT:
  case SEMAPHORE_WAIT_SIGNAL:
  case SEMAPHORE_TIMED_WAIT:
  case SEMAPHORE_TIMED_WAIT_SIGNAL:
  case THREAD_SWITCH:
  case CLOCK_SLEEP:
    return 1;
  default:
    return 0;
  }
}
int uses_hidden_memory(int call) {
  return call == SYS_workq_kernreturn || call == SYS_kevent_qos || call == SYS_kevent_id;
}
int is_after_system_call(uint64_t instruction) {
  const uint32_t supervisor_call = 0xd4001001; // svc #0x80
  uint32_t previous = 0;
  // Threads that are only just being created are at address 0, so it might not be readable.
  return copy_in(&previous, instruction - sizeof previous, sizeof previous) && previous == supervisor_call;
}
int find_accesses(int call, const uint64_t *arguments, struct range *found) {
  for (uint32_t i = 0; i < MAX_POINTERS; i++) found[i] = (struct range){0, 0};
  if (uses_no_memory(call)) return 1;
  for (uint32_t i = 0; i < CALLS; i++) {
    if (!calls[i].number || calls[i].number != call) continue;
    for (uint32_t j = 0; j < MAX_POINTERS; j++) found[j] = accessed_range(&calls[i].accesses[j], arguments);
    return 1;
  }
  return 0;
}

// ---------------------------------------------------------------- what we do before calling them

/** The functions that programs call instead: one for each of the above, all in a row. */
__asm__(".text\n.p2align 2\n"
        "_minibun_stubs:\n  .set index, 0\n"
        "  .rept 512\n  mov w16, #index\n  b minibun_enter\n  .set index, index + 1\n  .endr\n"
        // Saves the arguments, and asks what to do.
        "minibun_enter:\n"
        "  stp x29, x30, [sp, #-96]!\n  mov x29, sp\n"
        "  stp x0, x1, [sp, #16]\n  stp x2, x3, [sp, #32]\n  stp x4, x5, [sp, #48]\n  stp x6, x7, [sp, #64]\n"
        "  str x8, [sp, #80]\n"
        "  mov w0, w16\n  add x1, sp, #16\n  add x2, sp, #96\n  str w16, [sp, #88]\n"
        "  bl _minibun_before_call\n"
        "  mov x17, x0\n  ldr w16, [sp, #88]\n  cmp w16, w1\n"
        "  ldp x0, x1, [sp, #16]\n  ldp x2, x3, [sp, #32]\n  ldp x4, x5, [sp, #48]\n  ldp x6, x7, [sp, #64]\n"
        "  ldr x8, [sp, #80]\n"
        "  b.hs 1f\n"
        "  ldp x29, x30, [sp], #96\n  br x17\n" // it returns to the program
        // It returns to us. Arguments may be on the stack too.
        "1:\n  sub sp, sp, #128\n  add x9, x29, #96\n"
        "  ldp q0, q1, [x9]\n  stp q0, q1, [sp]\n  ldp q0, q1, [x9, #32]\n  stp q0, q1, [sp, #32]\n"
        "  ldp q0, q1, [x9, #64]\n  stp q0, q1, [sp, #64]\n  ldp q0, q1, [x9, #96]\n  stp q0, q1, [sp, #96]\n"
        "  blr x17\n"
        "  mov sp, x29\n  stp x0, x1, [sp, #16]\n  bl _minibun_after_call\n"
        "  ldp x0, x1, [sp, #16]\n  ldp x29, x30, [sp], #96\n  ret\n");
extern HIDDEN const uint32_t minibun_stubs[] __asm("_minibun_stubs");
enum { STUB_SIZE = 2 }; // instructions

/** Functions that need more than that have a replacement each. */
enum {
  MADVISE = CALLS + OTHERS,
  POSIX_MADVISE,
  MMAP,
  MUNMAP,
  MPROTECT,
  VM_DEALLOCATE,
  MACH_VM_DEALLOCATE,
  MACH_VM_PROTECT,
  THREAD_SUSPEND,
  SIGALTSTACK,
  FORK,
  DLOPEN,
  DLSYM,
  SET_EXCEPTION_PORTS,
  FUNCTIONS
};
_Static_assert(CALLS + OTHERS <= 512, "there are too few stubs");
static struct {
  uint64_t original, ours;
} functions[FUNCTIONS];
static uint32_t unknown_calls; // that are running

/** For threads of the program. Nobody can put back a page while they have the lock. So what they are going to need of
 *  their stack has to be there already: the page below, and the one at the top where the system keeps what it knows
 *  about the thread. Neither can go again, because threads that run our code aren't stopped. */
static void lock_from_program(struct frozen_memory *f) {
  if (__atomic_load_n(&f->frozen, __ATOMIC_SEQ_CST)) {
    const volatile uint8_t *here = __builtin_frame_address(0);
    (void)here[-(ptrdiff_t)PAGE];
    (void)*(const volatile uint8_t *)pthread_self();
    (void)*(const volatile int *)&errno;
  }
  take_lock_urgently(&f->lock);
}
int is_in_unknown_call(void) { return __atomic_load_n(&unknown_calls, __ATOMIC_SEQ_CST) != 0; }
void begin_unknown_call(void) {
  struct frozen_memory *f = frozen_memory();
  __atomic_fetch_add(&unknown_calls, 1, __ATOMIC_SEQ_CST);
  if (!__atomic_load_n(&f->frozen, __ATOMIC_SEQ_CST)) return;
  lock_from_program(f);
  wake(f);
  release_lock(&f->lock);
}
void end_unknown_call(void) { __atomic_fetch_sub(&unknown_calls, 1, __ATOMIC_SEQ_CST); }

struct next {
  uint64_t function;
  uint64_t known; // functions below this index don't have to return to us
};
__attribute__((used)) struct next before_call(uint32_t index, const uint64_t *registers,
                                              const uint64_t *stack) __asm("_minibun_before_call");
struct next before_call(uint32_t index, const uint64_t *registers, const uint64_t *stack) {
  struct frozen_memory *f = frozen_memory();
  const struct next next = {functions[index].original, CALLS};
  if (index >= CALLS) {
    begin_unknown_call();
    return next;
  }
  if (!__atomic_load_n(&f->frozen, __ATOMIC_SEQ_CST)) return next;
  uint64_t arguments[VARIADIC + 1];
  memcpy(arguments, registers, VARIADIC * sizeof *arguments);
  arguments[VARIADIC] = *stack;
  lock_from_program(f);
  f->spent_ns += CALL_NS;
  wake_if_expensive(f);
  for (uint32_t i = 0; i < MAX_POINTERS && f->frozen; i++) {
    keep_accessible(f, accessed_range(&calls[index].accesses[i], arguments));
  }
  release_lock(&f->lock);
  return next;
}
__attribute__((used)) void after_call(void) __asm("_minibun_after_call");
void after_call(void) { end_unknown_call(); }

// ---------------------------------------------------------------- functions with a replacement

/** Must be called before a change of the program's mappings, and release_lock() after it. */
static struct lock *lock_mappings(uint64_t start, uint64_t size) {
  struct frozen_memory *f = frozen_memory();
  lock_from_program(f);
  if (f->frozen && (is_evicting() || is_frozen_range(f, start, size))) wake(f);
  return &f->lock;
}
static void *our_mmap(void *start, size_t size, int protection, int flags, int file, off_t offset) {
  if (!(flags & MAP_FIXED)) return mmap(start, size, protection, flags, file, offset); // where nothing is yet
  struct lock *lock = lock_mappings((uint64_t)start, size);
  void *result = mmap(start, size, protection, flags, file, offset);
  release_lock(lock);
  return result;
}
static int our_munmap(void *start, size_t size) {
  struct lock *lock = lock_mappings((uint64_t)start, size);
  int result = munmap(start, size);
  release_lock(lock);
  return result;
}
static int our_mprotect(void *start, size_t size, int protection) {
  struct lock *lock = lock_mappings((uint64_t)start, size);
  int result = mprotect(start, size, protection);
  release_lock(lock);
  return result;
}
static kern_return_t our_vm_deallocate(vm_map_t task, mach_vm_address_t start, mach_vm_size_t size) {
  struct lock *lock = lock_mappings(start, size);
  kern_return_t result = mach_vm_deallocate(task, start, size);
  release_lock(lock);
  return result;
}
static kern_return_t our_vm_protect(vm_map_t task, mach_vm_address_t start, mach_vm_size_t size, boolean_t maximum,
                                    vm_prot_t protection) {
  struct lock *lock = lock_mappings(start, size);
  kern_return_t result = mach_vm_protect(task, start, size, maximum, protection);
  release_lock(lock);
  return result;
}
/** While idle, programs tell the kernel what it may have back. Returns 0 if there is nothing left to tell. */
static int take_advice(struct frozen_memory *f, uint64_t start, uint64_t size, int advice) {
  if (!f->frozen || !is_frozen_range(f, start, size)) return 1;
  switch (advice) {
  case MADV_FREE:
  case MADV_FREE_REUSABLE:
    forget_range(f, start, size);
    return 1;
  case MADV_FREE_REUSE:
    return 1;
  case MADV_DONTNEED: // the contents stay, unlike on Linux
    return 0;
  default:
    wake(f);
    return 1;
  }
}
static int our_madvise(void *start, size_t size, int advice) {
  struct frozen_memory *f = frozen_memory();
  lock_from_program(f);
  int result = take_advice(f, (uint64_t)start, size, advice) ? madvise(start, size, advice) : 0;
  release_lock(&f->lock);
  return result;
}
static int our_posix_madvise(void *start, size_t size, int advice) {
  struct lock *lock = lock_mappings((uint64_t)start, size);
  int result = posix_madvise(start, size, advice);
  release_lock(lock);
  return result;
}
/** JavaScriptCore stops threads to look at their stacks. If one had our lock, everyone would wait for it forever. */
static kern_return_t our_thread_suspend(thread_act_t thread) {
  struct frozen_memory *f = frozen_memory();
  lock_from_program(f);
  kern_return_t result = thread_suspend(thread);
  release_lock(&f->lock);
  return result;
}
static pid_t our_fork(void) {
  begin_unknown_call();
  pid_t child = fork();
  if (child == 0) { // our threads don't exist there, and one of them may have been busy
    struct frozen_memory *f = frozen_memory();
    f->lock = (struct lock){0, 0};
    f->region_count = 0;
    f->frozen = 0;
    task_set_exception_ports(mach_task_self(), EXC_MASK_BAD_ACCESS, MACH_PORT_NULL, EXCEPTION_DEFAULT,
                             THREAD_STATE_NONE);
  }
  end_unknown_call();
  return child;
}

/** The kernel writes to these when a signal arrives. */
enum { MAX_SIGNAL_STACKS = 256 };
static struct range signal_stacks[MAX_SIGNAL_STACKS];
static uint32_t signal_stack_count;
static void remember_signal_stack(const stack_t *stack) {
  if (!stack->ss_sp || (stack->ss_flags & SS_DISABLE)) return;
  struct range range = {(uint64_t)stack->ss_sp, (uint64_t)stack->ss_sp + stack->ss_size};
  uint32_t count = __atomic_load_n(&signal_stack_count, __ATOMIC_ACQUIRE);
  for (uint32_t i = 0; i < count && i < MAX_SIGNAL_STACKS; i++) {
    if (signal_stacks[i].start == range.start && signal_stacks[i].end == range.end) return;
  }
  uint32_t slot = __atomic_fetch_add(&signal_stack_count, 1, __ATOMIC_ACQ_REL);
  if (slot < MAX_SIGNAL_STACKS) signal_stacks[slot] = range;
  else frozen_memory()->hopeless = 1;
}
void pin_signal_stacks(struct memory_map *map) {
  for (uint32_t i = 0; i < signal_stack_count && i < MAX_SIGNAL_STACKS; i++) {
    if (mapping_at(map, signal_stacks[i].start)) pin(map, signal_stacks[i].start, signal_stacks[i].end);
  }
}
extern int kernel_sigaction(int number, const void *action, struct sigaction *old) __asm("___sigaction");
int handles_signals(void) {
  const uint32_t crashes = 1U << SIGILL | 1U << SIGTRAP | 1U << SIGABRT | 1U << SIGEMT | 1U << SIGFPE | 1U << SIGBUS |
                           1U << SIGSEGV | 1U << SIGSYS;
  for (int i = 1; i < NSIG; i++) {
    struct sigaction action;
    if ((crashes >> i & 1) || kernel_sigaction(i, 0, &action)) continue;
    if (action.sa_handler != SIG_DFL && action.sa_handler != SIG_IGN) return 1;
  }
  return 0;
}
static int our_sigaltstack(const stack_t *restrict stack, stack_t *restrict old) {
  begin_unknown_call();
  if (stack) remember_signal_stack(stack);
  int result = sigaltstack(stack, old);
  end_unknown_call();
  return result;
}

// ---------------------------------------------------------------- having programs call ours

static uint64_t replacement(uint64_t function) {
  for (uint32_t i = 0; i < FUNCTIONS; i++) {
    if (functions[i].original == function) return functions[i].ours;
  }
  return 0;
}
/** Replaces the functions in a table of addresses that the dynamic linker has filled in. */
static void replace_in_table(uint64_t *table, uint64_t count) {
  vm_prot_t protection = 0;
  for (uint64_t i = 0; i < count; i++) {
    uint64_t ours = table[i] ? replacement(table[i]) : 0;
    if (!ours) continue;
    if (!protection) { // it is read-only by now
      struct vm_region_submap_info_64 info;
      mach_vm_address_t at = (mach_vm_address_t)table;
      mach_vm_size_t size = 0;
      natural_t depth = 0;
      mach_msg_type_number_t info_count = VM_REGION_SUBMAP_INFO_COUNT_64;
      mach_vm_region_recurse(mach_task_self(), &at, &size, &depth, (vm_region_recurse_info_t)&info, &info_count);
      protection = info.protection;
      protect(PAGE_DOWN(table), PAGE_UP(table + count) - PAGE_DOWN(table), VM_PROT_READ | VM_PROT_WRITE);
    }
    __atomic_store_n(&table[i], ours, __ATOMIC_RELEASE);
  }
  if (protection) protect(PAGE_DOWN(table), PAGE_UP(table + count) - PAGE_DOWN(table), (uint32_t)protection);
}
static void replace_in_segment(const struct segment_command_64 *segment, uint64_t slide) {
  const struct section_64 *sections = (const struct section_64 *)(segment + 1);
  for (uint32_t i = 0; i < segment->nsects; i++) {
    uint32_t type = sections[i].flags & SECTION_TYPE;
    if (type != S_NON_LAZY_SYMBOL_POINTERS && type != S_LAZY_SYMBOL_POINTERS) continue;
    replace_in_table((uint64_t *)(sections[i].addr + slide), sections[i].size / sizeof(uint64_t));
  }
}
static void replace_in_image(const struct mach_header_64 *header) {
  const uint8_t *at = (const uint8_t *)(header + 1);
  uint64_t slide = 0;
  for (uint32_t i = 0; i < header->ncmds; i++) {
    const struct load_command *command = (const struct load_command *)at;
    const struct segment_command_64 *segment = (const struct segment_command_64 *)at;
    at += command->cmdsize;
    if (command->cmd != LC_SEGMENT_64) continue;
    if (segment->fileoff == 0 && segment->filesize) slide = (uint64_t)header - segment->vmaddr; // the first one
    replace_in_segment(segment, slide);
  }
}
/** In the program, and in the native modules that it has loaded. */
static void replace_everywhere(void) {
  replace_in_image((const struct mach_header_64 *)program_header());
  for (uint32_t i = 1; i < _dyld_image_count(); i++) {
    const char *name = _dyld_get_image_name(i);
    const struct mach_header *header = _dyld_get_image_header(i);
    if (!name || !header || !strncmp(name, "/usr/lib/", 9) || !strncmp(name, "/System/", 8)) continue;
    replace_in_image((const struct mach_header_64 *)header);
  }
}
static void *our_dlopen(const char *path, int mode) {
  begin_unknown_call();
  void *library = dlopen(path, mode);
  if (library) replace_everywhere();
  end_unknown_call();
  return library;
}
static void *our_dlsym(void *library, const char *name) {
  void *function = dlsym(library, name);
  uint64_t ours = function ? replacement((uint64_t)function) : 0;
  return ours ? (void *)ours : function;
}

static void replace(uint32_t index, const void *original, const void *ours) {
  functions[index].original = (uint64_t)original;
  functions[index].ours = (uint64_t)ours;
}
void catch_system_calls(void) {
  if (functions[MADVISE].original) return; // once is enough
  for (uint32_t i = 0; i < CALLS + OTHERS; i++) {
    const char *name = i < CALLS ? calls[i].name : others[i - CALLS];
    if (*name) replace(i, dlsym(RTLD_DEFAULT, name), minibun_stubs + (size_t)i * STUB_SIZE);
  }
  replace(MADVISE, (const void *)madvise, (const void *)our_madvise);
  replace(POSIX_MADVISE, (const void *)posix_madvise, (const void *)our_posix_madvise);
  replace(MMAP, (const void *)mmap, (const void *)our_mmap);
  replace(MUNMAP, (const void *)munmap, (const void *)our_munmap);
  replace(MPROTECT, (const void *)mprotect, (const void *)our_mprotect);
  replace(VM_DEALLOCATE, (const void *)vm_deallocate, (const void *)our_vm_deallocate);
  replace(MACH_VM_DEALLOCATE, (const void *)mach_vm_deallocate, (const void *)our_vm_deallocate);
  replace(MACH_VM_PROTECT, (const void *)mach_vm_protect, (const void *)our_vm_protect);
  replace(THREAD_SUSPEND, (const void *)thread_suspend, (const void *)our_thread_suspend);
  replace(SIGALTSTACK, (const void *)sigaltstack, (const void *)our_sigaltstack);
  replace(FORK, (const void *)fork, (const void *)our_fork);
  replace(DLOPEN, (const void *)dlopen, (const void *)our_dlopen);
  replace(DLSYM, (const void *)dlsym, (const void *)our_dlsym);
  replace(SET_EXCEPTION_PORTS, (const void *)thread_set_exception_ports, (const void *)our_thread_set_exception_ports);
  stack_t current;
  if (!sigaltstack(0, &current)) remember_signal_stack(&current);
  replace_everywhere();
}
