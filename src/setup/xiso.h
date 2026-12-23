#pragma once
// A folder of the game's files as an Xbox disc image (xiso, xiso.cpp): the file the Quest app reads the game from
// (kernel::Disc reads it where it lies, as an .iso of the disc).
#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>

namespace setup {

// dir's files and folders into the image out (written whole, removed again on failure). progress(done, total) counts
// bytes of the files. False with the reason.
bool WriteXiso(const std::filesystem::path& dir, const std::filesystem::path& out,
               const std::function<void(uint64_t, uint64_t)>& progress, std::string& error);

}  // namespace setup
