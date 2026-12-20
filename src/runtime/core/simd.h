#pragma once
// The CPU's vector instructions past what the build assumes, asked at run time. The build is for x86-64-v2 (SSE4.2), so
// that one executable runs on every PC the port supports; the loops here that go over many bytes a frame (the state
// and constants compared a draw, a draw's indices, the copies into the upload ring, fills) have an AVX-512 body beside
// the SSE one, compiled for its instructions alone (the target attribute) and picked at run time, each only from the
// size it was measured faster at (a Ryzen 9950X3D, cache hot): comparing 2 to 3 times, a draw's indices 2.4 times,
// copies and fills of a few hundred bytes to a few thousand 1.6 times. Small copies stay the C library's, where the
// masks' cost and the call's were more than 64 bytes at once gain. A CPU without AVX-512 runs what it ran before.
//
// XBE_SIMD=sse|avx2|avx512 holds the level down (never up): to measure one against another, or to rule one out.
#include <cstddef>
#include <cstdint>
#include <cstring>

#if defined(__x86_64__) || defined(_M_X64)
#define XBE_SIMD_X86 1
#include <immintrin.h>
#ifdef _WIN32
extern "C" __declspec(dllimport) unsigned long __stdcall GetEnvironmentVariableA(const char*, char*, unsigned long);
#else
#include <cstdlib>
#endif
#else
#define XBE_SIMD_X86 0
#endif

namespace simd {

enum Level : int { kUnknown = 0, kSse = 1, kAvx2 = 2, kAvx512 = 3 };

#if XBE_SIMD_X86
#define XBE_TARGET_AVX2 __attribute__((target("avx2,bmi,bmi2,lzcnt")))
// evex512: clang 18 to 21 want the 512 bit registers named apart from the instructions; clang 22 (Zig 0.17) dropped the
// feature, and an attribute naming it is ignored whole
#if defined(__clang__) && __clang_major__ >= 18 && __clang_major__ < 22
#define XBE_TARGET_AVX512 __attribute__((target("avx512f,avx512bw,avx512vl,avx512dq,evex512,avx2,bmi,bmi2,lzcnt")))
#else
#define XBE_TARGET_AVX512 __attribute__((target("avx512f,avx512bw,avx512vl,avx512dq,avx2,bmi,bmi2,lzcnt")))
#endif

namespace detail {
inline void Cpuid(uint32_t leaf, uint32_t sub, uint32_t r[4]) {
    __asm__("cpuid" : "=a"(r[0]), "=b"(r[1]), "=c"(r[2]), "=d"(r[3]) : "a"(leaf), "c"(sub));
}
inline uint64_t Xcr0() {
    uint32_t a, d;
    __asm__("xgetbv" : "=a"(a), "=d"(d) : "c"(0));
    return uint64_t(d) << 32 | a;
}
// Called from memcpy itself, before anything is set up: no library calls but the system's own
inline Level Detect() {
    uint32_t r[4];
    Cpuid(0, 0, r);
    const uint32_t most = r[0];
    Cpuid(1, 0, r);
    const bool osxsave = r[2] >> 27 & 1, avx = r[2] >> 28 & 1;
    Level level = kSse;
    if (most >= 7 && osxsave && avx) {
        const uint64_t x = Xcr0();
        Cpuid(7, 0, r);
        const bool ymm = (x & 0x6) == 0x6, zmm = (x & 0xE6) == 0xE6;  // the system saves the registers' upper parts
        const bool avx2 = r[1] >> 5 & 1, bmi1 = r[1] >> 3 & 1, bmi2 = r[1] >> 8 & 1;
        const bool f = r[1] >> 16 & 1, dq = r[1] >> 17 & 1, bw = r[1] >> 30 & 1, vl = r[1] >> 31 & 1;
        // VBMI2 came with the first cores that run 512 bit vectors at full clock (Ice Lake, Zen 4); the ones before
        // (Skylake-X) slow every core down for them, more than these loops gain: AVX2 there
        const bool vbmi2 = r[2] >> 6 & 1;
        if (ymm && avx2 && bmi1 && bmi2) level = kAvx2;
        if (level == kAvx2 && zmm && f && dq && bw && vl && vbmi2) level = kAvx512;
    }
    char v[16] = {};
#ifdef _WIN32
    const unsigned long n = GetEnvironmentVariableA("XBE_SIMD", v, sizeof(v));
    if (n == 0 || n >= sizeof(v)) v[0] = 0;
#else
    if (const char* e = std::getenv("XBE_SIMD")) {
        size_t i = 0;
        for (; e[i] && i + 1 < sizeof(v); i++) v[i] = e[i];
        v[i] = 0;
    }
#endif
    if (v[0] == 's' && level > kSse) level = kSse;
    if (v[0] == 'a' && v[3] == '2' && level > kAvx2) level = kAvx2;
    return level;
}
inline int g_level = kUnknown;  // written with the one value whichever thread gets there first
}  // namespace detail

inline Level Get() {
    int l = detail::g_level;
    if (__builtin_expect(l == kUnknown, 0)) detail::g_level = l = detail::Detect();
    return Level(l);
}

inline const char* Name(Level l) { return l == kAvx512 ? "AVX-512" : l == kAvx2 ? "AVX2" : "SSE4.2"; }

namespace detail {

inline bool EqualSse(const uint8_t* a, const uint8_t* b, size_t n) {
    size_t i = 0;
    __m128i diff = _mm_setzero_si128();
    for (; i + 16 <= n; i += 16)
        diff = _mm_or_si128(diff, _mm_xor_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(a + i)),
                                                _mm_loadu_si128(reinterpret_cast<const __m128i*>(b + i))));
    if (!_mm_testz_si128(diff, diff)) return false;
    for (; i < n; i++)
        if (a[i] != b[i]) return false;
    return true;
}

// 64 bytes a step, and what is left in one more through a mask: a load under a mask reads nothing past it
XBE_TARGET_AVX512 inline bool EqualAvx512(const uint8_t* a, const uint8_t* b, size_t n) {
    size_t i = 0;
    for (; i + 64 <= n; i += 64)
        if (_mm512_cmpneq_epu8_mask(_mm512_loadu_si512(a + i), _mm512_loadu_si512(b + i))) return false;
    if (i == n) return true;
    const __mmask64 k = _bzhi_u64(~0ull, uint32_t(n - i));
    return !_mm512_mask_cmpneq_epu8_mask(k, _mm512_maskz_loadu_epi8(k, a + i), _mm512_maskz_loadu_epi8(k, b + i));
}

constexpr size_t kCopyFrom = 256;  // Copy's 64 byte steps from this many bytes

// n >= 128. The destination's steps are on its cache lines; the first and last 64 bytes, read before anything is
// written, are stored last, over whatever of them the steps wrote
XBE_TARGET_AVX512 inline void CopyAvx512(uint8_t* d, const uint8_t* s, size_t n) {
    const __m512i first = _mm512_loadu_si512(s), last = _mm512_loadu_si512(s + n - 64);
    size_t i = 64 - (reinterpret_cast<uintptr_t>(d) & 63);
    for (; i + 256 < n; i += 256) {
        const __m512i a = _mm512_loadu_si512(s + i), b = _mm512_loadu_si512(s + i + 64);
        const __m512i c = _mm512_loadu_si512(s + i + 128), e = _mm512_loadu_si512(s + i + 192);
        _mm512_store_si512(d + i, a);
        _mm512_store_si512(d + i + 64, b);
        _mm512_store_si512(d + i + 128, c);
        _mm512_store_si512(d + i + 192, e);
    }
    for (; i + 64 < n; i += 64) _mm512_store_si512(d + i, _mm512_loadu_si512(s + i));
    _mm512_storeu_si512(d + n - 64, last);
    _mm512_storeu_si512(d, first);
}

// the plain loop: the compiler's own vectors for the build's SSE4.2 were faster than minpos by hand
inline void MinMaxU16Sse(const uint8_t* p, size_t count, uint16_t& lo, uint16_t& hi) {
    uint16_t l = lo, h = hi;
    for (size_t i = 0; i < count; i++) {
        uint16_t v;
        std::memcpy(&v, p + i * 2, 2);
        l = v < l ? v : l;
        h = v > h ? v : h;
    }
    lo = l;
    hi = h;
}

XBE_TARGET_AVX2 inline void MinMaxU16Avx2(const uint8_t* p, size_t count, uint16_t& lo, uint16_t& hi) {
    size_t i = 0;
    if (count >= 16) {
        __m256i l = _mm256_set1_epi16(-1), h = _mm256_setzero_si256();
        for (; i + 16 <= count; i += 16) {
            const __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p + i * 2));
            l = _mm256_min_epu16(l, v);
            h = _mm256_max_epu16(h, v);
        }
        const __m128i l1 = _mm_min_epu16(_mm256_castsi256_si128(l), _mm256_extracti128_si256(l, 1));
        const __m128i h1 = _mm_max_epu16(_mm256_castsi256_si128(h), _mm256_extracti128_si256(h, 1));
        lo = uint16_t(_mm_extract_epi16(_mm_minpos_epu16(l1), 0));
        hi = uint16_t(~_mm_extract_epi16(_mm_minpos_epu16(_mm_xor_si128(h1, _mm_set1_epi16(-1))), 0));
    }
    for (; i < count; i++) {
        uint16_t v;
        std::memcpy(&v, p + i * 2, 2);
        if (v < lo) lo = v;
        if (v > hi) hi = v;
    }
}

// 32 indices a step, the rest under a mask: the masked-off ones stay what leaves the least and the most alone
XBE_TARGET_AVX512 inline void MinMaxU16Avx512(const uint8_t* p, size_t count, uint16_t& lo, uint16_t& hi) {
    __m512i l = _mm512_set1_epi16(-1), h = _mm512_setzero_si512();
    size_t i = 0;
    for (; i + 32 <= count; i += 32) {
        const __m512i v = _mm512_loadu_si512(p + i * 2);
        l = _mm512_min_epu16(l, v);
        h = _mm512_max_epu16(h, v);
    }
    if (i < count) {
        const __mmask32 k = _bzhi_u32(~0u, uint32_t(count - i));
        const __m512i v = _mm512_maskz_loadu_epi16(k, p + i * 2);
        l = _mm512_mask_min_epu16(l, k, l, v);
        h = _mm512_mask_max_epu16(h, k, h, v);
    }
    const __m256i l2 = _mm256_min_epu16(_mm512_castsi512_si256(l), _mm512_extracti64x4_epi64(l, 1));
    const __m256i h2 = _mm256_max_epu16(_mm512_castsi512_si256(h), _mm512_extracti64x4_epi64(h, 1));
    const __m128i l1 = _mm_min_epu16(_mm256_castsi256_si128(l2), _mm256_extracti128_si256(l2, 1));
    const __m128i h1 = _mm_max_epu16(_mm256_castsi256_si128(h2), _mm256_extracti128_si256(h2, 1));
    lo = uint16_t(_mm_extract_epi16(_mm_minpos_epu16(l1), 0));
    hi = uint16_t(~_mm_extract_epi16(_mm_minpos_epu16(_mm_xor_si128(h1, _mm_set1_epi16(-1))), 0));
}

}  // namespace detail

// a and b hold the same n bytes
inline bool Equal(const void* a, const void* b, size_t n) {
    const auto* x = static_cast<const uint8_t*>(a);
    const auto* y = static_cast<const uint8_t*>(b);
    return Get() == kAvx512 ? detail::EqualAvx512(x, y, n) : detail::EqualSse(x, y, n);
}

// n bytes from src to dest, which don't overlap: memcpy, 64 bytes a step where the CPU has them and the copy is long
// enough to gain by it
inline void Copy(void* dest, const void* src, size_t n) {
    if (n >= detail::kCopyFrom && Get() == kAvx512) detail::CopyAvx512(static_cast<uint8_t*>(dest), static_cast<const uint8_t*>(src), n);
    else std::memcpy(dest, src, n);
}

// the least and the most of count 16 bit values at p (unaligned), lo and hi starting as the caller set them (0xFFFF and
// 0 for the values' own)
inline void MinMaxU16(const uint8_t* p, size_t count, uint16_t& lo, uint16_t& hi) {
    uint16_t l = 0xFFFF, h = 0;
    // a few indices are done before the wider registers' halves are folded together
    const Level level = count >= 96 ? Get() : kSse;
    if (level == kAvx512) detail::MinMaxU16Avx512(p, count, l, h);
    else if (level == kAvx2 && count >= 1024) detail::MinMaxU16Avx2(p, count, l, h);
    else detail::MinMaxU16Sse(p, count, l, h);
    if (l < lo) lo = l;
    if (h > hi) hi = h;
}

#else  // not x86-64: the compiler's own vectors

inline Level Get() { return kSse; }
inline const char* Name(Level) { return "NEON"; }
inline bool Equal(const void* a, const void* b, size_t n) { return !std::memcmp(a, b, n); }
inline void Copy(void* dest, const void* src, size_t n) { std::memcpy(dest, src, n); }
inline void MinMaxU16(const uint8_t* p, size_t count, uint16_t& lo, uint16_t& hi) {
    for (size_t i = 0; i < count; i++) {
        uint16_t v;
        std::memcpy(&v, p + i * 2, 2);
        if (v < lo) lo = v;
        if (v > hi) hi = v;
    }
}

#endif

}  // namespace simd
