#pragma once
#include "httplib/config.hpp"
#include <boost/asio/awaitable.hpp>
#include <boost/system/error_code.hpp>
#include <boost/system/system_error.hpp>
#include <chrono>
#include <string_view>

namespace httplib::server
{

    /// \brief 服务端 SSE 写端，由 response 创建。
    /// \note 绑定创建它的 response：必须在 response 存活期内使用（即 handler 协程内
    /// co_await 完成）。response 销毁后所有写操作返回 \c net::error::operation_aborted。
    /// \par 线程安全
    /// 非线程安全。只能在处理该请求的连接 strand 上调用；需要跨线程推送事件时，
    /// 调用方必须自行 post/dispatch 回该 strand，不能并发调用 send_event / send_retry /
    /// send_comment。
    class HTTPLIB_API sse_writer
    {
      public:
        virtual ~sse_writer() = default;

        /// \brief 发送 SSE 响应头并开始流式输出（\c Content-Type: text/event-stream）。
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

        /// \brief 发送 SSE 响应头并开始流式输出；失败时通过 \p ec 返回错误而不抛异常。
        /// \param ec 输出参数，写入失败时被置为对应错误码。
        virtual net::awaitable<void> begin(boost::system::error_code& ec) = 0;

        /// \brief 发送一个 SSE 事件。
        /// \param data 事件数据。
        /// \param event 事件类型；为空时省略 \c event 行。
        /// \param id 事件 ID；为空时省略 \c id 行。
        /// \param more 是否还有后续输出；最后一条传 \c false。
        /// \throws boost::system::system_error 写出失败时。
        net::awaitable<void>
        send_event(std::string_view data, std::string_view event, std::string_view id, bool more)
        {
            boost::system::error_code ec;
            co_await send_event(data, event, id, more, ec);
            if (ec)
            {
                throw boost::system::system_error(ec);
            }
        }

        /// \brief 发送一个 SSE 事件；失败时通过 \p ec 返回错误而不抛异常。
        /// \param data 事件数据。
        /// \param event 事件类型；为空时省略 \c event 行。
        /// \param id 事件 ID；为空时省略 \c id 行。
        /// \param more 是否还有后续输出；最后一条传 \c false。
        /// \param ec 输出参数，写入失败时被置为对应错误码。
        virtual net::awaitable<void> send_event(std::string_view data,
                                                std::string_view event,
                                                std::string_view id,
                                                bool more,
                                                boost::system::error_code& ec)
            = 0;

        /// \brief 发送客户端重连间隔（\c retry 字段）。
        /// \param ms 重连前等待的毫秒数。
        /// \param more 是否还有后续输出；最后一条传 \c false。
        /// \throws boost::system::system_error 写出失败时。
        net::awaitable<void>
        send_retry(std::chrono::milliseconds ms, bool more)
        {
            boost::system::error_code ec;
            co_await send_retry(ms, more, ec);
            if (ec)
            {
                throw boost::system::system_error(ec);
            }
        }

        /// \brief 发送客户端重连间隔；失败时通过 \p ec 返回错误而不抛异常。
        /// \param ms 重连前等待的毫秒数。
        /// \param more 是否还有后续输出；最后一条传 \c false。
        /// \param ec 输出参数，写入失败时被置为对应错误码。
        virtual net::awaitable<void> send_retry(std::chrono::milliseconds ms, bool more, boost::system::error_code& ec)
            = 0;

        /// \brief 发送 SSE 注释行，常用于心跳保活。
        /// \param comment 注释内容。
        /// \param more 是否还有后续输出；最后一条传 \c false。
        /// \throws boost::system::system_error 写出失败时。
        net::awaitable<void>
        send_comment(std::string_view comment, bool more)
        {
            boost::system::error_code ec;
            co_await send_comment(comment, more, ec);
            if (ec)
            {
                throw boost::system::system_error(ec);
            }
        }

        /// \brief 发送 SSE 注释行；失败时通过 \p ec 返回错误而不抛异常。
        /// \param comment 注释内容。
        /// \param more 是否还有后续输出；最后一条传 \c false。
        /// \param ec 输出参数，写入失败时被置为对应错误码。
        virtual net::awaitable<void> send_comment(std::string_view comment, bool more, boost::system::error_code& ec)
            = 0;
    };

} // namespace httplib::server
