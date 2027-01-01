#include "http/request_parser.h"
#include "http/error.h"
#include "http/picohttpparser.h"
#include <boost/system/error_code.hpp>
#include <cassert>
#include <string_view>
#include <utility>

namespace httplib::http
{
    request_parser::request_parser(std::pmr::memory_resource* arena,
                                   std::uint64_t header_limit,
                                   std::uint64_t body_limit)
        : arena_(arena)
        , message_(httplib::http::allocator<char> { arena })
    {
        header_limit_ = header_limit;
        body_limit_ = body_limit;
    }

    request_parser::request_parser(request_parser&& other) noexcept
        : head_parser(std::move(other))
        , arena_(other.arena_)
        , content_length_value_(other.content_length_value_)
        , body_mode_(other.body_mode_)
        , message_(std::move(other.message_))
    {
    }

    void
    request_parser::restart(std::pmr::memory_resource* arena, std::uint64_t header_limit, std::uint64_t body_limit)
    {
        arena_ = arena;
        reset_common_state(header_limit, body_limit);
        content_length_value_ = 0;
        body_mode_ = body_mode::none;
        message_.clear();
    }

    request_parser::~request_parser() = default;

    bool
    request_parser::try_parse_head(char const* data,
                                   std::size_t len,
                                   std::size_t last_len,
                                   std::size_t& consumed,
                                   bool& incomplete,
                                   boost::system::error_code& ec)
    {
        incomplete = false;
        consumed = 0;
        ec.clear();

        std::size_t num_headers = pico_headers_.size();
        char const* method = nullptr;
        std::size_t method_len = 0;
        char const* path = nullptr;
        std::size_t path_len = 0;
        int minor_version = 0;

        int const r = pico::phr_parse_request(data,
                                              len,
                                              &method,
                                              &method_len,
                                              &path,
                                              &path_len,
                                              &minor_version,
                                              pico_headers_.data(),
                                              &num_headers,
                                              last_len);
        if (r == -2)
        {
            incomplete = true;
            return false;
        }
        if (r < 0)
        {
            ec = make_error_code(error::bad_line_ending);
            return false;
        }

        auto const head_len = static_cast<std::size_t>(r);
        if (head_len > header_limit_)
        {
            ec = make_error_code(error::header_limit);
            return false;
        }
        if (minor_version != 0 && minor_version != 1)
        {
            ec = make_error_code(error::bad_version);
            return false;
        }

        // 头部整段只复制这一次：request line 与所有字段名/值都成为块上的只读视图，
        // 不再逐字段分配/复制字符串。
        char const* const block_base = message_.begin_view_block(data, head_len, num_headers);
        auto const to_block = [block_base, data, head_len](char const* ptr, std::size_t len) -> std::string_view
        {
            if (len == 0)
            {
                return {};
            }
            auto const off = static_cast<std::size_t>(ptr - data);
            assert(off <= head_len && len <= head_len - off);
            return std::string_view(block_base + off, len);
        };
        auto const scan = this->scan_parsed_headers_impl(
            pico_headers_.data(),
            num_headers,
            [&](httplib::http::field f, std::string_view name, std::string_view value)
            {
                auto const to_block_view = [&to_block](std::string_view v) -> std::string_view
                { return v.empty() ? std::string_view {} : to_block(v.data(), v.size()); };
                message_.insert_view(f, to_block_view(name), to_block_view(value));
            });
        if (!scan.valid)
        {
            message_.clear();
            ec = make_error_code(scan.err);
            return false;
        }

        auto const raw_method = std::string_view(method, method_len);
        auto const method_id = httplib::http::method_from_name(raw_method);
        message_.assign_parsed_line(method_id,
                                    method_id == httplib::http::method::unknown ? to_block(method, method_len)
                                                                                : std::string_view {},
                                    to_block(path, path_len));
        message_.version(static_cast<unsigned>(10 + minor_version));

        if (scan.has_transfer_encoding && !message_.chunked())
        {
            message_.clear();
            ec = make_error_code(error::bad_transfer_encoding);
            return false;
        }

        headers_done_ = true;
        consumed = head_len;
        if (scan.has_transfer_encoding)
        {
            body_mode_ = body_mode::chunked;
            content_length_.reset();
            remaining_ = 0;
            body_done_ = false;
            decoder_.reset();
        }
        else if (scan.has_content_length)
        {
            content_length_ = scan.content_length;
            content_length_value_ = scan.content_length;
            remaining_ = scan.content_length;
            if (scan.content_length == 0)
            {
                body_mode_ = body_mode::none;
                body_done_ = true;
            }
            else
            {
                body_mode_ = body_mode::content_length;
                body_done_ = false;
            }
        }
        else
        {
            body_mode_ = body_mode::none;
            body_done_ = true;
        }
        return true;
    }

    void
    request_parser::check_head_body_limit_impl(boost::system::error_code& ec)
    {
        if (headers_done_ && body_mode_ == body_mode::content_length && content_length_value_ > body_limit_)
        {
            ec = make_error_code(error::body_limit);
        }
    }

    void
    request_parser::consume_content_body(std::size_t n) noexcept
    {
        remaining_ -= n;
        if (remaining_ == 0)
        {
            body_done_ = true;
        }
    }

    request_parser::chunk_result
    request_parser::feed_chunked(char const* data,
                                 std::size_t len,
                                 char* out,
                                 std::size_t out_capacity,
                                 boost::system::error_code& ec)
    {
        ec.clear();
        chunk_result result;
        if (body_done_ || len == 0 || out_capacity == 0)
        {
            return result;
        }

        auto const r = decoder_.feed(data, len, out, out_capacity, body_bytes_, body_limit_, ec);
        result.consumed = r.consumed;
        result.produced = r.produced;
        if (decoder_.done())
        {
            body_done_ = true;
        }
        return result;
    }
} // namespace httplib::http
