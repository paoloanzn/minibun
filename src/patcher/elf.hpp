// Adds minibun to a Linux program.
#pragma once
#include <span>
#include <vector>

using Bytes = std::vector<unsigned char>;

/** Returns the patched program. Throws std::runtime_error if that isn't possible. */
Bytes patch_elf(std::span<const unsigned char> file);
