#pragma once
#include <cstdint>
#include <format>
#include <string>
#include <string_view>

namespace httplib::util
{

    /// \brief FNV-1a 64-bit hash, rendered as 16 lowercase hex digits.
    inline std::string
    fnv1a_hex(std::string_view s)
    {
        std::uint64_t h = 14695981039346656037ULL;
        for (char c : s)
        {
            h ^= static_cast<std::uint64_t>(static_cast<unsigned char>(c));
            h *= 1099511628211ULL;
        }
        return std::format("{:016x}", h);
    }

} // namespace httplib::util
