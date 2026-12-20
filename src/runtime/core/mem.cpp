// memset and memcmp for Windows builds. Zig's compiler_rt brings both (weak, so these replace them) and both go a byte
// at a time: with them the render thread spent a quarter of its time clearing and comparing structs. The rest of the
// C library's are the system's or vectorized already. 16 bytes at a time with SSE2, 64 with AVX-512 where the CPU has
// it (core/simd.h) from the sizes it is the faster at, rep stosb for long fills; no_builtin keeps clang from making
// the loops calls to the functions they are.
#ifdef _WIN32
#include <emmintrin.h>
#include <intrin.h>

#include <cstddef>
#include <cstdint>

#include "core/simd.h"

namespace {

// n > 64
__attribute__((no_builtin)) XBE_TARGET_AVX512 void FillAvx512(uint8_t* d, uint8_t c, size_t n) {
    const __m512i v = _mm512_set1_epi8(char(c));
    for (size_t i = 0; i + 64 < n; i += 64) _mm512_storeu_si512(d + i, v);
    _mm512_storeu_si512(d + n - 64, v);  // over the block before it, not a byte at a time
}

// what is left past the last 64 bytes in one more step, under a mask: a load under a mask reads nothing past it
__attribute__((no_builtin)) XBE_TARGET_AVX512 int CompareAvx512(const uint8_t* a, const uint8_t* b, size_t n) {
    size_t i = 0;
    uint64_t diff = 0;
    for (; i + 64 <= n && !diff; i += 64) diff = _mm512_cmpneq_epu8_mask(_mm512_loadu_si512(a + i), _mm512_loadu_si512(b + i));
    if (diff) i -= 64;
    else if (i < n) {
        const __mmask64 m = _bzhi_u64(~0ull, uint32_t(n - i));
        diff = _mm512_mask_cmpneq_epu8_mask(m, _mm512_maskz_loadu_epi8(m, a + i), _mm512_maskz_loadu_epi8(m, b + i));
    }
    if (!diff) return 0;
    const size_t k = i + size_t(__builtin_ctzll(diff));
    return int(a[k]) - int(b[k]);
}

constexpr size_t kFillFrom = 128, kCompareFrom = 64;  // AVX-512's from these sizes

}  // namespace

extern "C" {

__attribute__((no_builtin)) void* memset(void* dest, int c, size_t n) {
    auto* d = static_cast<uint8_t*>(dest);
    if (n >= 2048) {
        __stosb(d, uint8_t(c), n);  // the CPU's fast string fill (ERMSB) beats any loop this long
        return dest;
    }
    if (n >= kFillFrom && simd::Get() == simd::kAvx512) {
        FillAvx512(d, uint8_t(c), n);
        return dest;
    }
    if (n >= 16) {
        __m128i v = _mm_set1_epi8(char(c));
        // the last block overlaps the one before it rather than finishing a byte at a time
        for (size_t i = 0; i + 16 < n; i += 16) _mm_storeu_si128(reinterpret_cast<__m128i*>(d + i), v);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(d + n - 16), v);
        return dest;
    }
    if (n >= 4) {
        uint32_t w = uint8_t(c) * 0x01010101u;
        if (n >= 8) {
            uint64_t q = uint64_t(w) << 32 | w;
            __builtin_memcpy_inline(d, &q, 8);
            __builtin_memcpy_inline(d + n - 8, &q, 8);
        } else {
            __builtin_memcpy_inline(d, &w, 4);
            __builtin_memcpy_inline(d + n - 4, &w, 4);
        }
        return dest;
    }
    for (size_t i = 0; i < n; i++) d[i] = uint8_t(c);
    return dest;
}

__attribute__((no_builtin)) int memcmp(const void* left, const void* right, size_t n) {
    auto* a = static_cast<const uint8_t*>(left);
    auto* b = static_cast<const uint8_t*>(right);
    if (n >= kCompareFrom && simd::Get() == simd::kAvx512) return CompareAvx512(a, b, n);
    size_t i = 0;
    for (; i + 16 <= n; i += 16) {
        __m128i x = _mm_loadu_si128(reinterpret_cast<const __m128i*>(a + i));
        __m128i y = _mm_loadu_si128(reinterpret_cast<const __m128i*>(b + i));
        unsigned diff = unsigned(_mm_movemask_epi8(_mm_cmpeq_epi8(x, y))) ^ 0xFFFFu;
        if (diff) {
            size_t k = i + size_t(__builtin_ctz(diff));
            return int(a[k]) - int(b[k]);
        }
    }
    for (; i < n; i++)
        if (a[i] != b[i]) return int(a[i]) - int(b[i]);
    return 0;
}

}  // extern "C"
#endif
