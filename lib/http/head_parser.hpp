#pragma once
#include "http/chunked_decoder.h"
#include "http/error.h"
#include "http/picohttpparser.h"
#include "httplib/http/enums.hpp"
#include <array>
#include <boost/system/error_code.hpp>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>

namespace httplib::http::detail
{
    /// 单条消息允许解析的最大头部数量，与 picohttpparser 的输出数组容量一致。
    inline constexpr std::size_t max_parsed_headers = 128;

    /// picohttpparser 头部输出数组；解析器把它作为成员复用，避免每次解析在栈上
    /// 构造 4KB 数组（MSVC x64 还会触发 __chkstk 栈探测）。
    using parsed_header_array = std::array<pico::phr_header, max_parsed_headers>;

    /// 头部字段校验与插入的结果。
    struct header_scan_result
    {
        bool valid = true;
        bool has_content_length = false;
        bool has_transfer_encoding = false;
        std::uint64_t content_length = 0;
        error err = error::bad_field;
    };

    /// 请求/响应解析器共用的头部解析基类（CRTP）：持有跨请求复用的解析暂存区与
    /// body 分帧状态，并实现两者一致的头部喂入、header_limit 累积和字段校验逻辑。
    /// 派生类只需实现 pico 起始行解析与各自的 body 模式切换。
    template <class Derived>
    class head_parser
    {
      protected:
        head_parser() = default;
        ~head_parser() = default;
        head_parser(head_parser const&) = delete;
        head_parser& operator=(head_parser const&) = delete;
        head_parser(head_parser&&) noexcept = default;
        head_parser& operator=(head_parser&&) noexcept = default;

        /// 解析十进制无符号整数；空串、非数字与溢出均返回 false。
        static bool
        parse_decimal_u64(std::string_view s, std::uint64_t& value) noexcept
        {
            if (s.empty())
            {
                return false;
            }
            std::uint64_t v = 0;
            for (char const c : s)
            {
                if (c < '0' || c > '9')
                {
                    return false;
                }
                auto const digit = static_cast<std::uint64_t>(c - '0');
                if (v > (std::numeric_limits<std::uint64_t>::max() - digit) / 10u)
                {
                    return false;
                }
                v = v * 10u + digit;
            }
            value = v;
            return true;
        }

        /// 遍历 pico 解析出的头部：校验 Content-Length / Transfer-Encoding 冲突与非法值，
        /// 对每条通过校验的字段调用 on_header(field, raw_name, raw_value)。
        template <class OnHeader>
        static header_scan_result
        scan_parsed_headers_impl(pico::phr_header const* headers, std::size_t num_headers, OnHeader&& on_header)
        {
            header_scan_result result;
            for (std::size_t i = 0; i < num_headers; ++i)
            {
                auto const& h = headers[i];
                if (h.name == nullptr)
                {
                    // obs-fold 与延续行不属于合法请求/响应头；交给调用方按坏字段处理。
                    result.valid = false;
                    result.err = error::bad_field;
                    return result;
                }
                std::string_view const name(h.name, h.name_len);
                std::string_view const value(h.value, h.value_len);
                auto const f = httplib::http::field_from_name(name);
                if (f == httplib::http::field::content_length)
                {
                    if (result.has_content_length || !parse_decimal_u64(value, result.content_length))
                    {
                        result.valid = false;
                        result.err = error::bad_content_length;
                        return result;
                    }
                    result.has_content_length = true;
                }
                else if (f == httplib::http::field::transfer_encoding)
                {
                    result.has_transfer_encoding = true;
                }
                on_header(f, name, value);
            }
            if (result.has_content_length && result.has_transfer_encoding)
            {
                result.valid = false;
                result.err = error::bad_content_length;
            }
            return result;
        }

        /// 遍历 pico 解析出的头部并把字段复制写入消息的自有存储（响应侧路径）。
        template <class Message>
        static header_scan_result
        scan_parsed_headers(pico::phr_header const* headers, std::size_t num_headers, Message& message)
        {
            return scan_parsed_headers_impl(headers,
                                            num_headers,
                                            [&](httplib::http::field f, std::string_view name, std::string_view value)
                                            {
                                                if (f != httplib::http::field::unknown)
                                                {
                                                    message.insert(f, value);
                                                }
                                                else
                                                {
                                                    message.insert_unknown(name, value);
                                                }
                                            });
        }

        /// 原地重置到下一条消息的公共状态；调用方重置派生类字段并清空消息。
        void
        reset_common_state(std::uint64_t header_limit, std::uint64_t body_limit) noexcept
        {
            header_limit_ = header_limit;
            body_limit_ = body_limit;
            header_bytes_ = 0;
            body_bytes_ = 0;
            remaining_ = 0;
            content_length_.reset();
            headers_done_ = false;
            body_done_ = false;
            decoder_.reset();
            head_buf_.clear();
        }

        std::uint64_t header_limit_ = 65536;
        std::uint64_t body_limit_ = 1024ULL * 1024 * 1024;
        std::uint64_t header_bytes_ = 0;
        std::uint64_t body_bytes_ = 0;
        std::uint64_t remaining_ = 0;
        std::optional<std::uint64_t> content_length_;
        bool headers_done_ = false;
        bool body_done_ = false;

        chunked_decoder decoder_;
        parsed_header_array pico_headers_;
        std::string head_buf_;

      public:
        std::optional<std::uint64_t>
        content_length() const noexcept
        {
            return content_length_;
        }

        bool
        headers_done() const noexcept
        {
            return headers_done_;
        }

        bool
        is_done() const noexcept
        {
            return body_done_;
        }

        std::uint64_t
        body_remaining() const noexcept
        {
            return remaining_;
        }

        /// 是否已收到过属于本消息的任何字节（EOF 时用于区分 end_of_stream / partial_message）。
        bool
        got_some() const noexcept
        {
            return header_bytes_ > 0 || body_bytes_ > 0;
        }

        /// 喂入原始头部字节；停在头部结束处，返回实际消费字节数。
        std::size_t
        feed_head(char const* data, std::size_t len, boost::system::error_code& ec)
        {
            ec.clear();
            if (headers_done_ || len == 0)
            {
                return 0;
            }
            return feed_head_impl(data, len, ec);
        }

      private:
        std::size_t
        feed_head_impl(char const* data, std::size_t len, boost::system::error_code& ec)
        {
            auto& self = *static_cast<Derived*>(this);
            if (head_buf_.empty())
            {
                std::size_t consumed = 0;
                bool incomplete = false;
                if (self.try_parse_head(data, len, 0, consumed, incomplete, ec))
                {
                    header_bytes_ += consumed;
                    self.check_head_body_limit_impl(ec);
                    return consumed;
                }
                if (ec)
                {
                    return 0;
                }
                if (!incomplete)
                {
                    return 0;
                }
                // 当前块里没有完整头部：全部字节都属于头部前缀，先收进内部缓冲。
                if (static_cast<std::uint64_t>(len) > header_limit_)
                {
                    ec = make_error_code(error::header_limit);
                    return len;
                }
                head_buf_.assign(data, len);
                header_bytes_ += len;
                return len;
            }

            std::size_t const old_size = head_buf_.size();
            std::size_t const budget
                = header_limit_ > old_size ? static_cast<std::size_t>(header_limit_ - old_size) : 0;
            if (budget == 0)
            {
                ec = make_error_code(error::header_limit);
                return 0;
            }
            std::size_t const take = len < budget ? len : budget;
            head_buf_.append(data, take);

            std::size_t consumed = 0;
            bool incomplete = false;
            if (self.try_parse_head(head_buf_.data(), head_buf_.size(), old_size, consumed, incomplete, ec))
            {
                auto const from_current = consumed > old_size ? consumed - old_size : 0;
                head_buf_.clear();
                header_bytes_ += from_current;
                self.check_head_body_limit_impl(ec);
                return from_current;
            }
            if (ec)
            {
                return 0;
            }
            header_bytes_ += take;
            if (take < len || head_buf_.size() >= header_limit_)
            {
                ec = make_error_code(error::header_limit);
            }
            return take;
        }
    };
} // namespace httplib::http::detail
