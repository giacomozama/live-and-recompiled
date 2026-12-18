#pragma once
// The kit's one big file (tools/package.cmake): a tar in an .xz stream, unpacked as it is decompressed (XZ Embedded).
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>

// Unpacks the files of the archive at data. dest says where each goes by its name in the archive ('/' separated); an
// empty path leaves it out. step is told how much of the input is read, 0 to 1, and ends the unpacking when it returns
// false. false with error set when the archive is damaged or a file can't be written, and with error empty when step
// ended it
bool UnpackTarXz(const uint8_t* data, size_t size,
                 const std::function<std::filesystem::path(const std::string& name)>& dest,
                 const std::function<bool(double fraction)>& step, std::string& error);
