// Adds the runtime to a compiled Bun executable: inserts it as two more segments before the last one, which holds what
// the dynamic linker needs, and must stay the last. The runtime itself is a dynamic library, of which only the code and
// the variables are used.
#include "macho.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <iterator>
#include <mach-o/fixup-chains.h>
#include <mach-o/loader.h>
#include <span>
#include <spawn.h>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/types.h>
#include <sys/wait.h>
#include <utility>
#include <vector>

// The runtime, which CMakeLists.txt builds first
__asm__(".const\n"
        "_runtime_image: .incbin \"" RUNTIME_IMAGE "\"\n"
        "_runtime_image_end:\n"
        ".text\n");
extern "C" {
extern const unsigned char runtime_image[];
extern const unsigned char runtime_image_end[];
}

namespace {

constexpr std::uint64_t kPage = 16384;
constexpr std::string_view kCodeSegment = "__MINIBUN";
constexpr std::string_view kDataSegment = "__MINIBUN_DATA";
constexpr std::string_view kLinkSegment = "__LINKEDIT";

/** What the runtime has at the start of its section "__minibun" (see src/startup/entry_point_macos.c). */
struct RuntimeHeader {
  std::array<char, 8> magic;
  std::int64_t program, main, find, known, operators;
};
constexpr std::size_t kNamesSize = 4096; // of the names after it

constexpr std::uint64_t round_up(std::uint64_t value, std::uint64_t unit) { return (value + unit - 1) / unit * unit; }

template <typename T> T read_at(std::span<const unsigned char> bytes, std::uint64_t offset) {
  if (offset > bytes.size() || bytes.size() - offset < sizeof(T)) throw std::runtime_error("the file is damaged");
  T value{};
  std::memcpy(&value, bytes.data() + offset, sizeof value);
  return value;
}
template <typename T> void write_at(Bytes &bytes, std::uint64_t offset, const T &value) {
  if (offset > bytes.size() || bytes.size() - offset < sizeof(T)) throw std::runtime_error("the file is damaged");
  std::memcpy(bytes.data() + offset, &value, sizeof value);
}
std::string text_at(std::span<const unsigned char> bytes, std::uint64_t offset) {
  std::string text;
  while (const char c = read_at<char>(bytes, offset++)) text += c;
  return text;
}
/** Names of segments and sections fill their field if they are long. */
template <typename Field> std::string name_of(const Field &field) { return {field, strnlen(field, sizeof field)}; }

// ---------------------------------------------------------------- reading

struct Command {
  std::uint64_t offset;
  load_command head;
};
struct Segment {
  std::uint64_t offset; // of its command
  segment_command_64 command;
};
struct Layout {
  mach_header_64 header{};
  std::vector<Command> commands;
  std::vector<Segment> segments;
  std::uint64_t commands_end = 0;
  std::uint64_t first_content = UINT64_MAX; // of the first section. Up to there, commands can be added.
  std::uint64_t fixups = 0;                 // what the dynamic linker has to fill in
  std::uint64_t main_command = 0;
};
const Segment &find_segment(const Layout &layout, std::string_view name) {
  for (const Segment &s : layout.segments) {
    if (name_of(s.command.segname) == name) return s;
  }
  throw std::runtime_error("it has no segment " + std::string(name));
}

std::vector<section_64> read_sections(std::span<const unsigned char> file, const Segment &segment) {
  std::vector<section_64> sections;
  for (std::uint64_t i = 0; i < segment.command.nsects; i++)
    sections.push_back(read_at<section_64>(file, segment.offset + sizeof(segment_command_64) + i * sizeof(section_64)));
  return sections;
}
void read_segment(std::span<const unsigned char> file, const Command &command, Layout &layout) {
  const Segment segment{.offset = command.offset, .command = read_at<segment_command_64>(file, command.offset)};
  layout.segments.push_back(segment);
  for (const section_64 &section : read_sections(file, segment)) {
    if (section.offset != 0) layout.first_content = std::min<std::uint64_t>(layout.first_content, section.offset);
  }
}
void read_command(std::span<const unsigned char> file, const Command &command, Layout &layout) {
  switch (command.head.cmd) {
  case LC_SEGMENT_64:
    read_segment(file, command, layout);
    break;
  case LC_DYLD_CHAINED_FIXUPS:
    layout.fixups = read_at<linkedit_data_command>(file, command.offset).dataoff;
    break;
  case LC_MAIN:
    layout.main_command = command.offset;
    break;
  default:
    break;
  }
}
Layout read_layout(std::span<const unsigned char> file) {
  if (file.size() < sizeof(mach_header_64) || read_at<std::uint32_t>(file, 0) != MH_MAGIC_64)
    throw std::runtime_error("not a Mac executable for a single kind of processor");
  Layout layout;
  layout.header = read_at<mach_header_64>(file, 0);
  if (layout.header.cputype != CPU_TYPE_ARM64) throw std::runtime_error("only Apple Silicon executables are supported");
  std::uint64_t offset = sizeof(mach_header_64);
  for (std::uint32_t i = 0; i < layout.header.ncmds; i++) {
    const Command command{.offset = offset, .head = read_at<load_command>(file, offset)};
    if (command.head.cmdsize < sizeof(load_command)) throw std::runtime_error("the file is damaged");
    layout.commands.push_back(command);
    read_command(file, command, layout);
    offset += command.head.cmdsize;
  }
  layout.commands_end = offset;
  if (layout.fixups == 0) throw std::runtime_error("it is made in a way that isn't supported");
  return layout;
}

/** An address that the dynamic linker fills in, and what of. */
struct Import {
  std::string name;
  std::uint64_t address;
};
/** Where the program describes its imports. */
struct Fixups {
  std::span<const unsigned char> file;
  std::uint64_t offset;
  dyld_chained_fixups_header header;
};
/** Addresses that need to be filled in form a chain on each page. */
void read_chain(const Fixups &fixups, const segment_command_64 &segment, std::uint64_t offset,
                std::vector<Import> &imports) {
  constexpr std::uint64_t kStride = 4;
  for (;;) {
    const auto pointer = read_at<dyld_chained_ptr_64_bind>(fixups.file, segment.fileoff + offset);
    if (pointer.bind != 0) {
      const auto import = read_at<dyld_chained_import>(fixups.file, fixups.offset + fixups.header.imports_offset +
                                                                        pointer.ordinal * sizeof(dyld_chained_import));
      imports.push_back(
          {.name = text_at(fixups.file, fixups.offset + fixups.header.symbols_offset + import.name_offset),
           .address = segment.vmaddr + offset});
    }
    if (pointer.next == 0) return;
    offset += pointer.next * kStride;
  }
}
void read_chains(const Fixups &fixups, const segment_command_64 &segment, std::uint64_t offset,
                 std::vector<Import> &imports) {
  const auto starts = read_at<dyld_chained_starts_in_segment>(fixups.file, offset);
  if (starts.pointer_format != DYLD_CHAINED_PTR_64 && starts.pointer_format != DYLD_CHAINED_PTR_64_OFFSET)
    throw std::runtime_error("it is made in a way that isn't supported");
  for (std::uint64_t page = 0; page < starts.page_count; page++) {
    const auto start = read_at<std::uint16_t>(
        fixups.file, offset + offsetof(dyld_chained_starts_in_segment, page_start) + page * sizeof(std::uint16_t));
    if (start != DYLD_CHAINED_PTR_START_NONE) read_chain(fixups, segment, page * starts.page_size + start, imports);
  }
}
std::vector<Import> read_imports(std::span<const unsigned char> file, const Layout &layout) {
  const Fixups fixups{
      .file = file, .offset = layout.fixups, .header = read_at<dyld_chained_fixups_header>(file, layout.fixups)};
  if (fixups.header.imports_format != DYLD_CHAINED_IMPORT)
    throw std::runtime_error("it is made in a way that isn't supported");
  std::vector<Import> imports;
  const std::uint64_t starts = fixups.offset + fixups.header.starts_offset;
  const auto count = read_at<std::uint32_t>(file, starts);
  for (std::uint64_t i = 0; i < count && i < layout.segments.size(); i++) {
    const auto offset = read_at<std::uint32_t>(file, starts + sizeof count + i * sizeof(std::uint32_t));
    if (offset != 0) read_chains(fixups, layout.segments[i].command, starts + offset, imports);
  }
  return imports;
}

// ---------------------------------------------------------------- the runtime

/** The part of the runtime that goes into the program: from the start of its code to the end of its variables. */
struct Runtime {
  Bytes image;
  std::uint64_t code_size = 0;   // the variables come after it
  std::uint64_t memory_size = 0; // of all, including variables that start as zeros
  std::uint64_t header = 0;
  std::uint64_t main = 0;
};
/** The value of a symbol. */
std::uint64_t find_symbol(std::span<const unsigned char> file, const Layout &layout, std::string_view name) {
  for (const Command &command : layout.commands) {
    if (command.head.cmd != LC_SYMTAB) continue;
    const auto table = read_at<symtab_command>(file, command.offset);
    constexpr std::uint64_t kSize = 16; // of an entry: name, 4 bytes of other things, value
    for (std::uint64_t i = 0; i < table.nsyms; i++) {
      const std::uint64_t entry = table.symoff + i * kSize;
      if (text_at(file, table.stroff + read_at<std::uint32_t>(file, entry)) == name)
        return read_at<std::uint64_t>(file, entry + 8);
    }
  }
  throw std::runtime_error("the runtime has no " + std::string(name));
}
/** Has each import contain the place of its name, which the runtime looks up itself. */
void write_import_names(std::span<const unsigned char> file, const Layout &layout, Runtime &runtime) {
  std::string names;
  for (const Import &import : read_imports(file, layout)) {
    write_at(runtime.image, import.address, std::uint64_t{names.size()});
    names += import.name.substr(1); // without the underscore that C names get
    names += '\0';
  }
  if (names.size() > kNamesSize) throw std::runtime_error("the runtime imports too much");
  std::copy(names.begin(), names.end(),
            runtime.image.begin() + static_cast<std::ptrdiff_t>(runtime.header + sizeof(RuntimeHeader)));
}
/** The runtime as it is in memory, where its first segment is at address 0. */
Runtime load_runtime(std::span<const unsigned char> file, const Layout &layout) {
  Runtime runtime;
  for (const Segment &segment : layout.segments) {
    const segment_command_64 &c = segment.command;
    if (name_of(c.segname) == kLinkSegment) continue;
    runtime.memory_size = std::max(runtime.memory_size, c.vmaddr + c.vmsize);
    if (c.filesize == 0) continue;
    runtime.image.resize(c.vmaddr + round_up(c.filesize, kPage));
    std::copy_n(file.begin() + static_cast<std::ptrdiff_t>(c.fileoff), c.filesize,
                runtime.image.begin() + static_cast<std::ptrdiff_t>(c.vmaddr));
  }
  return runtime;
}
Runtime read_runtime() {
  const std::span<const unsigned char> file(runtime_image, runtime_image_end);
  const Layout layout = read_layout(file);
  const Segment &code = find_segment(layout, "__TEXT");
  Runtime runtime = load_runtime(file, layout);
  runtime.code_size = code.command.vmsize;
  runtime.main = find_symbol(file, layout, "_minibun_main");
  for (const section_64 &section : read_sections(file, code)) {
    if (name_of(section.sectname) == "__minibun") runtime.header = section.addr;
  }
  if (runtime.header == 0) throw std::runtime_error("the runtime has no header");
  // Nobody relocates anything else that has addresses.
  for (const section_64 &section : read_sections(file, find_segment(layout, "__DATA_CONST"))) {
    if (name_of(section.sectname) != "__got") throw std::runtime_error("the runtime has constants with addresses");
  }
  write_import_names(file, layout, runtime);
  return runtime;
}

// ---------------------------------------------------------------- writing

/** Moves everything that a command says about the last segment, except in the command of the segment itself. */
void move_offsets(Bytes &command, std::uint64_t distance) {
  const auto move = [&](std::uint64_t field) {
    const auto offset = read_at<std::uint32_t>(command, field);
    if (offset == 0) return;
    if (offset + distance > UINT32_MAX) throw std::runtime_error("it is too large");
    write_at(command, field, static_cast<std::uint32_t>(offset + distance));
  };
  switch (read_at<load_command>(command, 0).cmd) {
  case LC_SYMTAB:
    move(offsetof(symtab_command, symoff));
    move(offsetof(symtab_command, stroff));
    break;
  case LC_DYSYMTAB:
    move(offsetof(dysymtab_command, tocoff));
    move(offsetof(dysymtab_command, modtaboff));
    move(offsetof(dysymtab_command, extrefsymoff));
    move(offsetof(dysymtab_command, indirectsymoff));
    move(offsetof(dysymtab_command, extreloff));
    move(offsetof(dysymtab_command, locreloff));
    break;
  case LC_CODE_SIGNATURE:
  case LC_SEGMENT_SPLIT_INFO:
  case LC_FUNCTION_STARTS:
  case LC_DATA_IN_CODE:
  case LC_DYLIB_CODE_SIGN_DRS:
  case LC_LINKER_OPTIMIZATION_HINT:
  case LC_DYLD_EXPORTS_TRIE:
  case LC_DYLD_CHAINED_FIXUPS:
    move(offsetof(linkedit_data_command, dataoff));
    break;
  default:
    break;
  }
}
segment_command_64 make_segment(std::string_view name, std::uint64_t address, std::uint64_t memory_size,
                                std::uint64_t offset, std::uint64_t file_size, vm_prot_t protection) {
  segment_command_64 segment{};
  segment.cmd = LC_SEGMENT_64;
  segment.cmdsize = sizeof segment;
  std::copy(name.begin(), name.end(), segment.segname);
  segment.vmaddr = address;
  segment.vmsize = memory_size;
  segment.fileoff = offset;
  segment.filesize = file_size;
  segment.maxprot = segment.initprot = protection;
  return segment;
}
/** The commands for our two segments. */
std::vector<Bytes> make_commands(const Runtime &runtime, std::uint64_t address, std::uint64_t offset) {
  segment_command_64 code =
      make_segment(kCodeSegment, address, runtime.code_size, offset, runtime.code_size, VM_PROT_READ | VM_PROT_EXECUTE);
  // The dynamic linker only accepts an entry point in a section with code.
  section_64 section{};
  constexpr std::string_view kSection = "__text";
  std::copy(kSection.begin(), kSection.end(), section.sectname);
  std::copy(kCodeSegment.begin(), kCodeSegment.end(), section.segname);
  section.addr = address;
  section.size = runtime.code_size;
  section.offset = static_cast<std::uint32_t>(offset);
  section.flags = S_ATTR_PURE_INSTRUCTIONS | S_ATTR_SOME_INSTRUCTIONS;
  code.nsects = 1;
  code.cmdsize += sizeof section;
  const segment_command_64 data =
      make_segment(kDataSegment, address + runtime.code_size, runtime.memory_size - runtime.code_size,
                   offset + runtime.code_size, runtime.image.size() - runtime.code_size, VM_PROT_READ | VM_PROT_WRITE);
  std::vector<Bytes> commands{Bytes(code.cmdsize), Bytes(data.cmdsize)};
  write_at(commands[0], 0, code);
  write_at(commands[0], sizeof code, section);
  write_at(commands[1], 0, data);
  return commands;
}

std::uint64_t size_of(const std::vector<Bytes> &commands) {
  std::uint64_t size = 0;
  for (const Bytes &command : commands) size += command.size();
  return size;
}
/** Whether only debuggers want to know. */
bool is_optional(const Bytes &command) {
  const std::uint32_t kind = read_at<load_command>(command, 0).cmd;
  return kind == LC_FUNCTION_STARTS || kind == LC_DATA_IN_CODE || kind == LC_SOURCE_VERSION;
}
/** Removes the description of a part that starts as zeros. The segment that it is in says enough. */
bool remove_zero_section(Bytes &command) {
  if (read_at<load_command>(command, 0).cmd != LC_SEGMENT_64) return false;
  auto segment = read_at<segment_command_64>(command, 0);
  for (std::uint64_t i = segment.nsects; i-- > 0;) {
    const std::uint64_t offset = sizeof segment + i * sizeof(section_64);
    if ((read_at<section_64>(command, offset).flags & SECTION_TYPE) != S_ZEROFILL) continue;
    const auto start = command.begin() + static_cast<std::ptrdiff_t>(offset);
    command.erase(start, start + sizeof(section_64));
    segment.nsects--;
    segment.cmdsize -= static_cast<std::uint32_t>(sizeof(section_64));
    write_at(command, 0, segment);
    return true;
  }
  return false;
}
/** What comes after the commands can't move, so they have to fit. */
void make_room(std::vector<Bytes> &commands, std::uint64_t room) {
  if (size_of(commands) > room) std::erase_if(commands, is_optional);
  while (size_of(commands) > room) {
    if (std::none_of(commands.begin(), commands.end(), remove_zero_section))
      throw std::runtime_error("there is no room for more load commands");
  }
}
/** The name that a program is signed with. Numbers in signatures have their highest byte first. */
std::string read_identifier(std::span<const unsigned char> file) {
  constexpr std::uint32_t kCodeDirectory = 0xfade0c02;
  constexpr std::uint64_t kIndex = 12;      // of the list of parts, whose entries are a type and an offset
  constexpr std::uint64_t kIdentifier = 20; // where a code directory says where the identifier is
  const auto number_at = [&](std::uint64_t offset) {
    std::uint32_t number = 0;
    for (std::uint64_t i = 0; i < sizeof number; i++) number = number << 8U | read_at<unsigned char>(file, offset + i);
    return number;
  };
  for (const Command &command : read_layout(file).commands) {
    if (command.head.cmd != LC_CODE_SIGNATURE) continue;
    const std::uint64_t signature = read_at<linkedit_data_command>(file, command.offset).dataoff;
    const std::uint32_t count = number_at(signature + 8);
    for (std::uint64_t i = 0; i < count; i++) {
      const std::uint64_t part = signature + number_at(signature + kIndex + i * 8 + 4);
      if (number_at(part) == kCodeDirectory) return text_at(file, part + number_at(part + kIdentifier));
    }
  }
  return "bun";
}
std::uint64_t find_function(std::span<const unsigned char> file, const Layout &layout) {
  for (const Import &import : read_imports(file, layout)) {
    if (import.name == "_dlsym") return import.address;
  }
  throw std::runtime_error("it doesn't import dlsym()");
}
void check(std::span<const unsigned char> file, const Layout &layout) {
  const auto has = [&](std::string_view name) {
    return std::any_of(layout.segments.begin(), layout.segments.end(),
                       [&](const Segment &s) { return name_of(s.command.segname) == name; });
  };
  if (has(kCodeSegment)) throw std::runtime_error("already patched");
  if (!has("__BUN") || layout.header.filetype != MH_EXECUTE || layout.main_command == 0)
    throw std::runtime_error("not a compiled Bun executable, or made by a version before 1.2");
  const segment_command_64 &last = layout.segments.back().command;
  if (name_of(last.segname) != kLinkSegment || last.fileoff % kPage != 0 || last.vmaddr % kPage != 0 ||
      last.fileoff + last.filesize > file.size())
    throw std::runtime_error("it is made in a way that isn't supported");
}

/** System functions that never have the kernel access memory which the program doesn't know about, as opposed to those
 *  that src/interception/system_calls_macos.c lists. */
constexpr std::string_view kHarmless =
    "CCCryptorCreateWithMode CCCryptorReset CCCryptorUpdate CCHmacFinal CCHmacInit CCHmacUpdate "
    "CCKeyDerivationPBKDF DNSServiceRefSockFD NDR_record _Block_release _DefaultRuneLocale "
    "_NSConcreteMallocBlock _NSConcreteStackBlock _NSGetArgc _NSGetArgv _NSGetEnviron "
    "_NSGetExecutablePath _NSGetMachExecuteHeader _Unwind_Backtrace _Unwind_GetDataRelBase _Unwind_GetIP "
    "_Unwind_GetIPInfo _Unwind_GetLanguageSpecificData _Unwind_GetRegionStart _Unwind_GetTextRelBase "
    "_Unwind_Resume _Unwind_SetGR _Unwind_SetIP "
    "_ZNKSt3__119__shared_weak_count13__get_deleterERKSt9type_info _ZNKSt3__16locale9use_facetERNS0_2idE "
    "_ZNKSt3__18ios_base6getlocEv _ZNSt3__111__call_onceERVmPvPFvS2_E _ZNSt3__112__next_primeEm "
    "_ZNSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEE6appendEPKcm "
    "_ZNSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEE6appendEmc "
    "_ZNSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEE6assignEmc "
    "_ZNSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEE6insertEmPKcm "
    "_ZNSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEE7reserveEm "
    "_ZNSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEE9push_backEc "
    "_ZNSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEED1Ev _ZNSt3__115system_categoryEv "
    "_ZNSt3__118condition_variable10notify_oneEv "
    "_ZNSt3__118condition_variable4waitERNS_11unique_lockINS_5mutexEEE _ZNSt3__118condition_variableD1Ev "
    "_ZNSt3__119__shared_weak_count14__release_weakEv _ZNSt3__119__shared_weak_count4lockEv "
    "_ZNSt3__119__shared_weak_countD2Ev _ZNSt3__14cerrE _ZNSt3__15ctypeIcE2idE _ZNSt3__15mutex4lockEv "
    "_ZNSt3__15mutex6unlockEv _ZNSt3__15mutexD1Ev _ZNSt3__16__sortIRNS_6__lessIaaEEPaEEvT0_S5_T_ "
    "_ZNSt3__16__sortIRNS_6__lessIhhEEPhEEvT0_S5_T_ _ZNSt3__16__sortIRNS_6__lessIiiEEPiEEvT0_S5_T_ "
    "_ZNSt3__16__sortIRNS_6__lessIjjEEPjEEvT0_S5_T_ _ZNSt3__16__sortIRNS_6__lessImmEEPmEEvT0_S5_T_ "
    "_ZNSt3__16__sortIRNS_6__lessIssEEPsEEvT0_S5_T_ _ZNSt3__16__sortIRNS_6__lessIttEEPtEEvT0_S5_T_ "
    "_ZNSt3__16__sortIRNS_6__lessIxxEEPxEEvT0_S5_T_ _ZNSt3__16__sortIRNS_6__lessIyyEEPyEEvT0_S5_T_ "
    "_ZNSt3__16chrono12steady_clock3nowEv _ZNSt3__16localeD1Ev _ZNSt3__18ios_base5clearEj "
    "_ZNSt3__19to_stringEi _ZSt13set_terminatePFvvE _ZSt15get_new_handlerv _ZSt7nothrow _ZSt9terminatev "
    "_ZdaPv _ZdaPvm _ZdlPv _ZdlPvm _Znam _Znwm _ZnwmRKSt9nothrow_t __clear_cache __cxa_atexit "
    "__cxa_demangle __cxa_guard_acquire __cxa_guard_release __cxa_pure_virtual "
    "__darwin_check_fd_set_overflow __error __exp10 __fpclassifyf __maskrune __mb_cur_max __memcpy_chk "
    "__memmove_chk __memset_chk __pthread_fchdir __sincosf_stret __sprintf_chk __stack_chk_fail "
    "__stack_chk_guard __stderrp __stdinp __stdoutp __strcat_chk __ulock_wake "
    "_dispatch_source_type_mach_recv _dyld_get_image_header _dyld_get_image_name "
    "_dyld_get_image_vmaddr_slide _dyld_image_count _exit _tlv_atexit _tlv_bootstrap abort acos acosf "
    "acosh acoshf alarm asin asinf asinh asinhf atan atan2 atan2f atanf atanh atanhf atexit atoi "
    "backtrace backtrace_symbols bsearch bzero calloc cbrt cbrtf cfmakeraw cfsetispeed cfsetospeed "
    "clearerr clock clock_getres clock_gettime clock_gettime_nsec_np close close$NOCANCEL closedir cos "
    "cosf cosh coshf dirfd dispatch_once_f dispatch_semaphore_create dispatch_semaphore_signal "
    "dispatch_semaphore_wait dispatch_source_set_event_handler dispatch_time dladdr dlerror dup dup2 "
    "environ exp exp2 expf expm1 expm1f fchdir fchmod fchown fdatasync fdopen feof ferror fileno flock "
    "fmod fmodf free freeaddrinfo freeifaddrs frexp frexpf fsync ftell ftruncate getdtablesize getegid "
    "getenv geteuid getgid getpgrp getpid getppid getpriority getprogname getsectiondata getsegbyname "
    "getsegmentdata gettimeofday getuid host_info host_processor_info host_statistics htons hypot hypotf "
    "hypotl inet_aton inet_ntop inet_pton isatty issetugid kill kqueue ldexp listen lldiv log log10 "
    "log10f log1p log1pf log2 log2f logf longjmp lseek mach_absolute_time mach_approximate_time "
    "mach_continuous_approximate_time mach_continuous_time mach_host_self mach_msg_server_once "
    "mach_port_deallocate mach_port_insert_right mach_port_mod_refs mach_port_set_attributes "
    "mach_task_self_ mach_thread_self mach_timebase_info malloc malloc_create_zone malloc_default_zone "
    "malloc_good_size malloc_logger malloc_set_zone_name malloc_size malloc_zone_free "
    "malloc_zone_from_ptr malloc_zone_malloc malloc_zone_memalign malloc_zone_pressure_relief "
    "malloc_zone_realloc malloc_zone_register mbrtowc memchr memcmp memcpy memmove memset "
    "memset_pattern16 memset_pattern4 memset_pattern8 nanosleep nextafter nl_langinfo ntohs "
    "os_unfair_lock_assert_owner os_unfair_lock_lock os_unfair_lock_trylock os_unfair_lock_unlock pause "
    "posix_memalign posix_spawn_file_actions_addchdir_np posix_spawn_file_actions_addclose "
    "posix_spawn_file_actions_adddup2 posix_spawn_file_actions_addinherit_np "
    "posix_spawn_file_actions_addopen posix_spawn_file_actions_destroy posix_spawn_file_actions_init "
    "posix_spawnattr_destroy posix_spawnattr_init posix_spawnattr_setflags posix_spawnattr_setpgroup "
    "posix_spawnattr_setsigdefault posix_spawnattr_setsigmask pow powf pthread_atfork "
    "pthread_attr_destroy pthread_attr_init pthread_attr_setdetachstate pthread_attr_setguardsize "
    "pthread_attr_setstack pthread_attr_setstacksize pthread_cond_broadcast pthread_cond_destroy "
    "pthread_cond_init pthread_cond_signal pthread_cond_timedwait pthread_cond_wait pthread_create "
    "pthread_detach pthread_equal pthread_exit pthread_get_stackaddr_np pthread_get_stacksize_np "
    "pthread_getspecific pthread_jit_write_protect_np pthread_jit_write_protect_supported_np pthread_join "
    "pthread_key_create pthread_key_delete pthread_mach_thread_np pthread_main_np pthread_mutex_destroy "
    "pthread_mutex_init pthread_mutex_lock pthread_mutex_trylock pthread_mutex_unlock "
    "pthread_mutexattr_destroy pthread_mutexattr_init pthread_mutexattr_settype pthread_once "
    "pthread_rwlock_destroy pthread_rwlock_init pthread_rwlock_rdlock pthread_rwlock_unlock "
    "pthread_rwlock_wrlock pthread_self pthread_self_is_exiting_np pthread_set_qos_class_self_np "
    "pthread_setcancelstate pthread_setspecific pthread_threadid_np qsort raise rand realloc sched_yield "
    "semaphore_create semaphore_destroy semaphore_signal semaphore_wait setegid setenv seteuid setgid "
    "setjmp setpgid setpriority setregid setreuid setsid setuid setvbuf shutdown sigaddset sigdelset "
    "sigemptyset sigfillset signal sin sinf sinh sinhf sleep snprintf socket sprintf srand sscanf "
    "strcasecmp strcat strchr strcmp strcpy strcspn strdup strlen strncasecmp strncmp strncpy strndup "
    "strnlen strpbrk strrchr strspn strstr strtod strtof strtol strtold strtoll strtoul strtoull "
    "sys_icache_invalidate tan tanf tanh tanhf task_info tcgetpgrp tcsetpgrp thread_get_state thread_info "
    "thread_resume thread_switch time timingsafe_bcmp u_charDirection u_charType u_errorName "
    "u_getIntPropertyValue u_getUnicodeVersion u_getVersion u_hasBinaryProperty u_isUWhiteSpace "
    "u_strToLower u_strToUpper u_tolower u_toupper u_versionToString ubrk_clone ubrk_close ubrk_current "
    "ubrk_first ubrk_following ubrk_getRuleStatus ubrk_isBoundary ubrk_next ubrk_preceding ubrk_previous "
    "ubrk_setText ubrk_setUText ucal_add ucal_clear ucal_clone ucal_close ucal_get ucal_getAttribute "
    "ucal_getDayOfWeekType ucal_getLimit ucal_getMillis ucal_set ucal_setGregorianChange ucal_setMillis "
    "ucal_setTimeZone ucfpos_close ucfpos_constrainCategory ucfpos_constrainField ucfpos_getCategory "
    "ucfpos_getField ucfpos_getIndexes ucfpos_reset ucol_close ucol_getAttribute ucol_getRules "
    "ucol_setAttribute ucol_strcoll ucol_strcollUTF8 udat_applyPattern udat_clone udat_close "
    "udat_getCalendar udat_toPattern udatpg_close udtitvfmt_close udtitvfmt_closeResult "
    "udtitvfmt_formatCalendarToResult udtitvfmt_formatToResult udtitvfmt_resultAsValue uenum_close "
    "uenum_count uenum_next uenum_unext ufieldpositer_close ufieldpositer_next ufmtval_getString "
    "ufmtval_nextPosition uldn_close ulistfmt_close ulistfmt_closeResult ulistfmt_format "
    "ulistfmt_formatStringsToResult ulistfmt_resultAsValue umask ungetc unorm2_isNormalized "
    "unorm2_normalize unum_clone unum_close unum_formatDoubleForFields unum_setAttribute unumf_close "
    "unumf_closeResult unumf_formatDecimal unumf_formatDouble unumf_resultGetAllFieldPositions "
    "unumf_resultToString unumrf_close unumrf_closeResult unumrf_formatDecimalRange "
    "unumrf_formatDoubleRange unumrf_resultAsValue unumsys_close uplrules_close ureldatefmt_close "
    "ureldatefmt_closeResult ureldatefmt_format ureldatefmt_formatNumeric "
    "ureldatefmt_formatNumericToResult ureldatefmt_formatToResult ureldatefmt_resultAsValue ures_close "
    "ures_getStringByKey usleep utext_close utext_setup vsnprintf vsscanf wcrtomb wcschr wcslen wmemchr "
    "wmemmove ";
/** Whether we know what each function that the program imports does. The runtime has the names of the others. */
bool knows_imports(const std::vector<Import> &imports, const Runtime &runtime) {
  const std::string_view theirs(reinterpret_cast<const char *>(runtime.image.data()), runtime.image.size());
  const std::string harmless = " " + std::string(kHarmless);
  return std::all_of(imports.begin(), imports.end(), [&](const Import &import) {
    const std::string name = import.name.substr(1);
    return harmless.find(" " + name + " ") != std::string::npos ||
           theirs.find('\0' + name + '\0') != std::string_view::npos;
  });
}
/** Tells the runtime where things are in the program. */
void fill_header(std::span<const unsigned char> file, const Layout &layout, Runtime &runtime) {
  const std::uint64_t address = layout.segments.back().command.vmaddr; // where the runtime goes
  const auto distance = static_cast<std::int64_t>(find_segment(layout, "__TEXT").command.vmaddr - address);
  auto header = read_at<RuntimeHeader>(runtime.image, runtime.header);
  header.program = distance;
  header.main = distance + static_cast<std::int64_t>(read_at<entry_point_command>(file, layout.main_command).entryoff);
  header.find = static_cast<std::int64_t>(find_function(file, layout) - address);
  header.known = knows_imports(read_imports(file, layout), runtime) ? 1 : 0;
  header.operators = (layout.header.flags & MH_WEAK_DEFINES) != 0 ? 1 : 0; // the runtime does what that is for
  write_at(runtime.image, runtime.header, header);
}
/** Those of the program, with ours, which start at our main function. */
std::vector<Bytes> change_commands(std::span<const unsigned char> file, const Layout &layout, const Runtime &runtime) {
  segment_command_64 last = layout.segments.back().command;
  std::vector<Bytes> ours = make_commands(runtime, last.vmaddr, last.fileoff);
  auto main = read_at<entry_point_command>(file, layout.main_command);
  main.entryoff = last.vmaddr - find_segment(layout, "__TEXT").command.vmaddr + runtime.main;
  last.vmaddr += runtime.memory_size;
  last.fileoff += runtime.image.size();
  std::vector<Bytes> commands;
  for (const Command &command : layout.commands) {
    const auto from = file.begin() + static_cast<std::ptrdiff_t>(command.offset);
    Bytes copy(from, from + command.head.cmdsize);
    move_offsets(copy, runtime.image.size());
    if (command.offset == layout.main_command) write_at(copy, 0, main);
    if (command.offset == layout.segments.back().offset) {
      write_at(copy, 0, last);
      std::move(ours.begin(), ours.end(), std::back_inserter(commands));
    }
    commands.push_back(std::move(copy));
  }
  return commands;
}

} // namespace

Bytes patch_macho(std::span<const unsigned char> file) {
  const Layout layout = read_layout(file);
  check(file, layout);
  Runtime runtime = read_runtime();
  fill_header(file, layout, runtime);
  std::vector<Bytes> commands = change_commands(file, layout, runtime);
  make_room(commands, layout.first_content - sizeof(mach_header_64));

  const auto end = file.begin() + static_cast<std::ptrdiff_t>(layout.segments.back().command.fileoff);
  Bytes result(file.begin(), end);
  result.insert(result.end(), runtime.image.begin(), runtime.image.end());
  result.insert(result.end(), end, file.end());
  mach_header_64 head = layout.header;
  head.flags &= ~static_cast<std::uint32_t>(MH_WEAK_DEFINES);
  head.ncmds = static_cast<std::uint32_t>(commands.size());
  head.sizeofcmds = static_cast<std::uint32_t>(size_of(commands));
  write_at(result, 0, head);
  auto place = result.begin() + sizeof head;
  std::fill(place, result.begin() + static_cast<std::ptrdiff_t>(layout.commands_end), std::uint8_t{0});
  for (const Bytes &command : commands) place = std::copy(command.begin(), command.end(), place);
  return result;
}

void sign(const std::filesystem::path &program, std::span<const unsigned char> original) {
  const std::string identifier = read_identifier(original);
  std::vector<std::string> arguments{"/usr/bin/codesign",
                                     "--force",
                                     "--sign",
                                     "-",
                                     "--identifier",
                                     identifier,
                                     "--preserve-metadata=entitlements,flags,runtime",
                                     program.string()};
  std::vector<char *> pointers;
  pointers.reserve(arguments.size() + 1);
  for (std::string &argument : arguments) pointers.push_back(argument.data());
  pointers.push_back(nullptr);
  char *no_environment = nullptr;
  posix_spawn_file_actions_t files{};
  posix_spawn_file_actions_init(&files);
  posix_spawn_file_actions_addopen(&files, 2, "/dev/null", 1, 0); // it says that it replaces the old signature
  pid_t id = 0;
  int status = -1;
  const int error = posix_spawn(&id, pointers[0], &files, nullptr, pointers.data(), &no_environment);
  posix_spawn_file_actions_destroy(&files);
  if (error != 0 || waitpid(id, &status, 0) != id || status != 0) throw std::runtime_error("can't sign the result");
}
