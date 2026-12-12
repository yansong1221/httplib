#pragma once
/// \file
/// \brief body 的类型标记与错误码。服务端请求体与客户端响应体共用。
/// \details \ref body_type 回答「读出来是哪一种体」，\ref body_error 回答「为什么没读出来」。
///          两者总是一起出现，故同处一头。

#include "httplib/export.hpp"

#include <boost/system/error_code.hpp>
#include <type_traits>

namespace httplib
{
    /// 已物化 body 的类型（server::request / client::request / client::response 的 type() 返回值）。
    ///
    /// 与 body 的实际传输格式（Content-Type）对应：读取时按 Content-Type 选择 sink，
    /// 读完后类型固定；未读取时为 @ref none。
    enum class body_type
    {
        none,            ///< 尚未读取
        empty,           ///< 显式空 body
        string,          ///< 文本
        json,            ///< JSON
        form_urlencoded, ///< application/x-www-form-urlencoded
        form_data,       ///< multipart/form-data
    };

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
