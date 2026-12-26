// Adds the runtime to a compiled Bun executable: appends it as one more loadable segment, which it makes the entry
// point. Nothing else in the file changes.
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <elf.h>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

// The runtime, which CMakeLists.txt builds first
__asm__(".pushsection .rodata\n"
        "runtime_image: .incbin \"" RUNTIME_IMAGE "\"\n"
        "runtime_image_end: .popsection\n");
extern "C" {
extern const unsigned char runtime_image[];
extern const unsigned char runtime_image_end[];
}

namespace {

using Bytes = std::vector<unsigned char>;

constexpr std::string_view kMagic = "minibun1";
// Up to version 1.2, Bun appends the program to its own executable: after it comes this, and the total file size.
constexpr std::string_view kTrailer = "\n---- Bun! ----\n";
constexpr std::uint64_t kPage = 4096;
constexpr std::uint64_t kStateSize = 0x20000;     // STATE_SIZE in runtime.c
constexpr std::uint64_t kDistance = 16ULL << 20U; // from the program's own memory, which can grow a little
constexpr std::size_t kHeaderOffset = 16;         // of the header in the runtime image: magic, address, entry point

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
bool contains_at(std::span<const unsigned char> bytes, std::uint64_t offset, std::string_view text) {
  return offset <= bytes.size() && bytes.size() - offset >= text.size() &&
         std::memcmp(bytes.data() + offset, text.data(), text.size()) == 0;
}

/** Where things are in the original executable. */
struct Layout {
  Elf64_Ehdr header{};
  std::vector<Elf64_Phdr> segments;
  std::uint64_t memory_end = 0; // of the last segment
  std::uint64_t elf_end = 0;    // the file may go on after it
  bool has_bun_section = false;
  bool has_trailer = false;
};

void read_sections(std::span<const unsigned char> file, Layout &layout) {
  const Elf64_Ehdr &header = layout.header;
  const auto names = read_at<Elf64_Shdr>(file, header.e_shoff + std::uint64_t{header.e_shstrndx} * sizeof(Elf64_Shdr));
  layout.elf_end = header.e_shoff + std::uint64_t{header.e_shnum} * sizeof(Elf64_Shdr);
  for (std::uint64_t i = 0; i < header.e_shnum; i++) {
    const auto section = read_at<Elf64_Shdr>(file, header.e_shoff + i * sizeof(Elf64_Shdr));
    if (section.sh_type != SHT_NOBITS) layout.elf_end = std::max(layout.elf_end, section.sh_offset + section.sh_size);
    if (contains_at(file, names.sh_offset + section.sh_name, std::string_view(".bun\0", 5)))
      layout.has_bun_section = true;
  }
}

void read_segments(std::span<const unsigned char> file, Layout &layout) {
  for (std::uint64_t i = 0; i < layout.header.e_phnum; i++) {
    const auto segment = read_at<Elf64_Phdr>(file, layout.header.e_phoff + i * sizeof(Elf64_Phdr));
    layout.segments.push_back(segment);
    if (segment.p_type != PT_LOAD) continue;
    layout.memory_end = std::max(layout.memory_end, segment.p_vaddr + segment.p_memsz);
    if (contains_at(file, segment.p_offset + kHeaderOffset, kMagic)) throw std::runtime_error("already patched");
  }
}

Layout read_layout(std::span<const unsigned char> file) {
  if (!contains_at(file, 0, ELFMAG) || file.size() < sizeof(Elf64_Ehdr))
    throw std::runtime_error("not a Linux executable");
  Layout layout;
  layout.header = read_at<Elf64_Ehdr>(file, 0);
  if (layout.header.e_ident[EI_CLASS] != ELFCLASS64 || layout.header.e_machine != EM_X86_64)
    throw std::runtime_error("only x64 executables are supported");
  read_segments(file, layout);
  read_sections(file, layout);
  const std::uint64_t end = file.size() - sizeof(std::uint64_t);
  layout.has_trailer = end > kTrailer.size() && contains_at(file, end - kTrailer.size(), kTrailer);
  if (!layout.has_bun_section && !layout.has_trailer) throw std::runtime_error("not a compiled Bun executable");
  return layout;
}

/** There is no room for another program header, so the least important one makes way: a note. */
void replace_note(std::vector<Elf64_Phdr> &segments, const Elf64_Phdr &added) {
  auto smallest = segments.end();
  for (auto it = segments.begin(); it != segments.end(); ++it) {
    if (it->p_type == PT_NOTE && (smallest == segments.end() || it->p_filesz < smallest->p_filesz)) smallest = it;
  }
  if (smallest == segments.end()) throw std::runtime_error("there is no program header to spare");
  segments.erase(smallest);
  // Loadable segments must stay sorted by address, and this one is the highest.
  const auto last =
      std::find_if(segments.rbegin(), segments.rend(), [](const Elf64_Phdr &s) { return s.p_type == PT_LOAD; });
  segments.insert(last.base(), added);
}

Bytes patch(std::span<const unsigned char> file) {
  Layout layout = read_layout(file);
  const std::uint64_t address = round_up(layout.memory_end + kDistance, kStateSize) + kStateSize;
  Bytes image(runtime_image, runtime_image_end);
  write_at(image, kHeaderOffset + 8, address);
  write_at(image, kHeaderOffset + 16, layout.header.e_entry);

  const std::uint64_t split = layout.has_trailer ? layout.elf_end : file.size();
  const std::uint64_t offset = round_up(split, kPage);
  Bytes result(file.begin(), file.begin() + static_cast<std::ptrdiff_t>(split));
  result.resize(offset);
  result.insert(result.end(), image.begin(), image.end());
  result.insert(result.end(), file.begin() + static_cast<std::ptrdiff_t>(split), file.end());
  if (layout.has_trailer) write_at(result, result.size() - sizeof(std::uint64_t), std::uint64_t{result.size()});

  replace_note(layout.segments, Elf64_Phdr{.p_type = PT_LOAD,
                                           .p_flags = PF_R | PF_X,
                                           .p_offset = offset,
                                           .p_vaddr = address,
                                           .p_paddr = address,
                                           .p_filesz = image.size(),
                                           .p_memsz = image.size(),
                                           .p_align = kPage});
  for (std::size_t i = 0; i < layout.segments.size(); i++)
    write_at(result, layout.header.e_phoff + i * sizeof(Elf64_Phdr), layout.segments[i]);
  layout.header.e_entry = address;
  write_at(result, 0, layout.header);
  return result;
}

Bytes read_file(const std::filesystem::path &path) {
  std::ifstream in(path, std::ios::binary);
  if (!in) throw std::runtime_error("can't open it");
  Bytes bytes(std::filesystem::file_size(path));
  if (!in.read(reinterpret_cast<char *>(bytes.data()), static_cast<std::streamsize>(bytes.size())))
    throw std::runtime_error("can't read it");
  return bytes;
}
/** Through a temporary file, so that a program being overwritten is never half written, and may be running. */
void write_file(const std::filesystem::path &path, const Bytes &bytes, std::filesystem::perms permissions) {
  std::filesystem::path temporary = path;
  temporary += ".tmp";
  std::ofstream out(temporary, std::ios::binary);
  out.write(reinterpret_cast<const char *>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
  out.close();
  if (!out) {
    std::filesystem::remove(temporary);
    throw std::runtime_error("can't write " + path.string());
  }
  std::filesystem::permissions(temporary, permissions);
  std::filesystem::rename(temporary, path);
}

} // namespace

int main(int argc, char **argv) {
  const std::vector<std::string> arguments(argv + 1, argv + argc);
  if (arguments.size() != 2) {
    std::cerr << "usage: minibun <compiled Bun executable> <output>\n"
                 "The result uses far less memory. Run it with MINIBUN=0 in the environment to turn that off.\n";
    return 2;
  }
  try {
    write_file(arguments[1], patch(read_file(arguments[0])), std::filesystem::status(arguments[0]).permissions());
  } catch (const std::exception &error) {
    std::cerr << "error: " << arguments[0] << ": " << error.what() << '\n';
    return 1;
  }
  return 0;
}
