#pragma once
// The APK (apk.cpp): the release's base APK, which has the app and no native code, with the player's libmain.so put
// in, signed with APK Signature Scheme v2.
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace apk {

// the signing key: a P-256 key and its certificate. Android installs a new build over the old one only when both are
// signed by the same key, so every builder starts from the same default one.
struct Key {
    uint8_t priv[32] = {};
    uint8_t pub[64] = {};  // x and y
    std::string cert;      // the certificate, DER
};
// reads the key at path; when there is no file and make is set, writes the default key there first. false with error
// when neither works
bool LoadKey(const std::filesystem::path& path, bool make, Key& key, std::string& error);

// a file to add to the APK as it is, stored (the text font and its licence)
struct Extra {
    std::string name;
    std::vector<uint8_t> data;
};

// base with lib/arm64-v8a/libmain.so from so (stored, on a 16 KiB boundary, as Android maps it from the APK), every
// stored entry 4-byte aligned, and the extras added the same way, written to out and signed with key, or left
// unsigned when there is none
bool Build(const std::filesystem::path& base, const std::filesystem::path& so, const std::filesystem::path& out,
           const Key* key, const std::vector<Extra>& extras, std::string& error);

// SHA-256 of a file's contents, hex; empty when it cannot be read
std::string Sha256File(const std::filesystem::path& p);

}  // namespace apk
