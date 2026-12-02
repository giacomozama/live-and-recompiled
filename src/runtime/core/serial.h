#pragma once
#include <cstdint>
#include <cstring>
#include <deque>
#include <map>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

// A byte stream for save states (app/savestate.cpp): plain values as their bytes, containers as a count and their
// elements. Each part of a state opens with a four-letter tag (Writer::Tag, Reader::Tag), so a state written by a
// build whose parts differ is refused where they first part ways instead of read as garbage. A Reader that ran past
// its end or met a wrong tag fails from there on (ok() false) and reads zeros.
namespace serial {

class Writer {
public:
    std::vector<uint8_t> bytes;

    void Raw(const void* p, size_t n) {
        const auto* b = static_cast<const uint8_t*>(p);
        bytes.insert(bytes.end(), b, b + n);
    }
    template <typename T>
    void Pod(const T& v) {
        static_assert(std::is_trivially_copyable_v<T>, "Pod: a plain value");
        Raw(&v, sizeof(T));
    }
    void Tag(const char (&t)[5]) { Raw(t, 4); }
    void Str(const std::string& s) {
        Pod(uint32_t(s.size()));
        Raw(s.data(), s.size());
    }
    template <typename T>
    void Vec(const std::vector<T>& v) {
        Pod(uint32_t(v.size()));
        if (!v.empty()) Raw(v.data(), v.size() * sizeof(T));
    }
    template <typename K, typename V>
    void Map(const std::map<K, V>& m) {
        Pod(uint32_t(m.size()));
        for (auto& [k, v] : m) Pod(k), Pod(v);
    }
};

class Reader {
public:
    Reader(const uint8_t* p, size_t n) : p_(p), end_(p + n) {}

    bool ok() const { return ok_; }
    // why it failed, for the log
    const std::string& error() const { return error_; }
    void Fail(const std::string& why) {
        if (ok_) error_ = why;
        ok_ = false;
    }
    bool Raw(void* out, size_t n) {
        if (!ok_ || size_t(end_ - p_) < n) {
            Fail("the state ends early");
            std::memset(out, 0, n);
            return false;
        }
        std::memcpy(out, p_, n);
        p_ += n;
        return true;
    }
    const uint8_t* Take(size_t n) {  // n bytes in place, null past the end
        if (!ok_ || size_t(end_ - p_) < n) {
            Fail("the state ends early");
            return nullptr;
        }
        const uint8_t* at = p_;
        p_ += n;
        return at;
    }
    template <typename T>
    T Pod() {
        static_assert(std::is_trivially_copyable_v<T>, "Pod: a plain value");
        T v;
        Raw(&v, sizeof(T));
        return v;
    }
    template <typename T>
    void Pod(T& v) {  // in place, C arrays too
        static_assert(std::is_trivially_copyable_v<T>, "Pod: a plain value");
        Raw(&v, sizeof(T));
    }
    bool Tag(const char (&t)[5]) {
        char got[4];
        if (!Raw(got, 4)) return false;
        if (std::memcmp(got, t, 4)) Fail(std::string("expected part ") + t + ", found another");
        return ok_;
    }
    std::string Str() {
        uint32_t n = Pod<uint32_t>();
        const uint8_t* at = Take(n);
        return at ? std::string(reinterpret_cast<const char*>(at), n) : std::string();
    }
    template <typename T>
    void Vec(std::vector<T>& v) {
        uint32_t n = Pod<uint32_t>();
        const uint8_t* at = Take(size_t(n) * sizeof(T));
        v.resize(at ? n : 0);
        if (at && n) std::memcpy(v.data(), at, size_t(n) * sizeof(T));
    }
    template <typename K, typename V>
    void Map(std::map<K, V>& m) {
        m.clear();
        uint32_t n = Pod<uint32_t>();
        for (uint32_t i = 0; i < n && ok_; i++) {
            K k = Pod<K>();
            m[k] = Pod<V>();
        }
    }

private:
    const uint8_t* p_;
    const uint8_t* end_;
    bool ok_ = true;
    std::string error_;
};

}  // namespace serial
