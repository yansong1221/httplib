#pragma once

// 自有 RFC 6455 WebSocket 流（替代 boost::beast::websocket::stream）。
//
// 握手（服务端由已解析的升级请求生成 101 响应 / 客户端生成升级请求并校验响应）、
// 帧编解码（文本 / 二进制 / 分片 / ping / pong / close）、掩码与关闭握手都在这里
// 完成。底层复用 http_stream（plain_stream 或 ssl_stream），不依赖任何 boost/beast 头。
//
// 与外部调用约定：读与写各自串行（调用方已有读写锁）；内部另有写锁，保证读循环
// 自动回 pong / close 时不与用户写交错。

#include "stream/http_stream.hpp"
#include "httplib/forward.hpp"
#include <boost/asio/awaitable.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/system/error_code.hpp>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace httplib::http
{
    class message;
} // namespace httplib::http

namespace httplib::websocket
{
    using httplib::detail::http_stream;
    using httplib::http::message;

    /// 一次批量读取解出的消息。
    struct batch_message
    {
        std::string data;
        bool binary = false;
    };

    class stream
    {
      public:
        using executor_type = http_stream::executor_type;

        /// 收到的控制帧类型（控制回调目前只关心 ping / pong）。
        enum class control_kind
        {
            ping,
            pong,
        };
        using control_callback_type = std::function<void(control_kind)>;

        /// \param prebuffer 服务端在 HTTP 头读取阶段已经多读进连接读缓冲的字节
        ///                  （可能是握手后紧跟的帧前缀），交给 WebSocket 流继续消费。
        explicit stream(http_stream&& s, std::string_view prebuffer = {});
        stream(stream&& other) noexcept;
        stream& operator=(stream&& other) noexcept;
        stream(stream const&) = delete;
        stream& operator=(stream const&) = delete;
        ~stream();

        executor_type get_executor();

        void expires_after(net::steady_timer::duration const& expiry_time);
        void expires_never();

        bool is_open() const noexcept;

        /// 最近一次 async_read 收到的数据帧是否为二进制。
        bool got_binary() const noexcept;

        tcp::socket& socket() &;
        tcp::socket const& socket() const&;

        /// 立即硬关闭底层连接（不发送 close 帧）。
        void close(boost::system::error_code& ec);

        /// 收到 ping / pong 时触发（传给回调后清空只需传默认参数）。
        void set_control_callback(control_callback_type cb = {});

        /// 服务端握手：校验升级请求并写出 101 响应。
        net::awaitable<void> async_accept(message const& req, boost::system::error_code& ec);

        /// 客户端握手：写出升级请求并校验 101 响应。
        /// \param extra_headers 调用方预先拼好的请求头行（每行以 CRLF 结尾，
        ///                      至少包含 Host；可含 Origin / User-Agent / 自定义头）。
        net::awaitable<void> async_handshake(std::string_view target,
                                             std::string_view extra_headers,
                                             boost::system::error_code& ec);

        /// 读取一条完整消息（自动处理分片、ping/pong 与对端 close）。
        net::awaitable<void> async_read(std::string& out, boost::system::error_code& ec);

        /// 读取当前已缓冲的全部完整消息（至少一条，除非出错或已关闭）。
        /// 只消费底层读缓冲里已有的字节，不会为凑批而等待后续 TCP 段。
        net::awaitable<void> async_read_batch(std::vector<batch_message>& out,
                                              boost::system::error_code& ec);

        /// 发送一条完整消息（单帧或自动分片）。
        net::awaitable<void> async_write(std::string_view data, bool binary, boost::system::error_code& ec);

        /// 回调期出站合批开关。begin_batch 之后 async_write / 控制帧先追加到内部
        /// 缓冲（达到 64KB 才中途写出），由 flush_batch 一次落到 socket。
        /// 不引入等待窗口：调用方必须在重新阻塞读之前 flush 并 end_batch。
        void begin_batch() noexcept;
        void end_batch() noexcept;
        /// 把合批缓冲中尚未写出的帧一次写出。
        net::awaitable<void> flush_batch(boost::system::error_code& ec);

        net::awaitable<void> async_ping(std::string_view payload, boost::system::error_code& ec);
        net::awaitable<void> async_pong(std::string_view payload, boost::system::error_code& ec);

        /// 发送 close 帧（code 1000 + reason）。
        net::awaitable<void> async_close(std::string_view reason, boost::system::error_code& ec);

      private:
        struct impl;
        std::unique_ptr<impl> impl_;
    };
} // namespace httplib::websocket
