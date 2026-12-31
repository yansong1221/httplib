#include "util/simd.hpp"
#include "websocket/protocol.hpp"

#include <algorithm>
#include <array>
#include <catch2/catch_test_macros.hpp>
#include <cstdint>
#include <string>
#include <string_view>

namespace
{
    namespace simd = httplib::detail::simd;

    std::size_t
    reference_find_any(std::string_view s, std::string_view chars)
    {
        for (std::size_t i = 0; i < s.size(); ++i)
        {
            for (char const c : chars)
            {
                if (s[i] == c)
                {
                    return i;
                }
            }
        }
        return std::string_view::npos;
    }

    std::size_t
    reference_count_byte(std::string_view s, char value)
    {
        std::size_t count = 0;
        for (char const c : s)
        {
            count += c == value;
        }
        return count;
    }

    char
    ascii_lower(char c)
    {
        return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
    }

    bool
    reference_iequals(std::string_view a, std::string_view b)
    {
        if (a.size() != b.size())
        {
            return false;
        }
        for (std::size_t i = 0; i < a.size(); ++i)
        {
            if (ascii_lower(a[i]) != ascii_lower(b[i]))
            {
                return false;
            }
        }
        return true;
    }

    void
    reference_xor(std::string& s, std::array<unsigned char, 4> const& mask)
    {
        for (std::size_t i = 0; i < s.size(); ++i)
        {
            s[i] = static_cast<char>(static_cast<unsigned char>(s[i]) ^ mask[i & 3]);
        }
    }

    void
    reference_mask_inplace(std::string& s, httplib::websocket::detail::prepared_key& key)
    {
        auto const mask = key;
        for (std::size_t i = 0; i < s.size(); ++i)
        {
            s[i] = static_cast<char>(static_cast<unsigned char>(s[i]) ^ mask[i & 3]);
        }
        if (auto const tail = s.size() % 4; tail != 0)
        {
            httplib::websocket::detail::rol(key, tail);
        }
    }
} // namespace

TEST_CASE("simd: find_any matches scalar across lengths and positions", "[simd]")
{
    std::string const special = "%+&<>\"'";
    for (std::size_t len = 0; len <= 80; ++len)
    {
        std::string s(len, 'x');
        for (std::size_t i = 0; i < len; ++i)
        {
            s[i] = static_cast<char>('a' + (i % 26));
        }

        REQUIRE(simd::find_any(s, "%+") == reference_find_any(s, "%+"));
        REQUIRE(simd::find_any(s, "%+") == std::string_view::npos);

        for (std::size_t pos = 0; pos < len; ++pos)
        {
            auto const original = s[pos];
            for (char const c : special)
            {
                s[pos] = c;
                REQUIRE(simd::find_any(s, special) == reference_find_any(s, special));
                REQUIRE(simd::find_any(s, "%+&") == reference_find_any(s, "%+&"));
            }
            s[pos] = original;
        }
    }

    REQUIRE(simd::find_any("", "abc") == std::string_view::npos);
    REQUIRE(simd::find_any("abc", "") == std::string_view::npos);
    REQUIRE(simd::find_any(std::string_view("\x80\xff", 2), "\xff") == 1);
}

TEST_CASE("simd: count_byte matches scalar across lengths", "[simd]")
{
    for (std::size_t len = 0; len <= 80; ++len)
    {
        std::string s(len, 'a');
        for (std::size_t i = 0; i < len; ++i)
        {
            if (i % 3 == 0)
            {
                s[i] = '&';
            }
        }

        REQUIRE(simd::count_byte(s, '&') == reference_count_byte(s, '&'));
        REQUIRE(simd::count_byte(s, 'a') == reference_count_byte(s, 'a'));
        REQUIRE(simd::count_byte(s, 'z') == 0);

        auto const high = static_cast<char>(0xff);
        std::string with_high(len, 'a');
        for (std::size_t i = 0; i < len; i += 5)
        {
            with_high[i] = high;
        }
        REQUIRE(simd::count_byte(with_high, high) == reference_count_byte(with_high, high));
    }
}

TEST_CASE("simd: iequals_ascii matches scalar semantics", "[simd]")
{
    for (std::size_t len = 0; len <= 80; ++len)
    {
        std::string a(len, 'a');
        for (std::size_t i = 0; i < len; ++i)
        {
            static constexpr char pattern[] = "aZ0_x";
            a[i] = pattern[i % (sizeof(pattern) - 1)];
        }

        std::string b = a;
        for (char& c : b)
        {
            c = ascii_lower(c);
        }

        REQUIRE(simd::iequals_ascii(a, a));
        REQUIRE(simd::iequals_ascii(a, b));
        REQUIRE(simd::iequals_ascii(b, a));
        REQUIRE(simd::iequals_ascii(a, b) == reference_iequals(a, b));

        if (len > 0)
        {
            b[0] = static_cast<char>(b[0] ^ 1);
            REQUIRE(simd::iequals_ascii(a, b) == reference_iequals(a, b));
            REQUIRE_FALSE(simd::iequals_ascii(a, b));

            b = a;
            b[len - 1] = static_cast<char>(b[len - 1] ^ 1);
            REQUIRE(simd::iequals_ascii(a, b) == reference_iequals(a, b));
            REQUIRE_FALSE(simd::iequals_ascii(a, b));
        }
    }

    REQUIRE_FALSE(simd::iequals_ascii("abc", "abcd"));

    std::string high_a(20, 'A');
    std::string high_b = high_a;
    high_a[3] = static_cast<char>(0xc0);
    high_b[3] = static_cast<char>(0xc0);
    REQUIRE(simd::iequals_ascii(high_a, high_b));
    high_b[3] = static_cast<char>(0xe0);
    REQUIRE_FALSE(simd::iequals_ascii(high_a, high_b));
}

TEST_CASE("simd: find_non_ascii and all_ascii match scalar across lengths", "[simd]")
{
    for (std::size_t len = 0; len <= 80; ++len)
    {
        std::string s(len, 'q');
        REQUIRE(simd::find_non_ascii(s) == std::string_view::npos);
        REQUIRE(simd::all_ascii(s));

        for (std::size_t pos = 0; pos < len; ++pos)
        {
            s[pos] = static_cast<char>(0x80);
            REQUIRE(simd::find_non_ascii(s) == pos);
            REQUIRE_FALSE(simd::all_ascii(s));
            s[pos] = 'q';
        }
    }

    std::string multi(70, 'a');
    multi[33] = static_cast<char>(0xff);
    multi[65] = static_cast<char>(0x80);
    REQUIRE(simd::find_non_ascii(multi) == 33);
}

TEST_CASE("simd: xor_repeating4 matches scalar for all alignments and tails", "[simd]")
{
    std::array<std::array<unsigned char, 4>, 3> const masks {
        {
         { 0x00, 0x00, 0x00, 0x00 },
         { 0x37, 0xfa, 0x21, 0x3d },
         { 0xff, 0x80, 0x01, 0xfe },
         }
    };

    for (std::size_t len = 0; len <= 80; ++len)
    {
        for (std::size_t offset = 0; offset < 16; ++offset)
        {
            for (auto const& mask : masks)
            {
                std::string buffer(offset + len + 16, static_cast<char>(0x5a));
                for (std::size_t i = 0; i < buffer.size(); ++i)
                {
                    buffer[i] = static_cast<char>((i * 37 + 11) & 0xff);
                }
                auto const before = buffer;

                simd::xor_repeating4(buffer.data() + offset, len, mask);

                std::string expected = before.substr(offset, len);
                reference_xor(expected, mask);

                REQUIRE(buffer.substr(offset, len) == expected);
                REQUIRE(buffer.substr(0, offset) == before.substr(0, offset));
                REQUIRE(buffer.substr(offset + len) == before.substr(offset + len));
            }
        }
    }
}

TEST_CASE("simd: mask_inplace keeps repeating-key semantics across chunks", "[simd]")
{
    using namespace httplib::websocket::detail;

    for (std::size_t len = 0; len <= 80; ++len)
    {
        std::string original(len, '\0');
        for (std::size_t i = 0; i < len; ++i)
        {
            original[i] = static_cast<char>((i * 13 + 7) & 0xff);
        }

        for (std::size_t chunk :
             { std::size_t(1), std::size_t(2), std::size_t(3), std::size_t(5), std::size_t(16), std::size_t(17) })
        {
            prepared_key key {};
            prepare_key(key, 0x3d21fa37u);
            auto const initial_key = key;

            std::string actual = original;
            for (std::size_t pos = 0; pos < actual.size();)
            {
                auto const take = (std::min)(chunk, actual.size() - pos);
                mask_inplace(actual.data() + pos, take, key);
                pos += take;
            }

            auto expected = original;
            auto expected_key = initial_key;
            reference_mask_inplace(expected, expected_key);

            REQUIRE(actual == expected);
            REQUIRE(key == expected_key);

            prepared_key whole_key {};
            prepare_key(whole_key, 0x3d21fa37u);
            std::string whole = original;
            mask_inplace(whole.data(), whole.size(), whole_key);
            REQUIRE(whole == expected);
            REQUIRE(whole_key == expected_key);
        }
    }
}

TEST_CASE("websocket: utf8 checker ASCII fast path handles mixed input", "[simd][websocket]")
{
    std::string ascii(128, 'a');
    REQUIRE(httplib::websocket::detail::check_utf8(ascii.data(), ascii.size()));

    std::string mixed = ascii;
    mixed += "\xe4\xb8\xad";
    mixed += std::string(64, 'b');
    mixed += "\xf0\x9f\x98\x80";
    REQUIRE(httplib::websocket::detail::check_utf8(mixed.data(), mixed.size()));

    auto invalid = mixed;
    invalid[40] = static_cast<char>(0x80);
    REQUIRE_FALSE(httplib::websocket::detail::check_utf8(invalid.data(), invalid.size()));

    auto truncated = mixed;
    truncated.pop_back();
    REQUIRE_FALSE(httplib::websocket::detail::check_utf8(truncated.data(), truncated.size()));
}
