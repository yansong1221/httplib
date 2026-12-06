#pragma once
#include "httplib/config.hpp"
#include <boost/system/error_code.hpp>
#include <type_traits>

namespace httplib
{
    /// \brief body 读取/物化相关的错误码。
    enum class body_error
    {
        /// body 尚未物化（body_type::none）。
        not_read = 1,
        /// 请求的 body 类型与当前物化类型不符。
        type_mismatch,
        /// 已开始流式读取，无法再物化 body。
        already_streamed,
    };

    /// \brief 构造 \c httplib 类别的 body 错误码。
    HTTPLIB_API boost::system::error_code make_error_code(body_error e);

} // namespace httplib

namespace boost::system
{
    template <>
    struct is_error_code_enum<httplib::body_error> : std::true_type
    {
    };
} // namespace boost::system
