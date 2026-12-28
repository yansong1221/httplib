#pragma once
#include "httplib/url/url.hpp"
#include <algorithm>
#include <array>
#include <cstddef>
#include <memory_resource>
#include <optional>
#include <span>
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

    /** 请求期路由匹配用的零堆分配路径分段。
     *
     * 短路径与解码结果落在内联单调缓冲上；未含 % 的段直接借用原始路径的视图，
     * 仅在确实需要解码时才构造解码段。段边界在解码前按字面 '/' 确定，语义与
     * decode_path_segments 完全一致。生命周期不超过本对象，供单次匹配使用。
     */
    class path_segment_view
    {
      public:
        explicit path_segment_view(std::string_view path)
            : resource_(inline_storage_.data(), inline_storage_.size())
            , decoded_(std::pmr::polymorphic_allocator<std::string> { &resource_ })
            , segments_(std::pmr::polymorphic_allocator<std::string_view> { &resource_ })
        {
            // 常见路径不含 '%'：单遍收集视图即可，跳过解码数组与第二遍分段。
            if (path.find('%') == std::string_view::npos)
            {
                for_each_path_segment(path, [&](std::string_view seg) { segments_.push_back(seg); });
                return;
            }

            // 先收集全部解码段，待 decoded_ 不再扩容后再建立视图，避免引用失效。
            for_each_path_segment(path,
                                  [&](std::string_view seg)
                                  {
                                      if (seg.find('%') != std::string_view::npos)
                                      {
                                          decoded_.emplace_back(url::url_decode(seg));
                                      }
                                  });

            std::size_t decoded_index = 0;
            for_each_path_segment(path,
                                  [&](std::string_view seg)
                                  {
                                      if (seg.find('%') != std::string_view::npos)
                                      {
                                          segments_.push_back(decoded_[decoded_index++]);
                                      }
                                      else
                                      {
                                          segments_.push_back(seg);
                                      }
                                  });
        }

        std::span<std::string_view const>
        view() const noexcept
        {
            return segments_;
        }

      private:
        // 不零初始化：单调缓冲只写入实际分配区域，省掉每请求 512 字节 memset。
        std::array<char, 512> inline_storage_;
        std::pmr::monotonic_buffer_resource resource_;
        std::pmr::vector<std::string> decoded_;
        std::pmr::vector<std::string_view> segments_;
    };

    /** 路由热路径的短路分段：无 '%' 且段数不超过内联容量时只把视图填进栈上数组，
     *  完全不构造单调缓冲与 pmr 容器；其余情况退回 path_segment_view。 */
    class fast_path_segments
    {
      public:
        explicit fast_path_segments(std::string_view path)
        {
            if (path.find('%') == std::string_view::npos)
            {
                bool overflow = false;
                for_each_path_segment(path,
                                      [&](std::string_view seg)
                                      {
                                          if (count_ < kInline)
                                          {
                                              inline_segments_[count_++] = seg;
                                          }
                                          else
                                          {
                                              overflow = true;
                                          }
                                      });
                if (!overflow)
                {
                    span_ = { inline_segments_.data(), count_ };
                    return;
                }
            }
            fallback_.emplace(path);
            span_ = fallback_->view();
        }

        std::span<std::string_view const>
        view() const noexcept
        {
            return span_;
        }

      private:
        static constexpr std::size_t kInline = 8;
        std::array<std::string_view, kInline> inline_segments_;
        std::size_t count_ = 0;
        std::optional<path_segment_view> fallback_;
        std::span<std::string_view const> span_;
    };

} // namespace httplib::server::detail
