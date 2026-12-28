#pragma once

/// \file
/// \brief 编译期生成的开放定址字符串查表。
/// \details 由 X-macro 的 (名字, 值) 行在编译期建成常量表，运行时一次哈希 + 线性探测
///          完成查找，避免逐项线性扫描。不依赖 Boost / Asio，供 lib/http/enums.cpp 的
///          字段 / 方法查表使用。

#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace httplib::util
{

    /// \brief 开放定址表槽位；空 \c key 表示空槽。
    template <class Value>
    struct lookup_slot
    {
        std::string_view key;
        Value value {};
    };

    /// \brief FNV-1a 32 位哈希。
    /// \param s 待哈希字符串。
    /// \return \c FoldAscii 为 true 时把 A-Z 折叠为小写（大小写不敏感查找用）后的哈希值。
    template <bool FoldAscii>
    constexpr std::uint32_t
    lookup_hash(std::string_view s) noexcept
    {
        std::uint32_t h = 2166136261u;
        for (char c : s)
        {
            if constexpr (FoldAscii)
            {
                if (c >= 'A' && c <= 'Z')
                {
                    c = static_cast<char>(c - 'A' + 'a');
                }
            }
            h ^= static_cast<std::uint8_t>(c);
            h *= 16777619u;
        }
        return h;
    }

    /// \brief 按键比较；\c FoldAscii 为 true 时按 ASCII 大小写不敏感规则比较。
    template <bool FoldAscii>
    constexpr bool
    lookup_key_equals(std::string_view a, std::string_view b) noexcept
    {
        if (a.size() != b.size())
        {
            return false;
        }
        for (std::size_t i = 0; i < a.size(); ++i)
        {
            char ca = a[i];
            char cb = b[i];
            if constexpr (FoldAscii)
            {
                if (ca >= 'A' && ca <= 'Z')
                {
                    ca = static_cast<char>(ca - 'A' + 'a');
                }
                if (cb >= 'A' && cb <= 'Z')
                {
                    cb = static_cast<char>(cb - 'A' + 'a');
                }
            }
            if (ca != cb)
            {
                return false;
            }
        }
        return true;
    }

    /// \brief 把 \p rows 中的非空 key 插入开放定址表。
    /// \tparam BucketCount 桶数，必须是 2 的幂且大于行数。
    /// \tparam FoldAscii 是否折叠 ASCII 大小写。
    template <std::size_t BucketCount, bool FoldAscii, class Value, std::size_t N>
    constexpr std::array<lookup_slot<Value>, BucketCount>
    make_lookup_table(std::array<lookup_slot<Value>, N> const& rows) noexcept
    {
        static_assert((BucketCount & (BucketCount - 1)) == 0, "BucketCount must be a power of two");
        static_assert(BucketCount > N, "lookup table must have spare buckets");
        std::array<lookup_slot<Value>, BucketCount> table {};
        for (auto const& row : rows)
        {
            if (row.key.empty())
            {
                continue;
            }
            std::size_t idx = lookup_hash<FoldAscii>(row.key) & (BucketCount - 1);
            while (!table[idx].key.empty())
            {
                idx = (idx + 1) & (BucketCount - 1);
            }
            table[idx] = row;
        }
        return table;
    }

    /// \brief 在查找表中按键匹配。
    /// \param table \ref make_lookup_table 生成的只读表。
    /// \param key 待查找的键。
    /// \param fallback 空键或未命中时返回的值。
    /// \return 命中项的值，否则 \p fallback 。
    template <bool FoldAscii, class Value, std::size_t BucketCount>
    constexpr Value
    lookup_table(std::array<lookup_slot<Value>, BucketCount> const& table, std::string_view key, Value fallback) noexcept
    {
        if (key.empty())
        {
            return fallback;
        }
        std::size_t idx = lookup_hash<FoldAscii>(key) & (BucketCount - 1);
        for (std::size_t probe = 0; probe < BucketCount; ++probe)
        {
            auto const& slot = table[idx];
            if (slot.key.empty())
            {
                return fallback;
            }
            if (lookup_key_equals<FoldAscii>(key, slot.key))
            {
                return slot.value;
            }
            idx = (idx + 1) & (BucketCount - 1);
        }
        return fallback;
    }

} // namespace httplib::util
