#pragma once
#include "httplib/url/url.hpp"
#include <algorithm>
#include <cstddef>
#include <memory_resource>
#include <string>
#include <string_view>
#include <vector>

namespace httplib::server::detail
{

    /// 按原始路径中的字面 '/' 严格分段：不 trim、不合并重复分隔符。
    /// 段边界在解码前确定，因此 "%2F" 不会参与分段；尾随 '/' 会产生一个空段，
    /// 与路由注册 key 的切分规则保持一致。根路径 "/" 表示为一个空段。
    template <class Fn>
    inline void
    for_each_path_segment(std::string_view path, Fn&& fn)
    {
        if (path.empty())
        {
            return;
        }

        // 只去掉开头一个分隔符；后续连续 '/' 都是空段。
        if (path.front() == '/')
        {
            path.remove_prefix(1);
        }

        if (path.empty())
        {
            fn(std::string_view {});
            return;
        }

        std::size_t begin = 0;
        for (;;)
        {
            auto const slash = path.find('/', begin);
            if (slash == std::string_view::npos)
            {
                fn(path.substr(begin));
                return;
            }

            fn(path.substr(begin, slash - begin));
            begin = slash + 1;

            if (begin == path.size())
            {
                fn(std::string_view {});
                return;
            }
        }
    }

    template <class Allocator = std::allocator<std::string_view>>
    inline std::vector<std::string_view, Allocator>
    split_path_segments(std::string_view path, Allocator const& alloc = Allocator {})
    {
        std::vector<std::string_view, Allocator> out(alloc);
        for_each_path_segment(path, [&](std::string_view seg) { out.push_back(seg); });
        return out;
    }

    /// 按字面 '/' 分段后逐段解码。返回的段值可以包含 '/'（来自 "%2F"），
    /// 但原始段边界不会因此丢失。外层容器从请求 arena 分配；段字符串本身
    /// 仍是 std::string，以维持公共 decoded_segments() 的 span<std::string const> 契约。
    inline std::pmr::vector<std::string>
    decode_path_segments(std::string_view path, std::pmr::memory_resource* resource)
    {
        std::pmr::vector<std::string> out(std::pmr::polymorphic_allocator<std::string> { resource });
        if (!path.empty())
        {
            auto const body = path.front() == '/' ? path.substr(1) : path;
            out.reserve(1 + static_cast<std::size_t>(std::count(body.begin(), body.end(), '/')));
        }

        for_each_path_segment(path,
                              [&](std::string_view seg)
                              {
                                  if (seg.find('%') == std::string_view::npos)
                                  {
                                      out.emplace_back(seg);
                                  }
                                  else
                                  {
                                      out.emplace_back(url::url_decode(seg));
                                  }
                              });
        return out;
    }

} // namespace httplib::server::detail
