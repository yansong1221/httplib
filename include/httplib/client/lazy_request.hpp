#pragma once
#include "httplib/client/response.hpp"
#include "httplib/config.hpp"
#include <boost/asio/awaitable.hpp>
#include <boost/asio/buffer.hpp>
#include <boost/system/error_code.hpp>
#include <boost/system/result.hpp>
#include <boost/system/system_error.hpp>
#include <optional>
#include <string_view>

namespace httplib::client
{
    /// \brief 绑定到某个 client 的增量请求写端。
    /// \details 每次 write_header 成功时会在所属 client 上登记，响应头到达后自动注销；
    /// 但 writer 对象**存活期间连接始终被它占用**——即使尚未发送或上次交换已结束，
    /// 因为它随时可能再次 write_header。释放 writer 后连接才可能回池。
    /// 同一 client 同一时刻只允许一个请求在途：若另一个 writer 正在发送、本 writer 上一次
    /// 响应尚未读取，或上一条响应体尚未读完，write_header 返回 \c error::already_in_use。
    /// \note writer 的使用窗口不得超出 client（或连接池 handle）的借出窗口：归还 handle
    /// 前先释放 writer；带出窗口后继续使用会与下一个 borrower 争用同一条连接。
    class HTTPLIB_API lazy_request
    {
      public:
        virtual ~lazy_request() = default;

        /// \brief 写出请求头并开始 chunked 流式发送。
        /// \throws boost::system::system_error 写出失败时。
        net::awaitable<void>
        write_header(httplib::method method, std::string_view target, httplib::headers const& headers)
        {
            boost::system::error_code ec;
            co_await write_header(method, target, headers, ec);
            if (ec)
            {
                throw boost::system::system_error(ec);
            }
        }

        /// \brief 写出请求头并开始 chunked 流式发送；失败时通过 \p ec 返回错误而不抛异常。
        virtual net::awaitable<void> write_header(httplib::method method,
                                                  std::string_view target,
                                                  httplib::headers const& headers,
                                                  boost::system::error_code& ec)
            = 0;

        /// \brief 写出一段请求体。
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

        /// \brief 写出一段请求体；失败时通过 \p ec 返回错误而不抛异常。
        virtual net::awaitable<void> write_body(net::const_buffer const& data, bool more, boost::system::error_code& ec)
            = 0;

        // 收尾请求并读取响应头，返回惰性响应（body 未读，可流式读取）。
        virtual net::awaitable<boost::system::result<response>> read_response_lazy() = 0;

        // 收尾请求并读取完整响应（body 已全部读入）。
        virtual net::awaitable<boost::system::result<response>> read_response() = 0;
    };
} // namespace httplib::client
