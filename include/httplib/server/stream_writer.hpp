#pragma once
#include "httplib/config.hpp"
#include "httplib/headers.hpp"
#include <boost/asio/awaitable.hpp>
#include <boost/asio/buffer.hpp>
#include <boost/system/error_code.hpp>
#include <boost/system/system_error.hpp>

namespace httplib::server
{

    /// \brief 服务端低层流式写端，由 response 创建。
    /// \note writer 只弱持有创建它的 response：必须在 response 存活期内使用（即
    /// handler 协程内 co_await 完成）。response 销毁后，所有写操作返回
    /// \c net::error::operation_aborted；不支持把 writer 交给 handler 返回后才运行
    /// 的后台任务继续写。
    /// \note 调用 \ref write_header 后必须以 \c more == false 写出最后一块（即使为空），
    /// 让 chunked 终止块 / Content-Length 正常收尾；否则 session 会在 handler 返回时
    /// 把连接标脏并关闭，不再复用。
    /// \par 线程安全
    /// 非线程安全。只能在处理该请求的连接 strand 上调用；需要跨线程写入时，调用方
    /// 必须自行 post/dispatch 回该 strand，不能并发调用 write_header / write_body。
    /// 底层 socket I/O 会投递到连接 strand，但这不保护 headers / serializer / mode_。
    class HTTPLIB_API stream_writer
    {
      public:
        virtual ~stream_writer() = default;

        enum class mode
        {
            /// \brief 透传上游原始字节，不做二次压缩（反向代理）。
            relay,
            /// \brief 自身流式输出（chunked，可压缩）。
            chunked,
        };

        /// \brief 写出响应头并开始流式输出。
        /// \param status 状态码。
        /// \param headers 业务响应头；分帧相关头由 writer 负责。
        /// \param m 写模式。
        /// \throws boost::system::system_error 写出失败时。
        net::awaitable<void>
        write_header(httplib::status status, httplib::headers const& headers, mode m)
        {
            boost::system::error_code ec;
            co_await write_header(status, headers, m, ec);
            if (ec)
            {
                throw boost::system::system_error(ec);
            }
        }

        /// \brief 写出响应头并开始流式输出；失败时通过 \p ec 返回错误而不抛异常。
        /// \param status 状态码。
        /// \param headers 业务响应头；分帧相关头由 writer 负责。
        /// \param m 写模式。
        /// \param ec 输出参数，写入失败时被置为对应错误码。
        virtual net::awaitable<void> write_header(httplib::status status,
                                                  httplib::headers const& headers,
                                                  mode m,
                                                  boost::system::error_code& ec)
            = 0;

        /// \brief 写出一段响应体。
        /// \param data 待写数据；须在 awaitable 完成前保持有效。
        /// \param more 是否还有后续片段；最后一段传 \c false。
        /// \throws boost::system::system_error 写出失败时。
        net::awaitable<void>
        write_body(net::const_buffer const& data, bool more)
        {
            boost::system::error_code ec;
            co_await write_body(data, more, ec);
            if (ec)
            {
                throw boost::system::system_error(ec);
            }
        }

        /// \brief 写出一段响应体；失败时通过 \p ec 返回错误而不抛异常。
        /// \param data 待写数据；须在 awaitable 完成前保持有效。
        /// \param more 是否还有后续片段；最后一段传 \c false。
        /// \param ec 输出参数，写入失败时被置为对应错误码。
        virtual net::awaitable<void> write_body(net::const_buffer const& data, bool more, boost::system::error_code& ec)
            = 0;
    };

} // namespace httplib::server
