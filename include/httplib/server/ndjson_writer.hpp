#pragma once
#include "httplib/config.hpp"
#include <boost/asio/awaitable.hpp>
#include <boost/json/value.hpp>
#include <boost/system/error_code.hpp>
#include <boost/system/system_error.hpp>
#include <string_view>

namespace httplib::server
{

    /// \brief 服务端 NDJSON 写端，由 response 创建。
    /// \note 绑定创建它的 response：必须在 response 存活期内使用（即 handler 协程内
    /// co_await 完成）。response 销毁后所有写操作返回 \c net::error::operation_aborted。
    /// \par 线程安全
    /// 非线程安全。只能在处理该请求的连接 strand 上调用；需要跨线程写入时，调用方
    /// 必须自行 post/dispatch 回该 strand，不能并发调用 begin / write。
    class HTTPLIB_API ndjson_writer
    {
      public:
        virtual ~ndjson_writer() = default;

        /// \brief 发送 NDJSON 响应头并开始流式输出（\c Content-Type: application/x-ndjson）。
        /// \throws boost::system::system_error 写出失败时。
        net::awaitable<void>
        begin()
        {
            boost::system::error_code ec;
            co_await begin(ec);
            if (ec)
            {
                throw boost::system::system_error(ec);
            }
        }

        /// \brief 发送 NDJSON 响应头并开始流式输出；失败时通过 \p ec 返回错误而不抛异常。
        /// \param ec 输出参数，写入失败时被置为对应错误码。
        virtual net::awaitable<void> begin(boost::system::error_code& ec) = 0;

        /// \brief 输出一行 JSON，末尾自动追加换行。
        /// \param value 要输出的 JSON 值。
        /// \param more 是否还有后续行；最后一行传 \c false。
        /// \throws boost::system::system_error 写出失败时。
        net::awaitable<void>
        write(boost::json::value const& value, bool more)
        {
            boost::system::error_code ec;
            co_await write(value, more, ec);
            if (ec)
            {
                throw boost::system::system_error(ec);
            }
        }

        /// \brief 输出一行 JSON；失败时通过 \p ec 返回错误而不抛异常。
        /// \param value 要输出的 JSON 值。
        /// \param more 是否还有后续行；最后一行传 \c false。
        /// \param ec 输出参数，写入失败时被置为对应错误码。
        virtual net::awaitable<void> write(boost::json::value const& value, bool more, boost::system::error_code& ec)
            = 0;
    };

} // namespace httplib::server
