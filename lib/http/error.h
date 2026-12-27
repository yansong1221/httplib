#pragma once

// lib 私有的 HTTP 协议层错误码（解析 / 序列化 / body 编解码共用），替代原先
// 直接复用 Beast 的 boost::beast::http::error。公共面不暴露这组错误码，
// 只在库内部以 error_code 传递与比较。

#include <boost/system/error_code.hpp>
#include <type_traits>

namespace httplib::detail
{
    enum class http_error
    {
        partial_message = 1,
        need_buffer,
        end_of_stream,
        buffer_overflow,
        field_limit,
        header_limit,
        body_limit,
        bad_line_ending,
        bad_method,
        bad_target,
        bad_version,
        bad_status,
        bad_reason,
        bad_field,
        bad_value,
        bad_content_length,
        bad_transfer_encoding,
        bad_chunk,
        bad_chunk_extension,
        bad_obs_fold,
        short_read,
        unexpected_body,
        unknown_method,
    };

    boost::system::error_code
    make_error_code(http_error e);
} // namespace httplib::detail

namespace boost::system
{
    template <>
    struct is_error_code_enum<httplib::detail::http_error> : std::true_type
    {
    };
} // namespace boost::system
