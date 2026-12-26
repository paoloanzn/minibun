#ifdef __APPLE__
#include "macho.hpp"
#else
#include "elf.hpp"
#endif

#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>

namespace {

Bytes read_file(const std::filesystem::path &path) {
  std::ifstream in(path, std::ios::binary);
  if (!in) throw std::runtime_error("can't open it");
  Bytes bytes(std::filesystem::file_size(path));
  if (!in.read(reinterpret_cast<char *>(bytes.data()), static_cast<std::streamsize>(bytes.size())))
    throw std::runtime_error("can't read it");
  return bytes;
}
/** Through a temporary file, so that a program being overwritten is never half written, and may be running. */
void write_file(const std::filesystem::path &path, const Bytes &bytes, std::filesystem::perms permissions,
                const std::function<void(const std::filesystem::path &)> &finish) {
  std::filesystem::path temporary = path;
  temporary += ".tmp";
  try {
    std::ofstream out(temporary, std::ios::binary);
    out.write(reinterpret_cast<const char *>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    out.close();
    if (!out) throw std::runtime_error("can't write " + path.string());
    std::filesystem::permissions(temporary, permissions);
    finish(temporary);
    std::filesystem::rename(temporary, path);
  } catch (...) {
    std::error_code ignored;
    std::filesystem::remove(temporary, ignored);
    throw;
  }
}
void patch(const std::filesystem::path &input, const std::filesystem::path &output) {
  const Bytes file = read_file(input);
#ifdef __APPLE__
  const Bytes patched = patch_macho(file);
  const auto finish = [&](const std::filesystem::path &path) { sign(path, file); };
#else
  const Bytes patched = patch_elf(file);
  const auto finish = [](const std::filesystem::path &) {};
#endif
  write_file(output, patched, std::filesystem::status(input).permissions(), finish);
}

} // namespace

int main(int argc, char **argv) {
  try {
    const std::vector<std::string> arguments(argv + 1, argv + argc);
    if (arguments.size() != 2) {
      std::cerr << "usage: minibun <compiled Bun executable> <output>\n"
                   "The result uses far less memory. Run it with MINIBUN=0 in the environment to turn that off.\n";
      return 2;
    }
    patch(arguments[0], arguments[1]);
  } catch (const std::exception &error) {
    std::cerr << "error: " << argv[1] << ": " << error.what() << '\n';
    return 1;
  }
  return 0;
}
