#include "elf.hpp"

#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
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
    write_file(arguments[1], patch_elf(read_file(arguments[0])), std::filesystem::status(arguments[0]).permissions());
  } catch (const std::exception &error) {
    std::cerr << "error: " << arguments[0] << ": " << error.what() << '\n';
    return 1;
  }
  return 0;
}
