#pragma once
#include "beast_alias.hpp"
#include "httplib/forward.hpp"
#include "httplib/server/fwd.hpp"
#include "httplib/server/request.hpp"
#include "httplib/server/server.hpp"
#include "httplib/util/use_awaitable.hpp"
#include "router_impl.h"
#include "stream/http_stream.hpp"
#include "stream/websocket_stream.hpp"
#include <atomic>
#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/awaitable.hpp>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/beast/core/flat_buffer.hpp>
#include <boost/beast/http/empty_body.hpp>
#include <boost/beast/http/read.hpp>
#include <boost/beast/http/write.hpp>
#include <cstdint>
#include <memory>

namespace httplib::server
{

    class websocket_conn_impl;

    class session : public std::enable_shared_from_this<session>
    {
      public:
        class task : public std::enable_shared_from_this<task>
        {
          public:
            using ptr = std::shared_ptr<task>;

            virtual ~task() = default;
            virtual net::awaitable<task::ptr> then() = 0;
            virtual void abort() = 0;
        };
        class detect_ssl_task;
        class ssl_handshake_task;
        class http_task;
        class http_proxy_task;
        class websocket_task;

        explicit session(net::any_io_executor ex, tcp::socket&& stream, std::shared_ptr<http_server::impl> server_impl);
        ~session();

      public:
        void abort();
        net::awaitable<void> run();

        /// 本连接绑定的 strand executor；连接的启动与中止都投递到它上面执行。
        net::any_io_executor
        executor() const noexcept
        {
            return executor_;
        }

      private:
        net::any_io_executor executor_;
        /// 仅在 executor_（strand）上访问，因此无需原子；abort_ 可能来自任意线程。
        task::ptr task_;
        std::atomic_bool abort_ = false;
    };

    class session::detect_ssl_task : public session::task
    {
      public:
        explicit detect_ssl_task(tcp::socket&& stream, std::shared_ptr<http_server::impl> server_impl);
        ~detect_ssl_task();

      public:
        void abort() override;
        net::awaitable<task::ptr> then() override;

      private:
        std::shared_ptr<http_server::impl> server_impl_;
        httplib::detail::http_stream::plain_stream stream_;
    };

    class session::http_task : public session::task
    {
      public:
        explicit http_task(httplib::detail::http_stream&& stream,
                           beast::flat_buffer&& buffer,
                           std::shared_ptr<http_server::impl> server_impl);

        net::awaitable<task::ptr> then() override;
        void abort() override;

        // 连接级读取接口（对照 client 的 http_client::impl::async_read_some）
        // http_task 拥有 stream_/buffer_ 与本连接的读取超时，是本连接唯一的读取者；
        // request::impl 的 lazy body 读取与 header/body 解析都经由这里完成。
        // 每个操作整体 co_spawn 到 stream_ 的 executor（本连接的 strand），因此
        // 可从任意线程/执行器发起，实际读写始终在连接 executor 上串行执行。
        //
        // 参数类型是固定的（header 用 empty_body、body 用 buffer_body），实现放在
        // session.cpp：Beast 的 async_read/write 操作链按 Stream×Parser 类型实例化，
        // 没有理由让每个包含本头的 TU 各展开一遍。
        net::awaitable<void> read_header(http::request_parser<http::empty_body>& parser, boost::system::error_code& ec);
        net::awaitable<void> read_some(http::request_parser<http::buffer_body>& parser, boost::system::error_code& ec);

        // ---- 连接级写入接口（与读取接口对称，内部统一带写超时）----
        // response 的 stream_writer 与 session 的全量回写都经由这里调用。
        // 实现同样在 session.cpp（serializer 恒为 serializer<false, buffer_body>）。
        net::awaitable<void> write_header(http::response_serializer<http::buffer_body>& sr,
                                          boost::system::error_code& ec);
        net::awaitable<void> write_some(http::response_serializer<http::buffer_body>& sr,
                                        boost::system::error_code& ec);
        net::awaitable<void> write(http::response_serializer<http::buffer_body>& sr, boost::system::error_code& ec);

        // 读取/写入配置由本连接统一提供（request 的 reader_ / response 的 task_ 均经此取值）。
        std::uint64_t body_limit() const;
        httplib::form_data::param form_data_params() const;

        net::any_io_executor
        executor()
        {
            return stream_.get_executor();
        }

      private:
        // 超时配置仅供以上模板内部使用（server_impl_->xxx 定义见 session.cpp）。
        std::chrono::steady_clock::duration read_timeout() const;
        std::chrono::steady_clock::duration write_timeout() const;

      private:
        net::awaitable<bool> async_write(request const& req, response& resp);

      private:
        std::shared_ptr<http_server::impl> server_impl_;

        httplib::detail::http_stream stream_;
        beast::flat_buffer buffer_;
    };

    class session::websocket_task : public session::task
    {
      public:
        explicit websocket_task(httplib::detail::websocket_stream&& stream,
                                request&& req,
                                std::shared_ptr<http_server::impl> server_impl,
                                router_impl::ws_handler_entry entry);

      public:
        net::awaitable<task::ptr> then() override;
        void abort() override;

      private:
        std::shared_ptr<websocket_conn_impl> conn_;
    };

    class session::http_proxy_task : public session::task
    {
      public:
        explicit http_proxy_task(httplib::detail::http_stream&& stream,
                                 request&& req,
                                 std::shared_ptr<http_server::impl> server_impl);

      public:
        net::awaitable<task::ptr> then() override;
        void abort() override;

        // 连接级写入原语：CONNECT 隧道握手响应经 body_writer 走这里。
        template <typename Serializer>
        net::awaitable<void>
        write_header(Serializer& sr, boost::system::error_code& ec)
        {
            co_await http::async_write_header(stream_, sr, util::net_awaitable[ec]);
        }
        template <typename Serializer>
        net::awaitable<void>
        write_some(Serializer& sr, boost::system::error_code& ec)
        {
            co_await http::async_write_some(stream_, sr, util::net_awaitable[ec]);
        }
        template <typename Serializer>
        net::awaitable<void>
        write(Serializer& sr, boost::system::error_code& ec)
        {
            co_await http::async_write(stream_, sr, util::net_awaitable[ec]);
        }

      private:
        httplib::detail::http_stream stream_;
        tcp::resolver resolver_;
        tcp::socket proxy_socket_;

        request req_;
        std::shared_ptr<http_server::impl> server_impl_;
    };

} // namespace httplib::server
