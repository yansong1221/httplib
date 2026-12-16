#pragma once
#include "httplib/util/string_hash.hpp"
#include <functional>
#include <memory_resource>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>

namespace httplib::detail
{
    /// 与 std::string 相同的透明比较，供 pmr::string 做异构查找。
    struct pmr_string_equal
    {
        using is_transparent = void;

        bool
        operator()(std::string_view lhs, std::string_view rhs) const noexcept
        {
            return lhs == rhs;
        }
    };

    /// 支持以 string_view 异构查找的 pmr 字符串 map。
    template <typename T>
    using pmr_string_map = std::unordered_map<std::pmr::string,
                                              T,
                                              util::string_view_hash,
                                              pmr_string_equal,
                                              std::pmr::polymorphic_allocator<std::pair<const std::pmr::string, T>>>;

    template <typename T>
    pmr_string_map<T>
    make_pmr_string_map(std::pmr::memory_resource* resource)
    {
        return pmr_string_map<T> { 0,
                                   util::string_view_hash {},
                                   pmr_string_equal {},
                                   std::pmr::polymorphic_allocator<std::pair<const std::pmr::string, T>> { resource } };
    }

    inline std::pmr::string
    make_pmr_string(std::string_view value, std::pmr::memory_resource* resource)
    {
        std::pmr::string result(resource);
        if (!value.empty())
        {
            result.assign(value.data(), value.size());
        }
        return result;
    }

    /// 与 pmr_string_map 对应的 set，显式接收 arena resource。
    using pmr_string_set = std::pmr::set<std::pmr::string>;

    inline pmr_string_set
    make_pmr_string_set(std::pmr::memory_resource* resource)
    {
        return pmr_string_set { std::less<std::pmr::string> {},
                                std::pmr::polymorphic_allocator<std::pmr::string> { resource } };
    }
} // namespace httplib::detail
