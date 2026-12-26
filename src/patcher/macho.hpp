// Adds minibun to a Mac program.
#pragma once
#include <filesystem>
#include <span>
#include <vector>

using Bytes = std::vector<unsigned char>;

/** Returns the patched program. Throws std::runtime_error if that isn't possible. */
Bytes patch_macho(std::span<const unsigned char> file);
/** Macs only run signed programs, and a changed one has to be signed again. Keeps what the program is allowed to do,
 * and the identifier it had, which `original` contains. */
void sign(const std::filesystem::path &program, std::span<const unsigned char> original);
