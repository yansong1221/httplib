#pragma once

/// \file
/// \brief 内部 SIMD 扫描 / 字节变换原语。
/// \details 仅 lib 内部使用，不进入公共头。由 CMake 选项 `HTTPLIB_ENABLED_SIMD`
///          （默认开启）控制：开启时 x86_64 使用 SSE2、ARM64 使用 NEON；关闭或
///          其他平台退化为标量实现。所有实现保持相同的字节级语义。短缓冲区由标量
///          快路径处理，避免 SIMD 初始化成本超过收益。

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>

#if defined(HTTPLIB_ENABLED_SIMD)
#if defined(__SSE2__) || defined(_M_X64) || (defined(_M_IX86_FP) && (_M_IX86_FP >= 2))
#define HTTPLIB_DETAIL_SIMD_SSE2 1
#include <emmintrin.h>
#elif defined(__aarch64__) || defined(_M_ARM64)
#define HTTPLIB_DETAIL_SIMD_NEON 1
#include <arm_neon.h>
#endif
#endif

namespace httplib::detail::simd
{
    namespace
    {
        inline std::size_t
        find_any_scalar(char const* data, std::size_t size, std::string_view chars, std::size_t from = 0) noexcept
        {
            for (std::size_t i = from; i < size; ++i)
            {
                for (char const c : chars)
                {
                    if (data[i] == c)
                    {
                        return i;
                    }
                }
            }
            return std::string_view::npos;
        }

        inline std::size_t
        count_byte_scalar(char const* data, std::size_t size, char value) noexcept
        {
            std::size_t count = 0;
            for (std::size_t i = 0; i < size; ++i)
            {
                count += data[i] == value;
            }
            return count;
        }

        inline unsigned char
        ascii_fold(unsigned char c) noexcept
        {
            return (c >= 'A' && c <= 'Z') ? static_cast<unsigned char>(c + ('a' - 'A')) : c;
        }

        inline bool
        iequals_ascii_scalar(std::string_view a, std::string_view b) noexcept
        {
            for (std::size_t i = 0; i < a.size(); ++i)
            {
                auto const ca = static_cast<unsigned char>(a[i]);
                auto const cb = static_cast<unsigned char>(b[i]);
                if (ca == cb)
                {
                    continue;
                }
                if (ascii_fold(ca) != ascii_fold(cb))
                {
                    return false;
                }
            }
            return true;
        }

        inline std::size_t
        find_non_ascii_scalar(char const* data, std::size_t size, std::size_t from = 0) noexcept
        {
            for (std::size_t i = from; i < size; ++i)
            {
                if ((static_cast<unsigned char>(data[i]) & 0x80) != 0)
                {
                    return i;
                }
            }
            return std::string_view::npos;
        }

#if defined(HTTPLIB_DETAIL_SIMD_SSE2)
        inline __m128i
        fold_ascii_sse2(__m128i v) noexcept
        {
            auto const upper
                = _mm_and_si128(_mm_cmpgt_epi8(v, _mm_set1_epi8(64)), _mm_cmpgt_epi8(_mm_set1_epi8(91), v));
            auto const lower = _mm_add_epi8(v, _mm_set1_epi8(32));
            return _mm_or_si128(_mm_and_si128(upper, lower), _mm_andnot_si128(upper, v));
        }
#elif defined(HTTPLIB_DETAIL_SIMD_NEON)
        inline std::uint8x16_t
        fold_ascii_neon(std::uint8x16_t v) noexcept
        {
            auto const upper = vandq_u8(vcgeq_u8(v, vdupq_n_u8('A')), vcleq_u8(v, vdupq_n_u8('Z')));
            auto const lower = vorrq_u8(v, vdupq_n_u8(0x20));
            return vbslq_u8(upper, lower, v);
        }
#endif
    } // namespace

    /// \brief 返回 \p s 中首个出现在 \p chars 里的字节下标，否则返回 \c npos。
    inline std::size_t
    find_any(std::string_view s, std::string_view chars) noexcept
    {
        if (s.empty() || chars.empty())
        {
            return std::string_view::npos;
        }
        auto const* const data = s.data();
        auto const size = s.size();
#if defined(HTTPLIB_DETAIL_SIMD_SSE2)
        if (size >= 16)
        {
            std::size_t i = 0;
            for (; i + 16 <= size; i += 16)
            {
                auto const v = _mm_loadu_si128(reinterpret_cast<__m128i const*>(data + i));
                auto eq = _mm_setzero_si128();
                for (char const c : chars)
                {
                    eq = _mm_or_si128(eq, _mm_cmpeq_epi8(v, _mm_set1_epi8(c)));
                }
                auto const mask = static_cast<unsigned>(_mm_movemask_epi8(eq));
                if (mask != 0)
                {
                    return i + static_cast<std::size_t>(std::countr_zero(mask));
                }
            }
            return find_any_scalar(data, size, chars, i);
        }
#elif defined(HTTPLIB_DETAIL_SIMD_NEON)
        if (size >= 16)
        {
            std::size_t i = 0;
            for (; i + 16 <= size; i += 16)
            {
                auto const v = vld1q_u8(reinterpret_cast<std::uint8_t const*>(data + i));
                auto eq = vdupq_n_u8(0);
                for (char const c : chars)
                {
                    eq = vorrq_u8(eq, vceqq_u8(v, vdupq_n_u8(static_cast<std::uint8_t>(c))));
                }
                auto const eq64 = vreinterpretq_u64_u8(eq);
                auto const lo = vgetq_lane_u64(eq64, 0);
                if (lo != 0)
                {
                    return i + static_cast<std::size_t>(std::countr_zero(lo) / 8);
                }
                auto const hi = vgetq_lane_u64(eq64, 1);
                if (hi != 0)
                {
                    return i + 8 + static_cast<std::size_t>(std::countr_zero(hi) / 8);
                }
            }
            return find_any_scalar(data, size, chars, i);
        }
#endif
        return find_any_scalar(data, size, chars);
    }

    /// \brief 统计 \p s 中等于 \p value 的字节数。
    inline std::size_t
    count_byte(std::string_view s, char value) noexcept
    {
        auto const* const data = s.data();
        auto const size = s.size();
#if defined(HTTPLIB_DETAIL_SIMD_SSE2)
        if (size >= 16)
        {
            std::size_t count = 0;
            std::size_t i = 0;
            auto const needle = _mm_set1_epi8(value);
            for (; i + 16 <= size; i += 16)
            {
                auto const v = _mm_loadu_si128(reinterpret_cast<__m128i const*>(data + i));
                auto const mask = static_cast<unsigned>(_mm_movemask_epi8(_mm_cmpeq_epi8(v, needle)));
                count += static_cast<std::size_t>(std::popcount(mask));
            }
            return count + count_byte_scalar(data + i, size - i, value);
        }
#elif defined(HTTPLIB_DETAIL_SIMD_NEON)
        if (size >= 16)
        {
            std::size_t count = 0;
            std::size_t i = 0;
            auto const needle = vdupq_n_u8(static_cast<std::uint8_t>(value));
            for (; i + 16 <= size; i += 16)
            {
                auto const v = vld1q_u8(reinterpret_cast<std::uint8_t const*>(data + i));
                auto const matches = vcntq_u8(vceqq_u8(v, needle));
                count += static_cast<std::size_t>(vaddlvq_u8(matches)) / 8;
            }
            return count + count_byte_scalar(data + i, size - i, value);
        }
#endif
        return count_byte_scalar(data, size, value);
    }

    /// \brief ASCII 大小写不敏感比较；非 ASCII 字节保持原值比较。
    inline bool
    iequals_ascii(std::string_view a, std::string_view b) noexcept
    {
        if (a.size() != b.size())
        {
            return false;
        }
#if defined(HTTPLIB_DETAIL_SIMD_SSE2) || defined(HTTPLIB_DETAIL_SIMD_NEON)
        auto const* const adata = a.data();
        auto const* const bdata = b.data();
        auto const size = a.size();
#endif
#if defined(HTTPLIB_DETAIL_SIMD_SSE2)
        if (size >= 16)
        {
            std::size_t i = 0;
            for (; i + 16 <= size; i += 16)
            {
                auto const va = _mm_loadu_si128(reinterpret_cast<__m128i const*>(adata + i));
                auto const vb = _mm_loadu_si128(reinterpret_cast<__m128i const*>(bdata + i));
                auto const eq = _mm_cmpeq_epi8(fold_ascii_sse2(va), fold_ascii_sse2(vb));
                if (static_cast<unsigned>(_mm_movemask_epi8(eq)) != 0xFFFFu)
                {
                    return false;
                }
            }
            return iequals_ascii_scalar(a.substr(i), b.substr(i));
        }
#elif defined(HTTPLIB_DETAIL_SIMD_NEON)
        if (size >= 16)
        {
            std::size_t i = 0;
            for (; i + 16 <= size; i += 16)
            {
                auto const va = vld1q_u8(reinterpret_cast<std::uint8_t const*>(adata + i));
                auto const vb = vld1q_u8(reinterpret_cast<std::uint8_t const*>(bdata + i));
                auto const eq64 = vreinterpretq_u64_u8(vceqq_u8(fold_ascii_neon(va), fold_ascii_neon(vb)));
                if (vgetq_lane_u64(eq64, 0) != ~std::uint64_t { 0 } || vgetq_lane_u64(eq64, 1) != ~std::uint64_t { 0 })
                {
                    return false;
                }
            }
            return iequals_ascii_scalar(a.substr(i), b.substr(i));
        }
#endif
        return iequals_ascii_scalar(a, b);
    }

    /// \brief 返回 \p s 中首个最高位为 1 的字节下标，否则返回 \c npos。
    inline std::size_t
    find_non_ascii(std::string_view s) noexcept
    {
        auto const* const data = s.data();
        auto const size = s.size();
#if defined(HTTPLIB_DETAIL_SIMD_SSE2)
        if (size >= 16)
        {
            std::size_t i = 0;
            for (; i + 16 <= size; i += 16)
            {
                auto const v = _mm_loadu_si128(reinterpret_cast<__m128i const*>(data + i));
                auto const mask = static_cast<unsigned>(_mm_movemask_epi8(v));
                if (mask != 0)
                {
                    return i + static_cast<std::size_t>(std::countr_zero(mask));
                }
            }
            return find_non_ascii_scalar(data, size, i);
        }
#elif defined(HTTPLIB_DETAIL_SIMD_NEON)
        if (size >= 16)
        {
            std::size_t i = 0;
            for (; i + 16 <= size; i += 16)
            {
                auto const v = vld1q_u8(reinterpret_cast<std::uint8_t const*>(data + i));
                if (vmaxvq_u8(v) >= 0x80u)
                {
                    return find_non_ascii_scalar(data, size, i);
                }
            }
            return find_non_ascii_scalar(data, size, i);
        }
#endif
        return find_non_ascii_scalar(data, size);
    }

    /// \brief 是否全部字节都是 ASCII（最高位为 0）。
    inline bool
    all_ascii(std::string_view s) noexcept
    {
        return find_non_ascii(s) == std::string_view::npos;
    }

    /// \brief 用 4 字节周期掩码原地 XOR \p data；支持任意长度与未对齐指针。
    /// \details 掩码按 \c mask[0], mask[1], mask[2], mask[3] 循环；尾部不足 4 字节时
    ///          使用掩码前缀。调用方负责按分块语义维护跨块 key 轮转。
    inline void
    xor_repeating4(char* data, std::size_t size, std::array<unsigned char, 4> const& mask) noexcept
    {
        if (size == 0)
        {
            return;
        }
        auto* const p = reinterpret_cast<unsigned char*>(data);
        std::size_t i = 0;
#if (defined(HTTPLIB_DETAIL_SIMD_SSE2) || defined(HTTPLIB_DETAIL_SIMD_NEON))
        if (size >= 16 && std::endian::native == std::endian::little)
        {
            std::uint32_t key32 = 0;
            std::memcpy(&key32, mask.data(), sizeof(key32));
#if defined(HTTPLIB_DETAIL_SIMD_SSE2)
            auto const vm = _mm_set1_epi32(static_cast<int>(key32));
            for (; i + 16 <= size; i += 16)
            {
                auto* const at = reinterpret_cast<__m128i*>(p + i);
                _mm_storeu_si128(at, _mm_xor_si128(_mm_loadu_si128(at), vm));
            }
#elif defined(HTTPLIB_DETAIL_SIMD_NEON)
            auto const vm = vreinterpretq_u8_u32(vdupq_n_u32(key32));
            for (; i + 16 <= size; i += 16)
            {
                auto* const at = reinterpret_cast<std::uint8_t*>(p + i);
                vst1q_u8(at, veorq_u8(vld1q_u8(at), vm));
            }
#endif
        }
#endif
        for (; i < size; ++i)
        {
            p[i] = static_cast<unsigned char>(p[i] ^ mask[i & 3]);
        }
    }
} // namespace httplib::detail::simd

#if defined(HTTPLIB_DETAIL_SIMD_SSE2)
#undef HTTPLIB_DETAIL_SIMD_SSE2
#endif
#if defined(HTTPLIB_DETAIL_SIMD_NEON)
#undef HTTPLIB_DETAIL_SIMD_NEON
#endif
