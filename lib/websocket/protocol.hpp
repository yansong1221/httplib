#pragma once

// WebSocket 帧编解码 / UTF-8 校验 / 掩码工具。
//
// 以下实现复刻自 Boost.Beast（boost/beast/websocket/detail/frame.hpp、
// utf8_checker.hpp/.ipp、mask.hpp/.ipp，
// Copyright (c) 2016-2019 Vinnie Falco，Boost Software License 1.0，
// https://github.com/boostorg/beast），
// 仅去掉对 Beast / Asio buffer 的依赖，改为直接操作连续字节缓冲。

#include "websocket/error.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>

namespace httplib::websocket::detail
{
    // ---- 关闭状态码（RFC 6455 §7.4.1，取值与 Beast close_code 一致） ----

    enum close_code : std::uint16_t
    {
        normal = 1000,
        going_away = 1001,
        protocol_error = 1002,
        unknown_data = 1003,
        bad_payload = 1007,
        policy_error = 1008,
        too_big = 1009,
        needs_extension = 1010,
        internal_error = 1011,
        service_restart = 1012,
        try_again_later = 1013,
        bad_gateway = 1014,

        // The following are illegal on the wire
        none = 0,
        reserved1 = 1004,
        no_status = 1005,
        abnormal = 1006,
        reserved3 = 1015
    };

    // ---- 帧操作码 ----

    enum class opcode : std::uint8_t
    {
        cont = 0,
        text = 1,
        binary = 2,
        rsv3 = 3,
        rsv4 = 4,
        rsv5 = 5,
        rsv6 = 6,
        rsv7 = 7,
        close = 8,
        ping = 9,
        pong = 10,
        crsvb = 11,
        crsvc = 12,
        crsvd = 13,
        crsve = 14,
        crsvf = 15
    };

    struct frame_header
    {
        std::uint64_t len = 0;
        std::uint32_t key = 0;
        opcode op = opcode::cont;
        bool fin : 1;
        bool mask : 1;
        bool rsv1 : 1;
        bool rsv2 : 1;
        bool rsv3 : 1;

        frame_header() noexcept
            : fin(false)
            , mask(false)
            , rsv1(false)
            , rsv2(false)
            , rsv3(false)
        {
        }
    };

    inline constexpr bool
    is_reserved(opcode op) noexcept
    {
        return (op >= opcode::rsv3 && op <= opcode::rsv7) || (op >= opcode::crsvb && op <= opcode::crsvf);
    }

    inline constexpr bool
    is_valid(opcode op) noexcept
    {
        return op <= opcode::crsvf;
    }

    inline constexpr bool
    is_control(opcode op) noexcept
    {
        return op >= opcode::close;
    }

    inline bool
    is_valid_close_code(std::uint16_t v) noexcept
    {
        switch (v)
        {
            case close_code::normal:
            case close_code::going_away:
            case close_code::protocol_error:
            case close_code::unknown_data:
            case close_code::bad_payload:
            case close_code::policy_error:
            case close_code::too_big:
            case close_code::needs_extension:
            case close_code::internal_error:
            case close_code::service_restart:
            case close_code::try_again_later:
            case close_code::bad_gateway:
                return true;

            // explicitly reserved
            case close_code::reserved1:
            case close_code::no_status:
            case close_code::abnormal:
            case close_code::reserved3:
                return false;
        }
        // reserved
        if (v >= 1016 && v <= 2999)
        {
            return false;
        }
        // not used
        if (v <= 999)
        {
            return false;
        }
        return true;
    }

    // ---- close 原因 ----

    struct close_reason
    {
        std::uint16_t code = close_code::none;
        std::string reason;
    };

    // ---- 增量 UTF-8 校验器（复刻 Beast detail::utf8_checker） ----

    class utf8_checker
    {
        std::size_t need_ = 0; // chars we need to finish the code point
        std::uint8_t* p_ = cp_; // current position in temp buffer
        std::uint8_t cp_[4]; // a temp buffer for the code point

      public:
        /// Prepare to process text as valid utf8
        void
        reset() noexcept
        {
            need_ = 0;
            p_ = cp_;
        }

        /// Check that all processed text is valid utf8
        bool
        finish() noexcept
        {
            auto const success = need_ == 0;
            reset();
            return success;
        }

        /// Check if text is valid UTF8; may be called incrementally across segments.
        bool
        write(std::uint8_t const* in, std::size_t size) noexcept
        {
            auto const valid = [](std::uint8_t const*& p)
            {
                if (p[0] < 128)
                {
                    ++p;
                    return true;
                }
                if ((p[0] & 0xe0) == 0xc0)
                {
                    if ((p[1] & 0xc0) != 0x80 || (p[0] & 0x1e) == 0) // overlong
                    {
                        return false;
                    }
                    p += 2;
                    return true;
                }
                if ((p[0] & 0xf0) == 0xe0)
                {
                    if ((p[1] & 0xc0) != 0x80 || (p[2] & 0xc0) != 0x80
                        || (p[0] == 0xe0 && (p[1] & 0x20) == 0) // overlong
                        || (p[0] == 0xed && (p[1] & 0x20) == 0x20) // surrogate
                        //|| (p[0] == 0xef && p[1] == 0xbf && (p[2] & 0xfe) == 0xbe) // U+FFFE or U+FFFF
                    )
                    {
                        return false;
                    }
                    p += 3;
                    return true;
                }
                if ((p[0] & 0xf8) == 0xf0)
                {
                    if ((p[0] & 0x07) >= 0x05 // invalid F5...FF characters
                        || (p[1] & 0xc0) != 0x80 || (p[2] & 0xc0) != 0x80 || (p[3] & 0xc0) != 0x80
                        || (p[0] == 0xf0 && (p[1] & 0x30) == 0) // overlong
                        || (p[0] == 0xf4 && p[1] > 0x8f) || p[0] > 0xf4 // > U+10FFFF
                    )
                    {
                        return false;
                    }
                    p += 4;
                    return true;
                }
                return false;
            };
            auto const fail_fast = [&]()
            {
                if (cp_[0] < 128)
                {
                    return false;
                }

                auto const& p = cp_; // alias, only to keep this code similar to valid() above
                auto const known_only = p_ - cp_;
                if (known_only == 1)
                {
                    if ((p[0] & 0xe0) == 0xc0)
                    {
                        return ((p[0] & 0x1e) == 0); // overlong
                    }
                    if ((p[0] & 0xf0) == 0xe0)
                    {
                        return false;
                    }
                    if ((p[0] & 0xf8) == 0xf0)
                    {
                        return ((p[0] & 0x07) >= 0x05); // invalid F5...FF characters
                    }
                }
                else if (known_only == 2)
                {
                    if ((p[0] & 0xe0) == 0xc0)
                    {
                        return ((p[1] & 0xc0) != 0x80 || (p[0] & 0x1e) == 0); // overlong
                    }
                    if ((p[0] & 0xf0) == 0xe0)
                    {
                        return ((p[1] & 0xc0) != 0x80
                                || (p[0] == 0xe0 && (p[1] & 0x20) == 0) // overlong
                                || (p[0] == 0xed && (p[1] & 0x20) == 0x20)); // surrogate
                    }
                    if ((p[0] & 0xf8) == 0xf0)
                    {
                        return ((p[0] & 0x07) >= 0x05 // invalid F5...FF characters
                                || (p[1] & 0xc0) != 0x80
                                || (p[0] == 0xf0 && (p[1] & 0x30) == 0) // overlong
                                || (p[0] == 0xf4 && p[1] > 0x8f) || p[0] > 0xf4); // > U+10FFFF
                    }
                }
                else if (known_only == 3)
                {
                    if ((p[0] & 0xe0) == 0xc0)
                    {
                        return ((p[1] & 0xc0) != 0x80 || (p[0] & 0x1e) == 0); // overlong
                    }
                    if ((p[0] & 0xf0) == 0xe0)
                    {
                        return ((p[1] & 0xc0) != 0x80 || (p[2] & 0xc0) != 0x80
                                || (p[0] == 0xe0 && (p[1] & 0x20) == 0) // overlong
                                || (p[0] == 0xed && (p[1] & 0x20) == 0x20)); // surrogate
                    }
                    if ((p[0] & 0xf8) == 0xf0)
                    {
                        return ((p[0] & 0x07) >= 0x05 // invalid F5...FF characters
                                || (p[1] & 0xc0) != 0x80 || (p[2] & 0xc0) != 0x80
                                || (p[0] == 0xf0 && (p[1] & 0x30) == 0) // overlong
                                || (p[0] == 0xf4 && p[1] > 0x8f) || p[0] > 0xf4); // > U+10FFFF
                    }
                }
                return true;
            };
            auto const needed = [](std::uint8_t const v)
            {
                if (v < 128)
                {
                    return 1;
                }
                if (v < 192)
                {
                    return 0;
                }
                if (v < 224)
                {
                    return 2;
                }
                if (v < 240)
                {
                    return 3;
                }
                if (v < 248)
                {
                    return 4;
                }
                return 0;
            };

            auto const end = in + size;

            // Finish up any incomplete code point
            if (need_ > 0)
            {
                // Calculate what we have
                auto n = (std::min)(size, need_);
                size -= n;
                need_ -= n;

                // Add characters to the code point
                while (n--)
                {
                    *p_++ = *in++;
                }
                assert(p_ <= cp_ + 4);

                // Still incomplete?
                if (need_ > 0)
                {
                    // Incomplete code point
                    assert(in == end);

                    // Do partial validation on the incomplete
                    // code point, this is called "Fail fast"
                    // in Autobahn|Testsuite parlance.
                    return !fail_fast();
                }

                // Complete code point, validate it
                std::uint8_t const* p = &cp_[0];
                if (!valid(p))
                {
                    return false;
                }
                p_ = cp_;
            }

            if (size <= sizeof(std::size_t))
            {
                goto slow;
            }

            // Align `in` to sizeof(std::size_t) boundary
            {
                auto const in0 = in;
                auto last = reinterpret_cast<std::uint8_t const*>(
                    ((reinterpret_cast<std::uintptr_t>(in) + sizeof(std::size_t) - 1) / sizeof(std::size_t))
                    * sizeof(std::size_t));

                // Check one character at a time for low-ASCII
                while (in < last)
                {
                    if (*in & 0x80)
                    {
                        // Not low-ASCII so switch to slow loop
                        size = size - static_cast<std::size_t>(in - in0);
                        goto slow;
                    }
                    ++in;
                }
                size = size - static_cast<std::size_t>(in - in0);
            }

            // Fast loop: Process 4 or 8 low-ASCII characters at a time
            {
                auto const in0 = in;
                auto last = in + size - 7;
                auto constexpr mask = static_cast<std::size_t>(0x8080808080808080ULL & ~std::size_t { 0 });
                while (in < last)
                {
                    std::size_t temp;
                    std::memcpy(&temp, in, sizeof(temp));
                    if ((temp & mask) != 0)
                    {
                        size = size - static_cast<std::size_t>(in - in0);
                        goto slow;
                    }
                    in += sizeof(std::size_t);
                }
                // There's at least one more full code point left
                last += 4;
                while (in < last)
                {
                    if (!valid(in))
                    {
                        return false;
                    }
                }
                goto tail;
            }

        slow:
            // Slow loop: Full validation on one code point at a time
            {
                auto last = in + size - 3;
                while (in < last)
                {
                    if (!valid(in))
                    {
                        return false;
                    }
                }
            }

        tail:
            // Handle the remaining bytes. The last
            // characters could split a code point so
            // we save the partial code point for later.
            for (;;)
            {
                // Number of chars left
                auto n = static_cast<std::size_t>(end - in);
                if (!n)
                {
                    break;
                }

                // Chars we need to finish this code point
                auto const need = needed(*in);
                if (need == 0)
                {
                    return false;
                }
                if (need <= n)
                {
                    // Check a whole code point
                    if (!valid(in))
                    {
                        return false;
                    }
                }
                else
                {
                    // Calculate how many chars we need
                    // to finish this partial code point
                    need_ = need - n;

                    // Save the partial code point
                    while (n--)
                    {
                        *p_++ = *in++;
                    }
                    assert(in == end);
                    assert(p_ <= cp_ + 4);

                    // Do partial validation on the incomplete
                    // code point, this is called "Fail fast"
                    // in Autobahn|Testsuite parlance.
                    return !fail_fast();
                }
            }
            return true;
        }
    };

    inline bool
    check_utf8(char const* p, std::size_t n) noexcept
    {
        utf8_checker c;
        if (!c.write(reinterpret_cast<std::uint8_t const*>(p), n))
        {
            return false;
        }
        return c.finish();
    }

    // ---- 解析 close 帧负载（复刻 Beast detail::read_close） ----

    inline void
    read_close(close_reason& cr,
               char const* data,
               std::size_t n,
               boost::system::error_code& ec)
    {
        assert(n <= 125);
        if (n == 0)
        {
            cr = close_reason {};
            ec.clear();
            return;
        }
        if (n == 1)
        {
            // invalid payload size == 1
            ec = make_error_code(error::bad_close_size);
            return;
        }

        cr.code = static_cast<std::uint16_t>(
            (static_cast<unsigned char>(data[0]) << 8) | static_cast<unsigned char>(data[1]));
        cr.reason.assign(data + 2, n - 2);
        if (!is_valid_close_code(cr.code))
        {
            // invalid close code
            ec = make_error_code(error::bad_close_code);
            return;
        }
        if (n > 2 && !check_utf8(cr.reason.data(), cr.reason.size()))
        {
            // not valid utf-8
            ec = make_error_code(error::bad_close_payload);
            return;
        }
        ec.clear();
    }

    // ---- 序列化帧头（复刻 Beast detail::write） ----

    inline void
    append_frame_header(std::string& out, frame_header const& fh)
    {
        std::uint8_t b[14];
        std::size_t n;
        b[0] = static_cast<std::uint8_t>((fh.fin ? 0x80 : 0x00) | static_cast<std::uint8_t>(fh.op));
        if (fh.rsv1)
        {
            b[0] |= 0x40;
        }
        if (fh.rsv2)
        {
            b[0] |= 0x20;
        }
        if (fh.rsv3)
        {
            b[0] |= 0x10;
        }
        b[1] = fh.mask ? 0x80 : 0x00;
        if (fh.len <= 125)
        {
            b[1] |= static_cast<std::uint8_t>(fh.len);
            n = 2;
        }
        else if (fh.len <= 65535)
        {
            b[1] |= 126;
            auto const len_be = static_cast<std::uint16_t>(fh.len);
            b[2] = static_cast<std::uint8_t>((len_be >> 8) & 0xff);
            b[3] = static_cast<std::uint8_t>(len_be & 0xff);
            n = 4;
        }
        else
        {
            b[1] |= 127;
            for (int i = 0; i < 8; ++i)
            {
                b[2 + i] = static_cast<std::uint8_t>((fh.len >> (8 * (7 - i))) & 0xff);
            }
            n = 10;
        }
        if (fh.mask)
        {
            b[n + 0] = static_cast<std::uint8_t>((fh.key >> 0) & 0xff);
            b[n + 1] = static_cast<std::uint8_t>((fh.key >> 8) & 0xff);
            b[n + 2] = static_cast<std::uint8_t>((fh.key >> 16) & 0xff);
            b[n + 3] = static_cast<std::uint8_t>((fh.key >> 24) & 0xff);
            n += 4;
        }
        out.append(reinterpret_cast<char const*>(b), n);
    }

    // ---- 掩码（复刻 Beast detail::mask） ----

    using prepared_key = std::array<unsigned char, 4>;

    inline void
    prepare_key(prepared_key& prepared, std::uint32_t key) noexcept
    {
        prepared[0] = static_cast<unsigned char>((key >> 0) & 0xff);
        prepared[1] = static_cast<unsigned char>((key >> 8) & 0xff);
        prepared[2] = static_cast<unsigned char>((key >> 16) & 0xff);
        prepared[3] = static_cast<unsigned char>((key >> 24) & 0xff);
    }

    inline void
    rol(prepared_key& v, std::size_t n) noexcept
    {
        auto v0 = v;
        for (std::size_t i = 0; i < v.size(); ++i)
        {
            v[i] = v0[(i + n) % v.size()];
        }
    }

    /// 原地施加掩码；key 在尾部不足 4 字节的部分后轮转，供分块连续掩码。
    inline void
    mask_inplace(char* data, std::size_t size, prepared_key& key) noexcept
    {
        auto n = size;
        auto const mask = key; // avoid aliasing
        auto* p = reinterpret_cast<unsigned char*>(data);
        while (n >= 4)
        {
            for (int i = 0; i < 4; ++i)
            {
                p[i] ^= mask[i];
            }
            p += 4;
            n -= 4;
        }
        if (n > 0)
        {
            for (std::size_t i = 0; i < n; ++i)
            {
                p[i] ^= mask[i];
            }
            rol(key, n);
        }
    }
} // namespace httplib::websocket::detail
