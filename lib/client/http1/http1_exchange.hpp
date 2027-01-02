#pragma once
#include "client/core/exchange.hpp"
#include "http/response_parser.h"
#include "http/serializer.h"
#include "httplib/forward.hpp"
#include <atomic>
#include <boost/asio/awaitable.hpp>
#include <boost/system/error_code.hpp>
#include <cstddef>
#include <memory>
#include <optional>
#include <span>
#include <utility>

namespace httplib::client
{
    class http1_frontend;

    /**
     * @brief HTTP/1 连接上的单个客户端请求/响应交换。
     *
     * 持有 picohttpparser 响应解析器与 request_serializer，并实现语义 client_exchange：
     * 业务侧只看到消息、语义请求体字节与语义响应体读取，不接触 HTTP/1 分帧、
     * 序列化器或 socket。线协议细节与超时/限速由 http1_frontend / 本类自行处理。
     * HTTP/2、HTTP/3 前端各自实现 client_exchange，不继承本类。
     */
    class http1_exchange final
        : public client_exchange
        , public std::enable_shared_from_this<http1_exchange>
    {
      public:
        explicit http1_exchange(std::shared_ptr<http1_frontend> frontend) noexcept;
        ~http1_exchange() override;

        http1_exchange(http1_exchange const&) = delete;
        http1_exchange& operator=(http1_exchange const&) = delete;

        // ---- client_exchange ----
        net::any_io_executor executor() const noexcept override;

        net::awaitable<void> write_request_head(httplib::http::request_message& msg,
                                                bool headers_only,
                                                boost::system::error_code& ec) override;
        net::awaitable<void> write_request_head_deferred(httplib::http::request_message& msg,
                                                         boost::system::error_code& ec) override;
        net::awaitable<void> write_request_body(net::const_buffer data,
                                                bool more,
                                                boost::system::error_code& ec) override;
        net::awaitable<void> write_request_body_batch(std::span<httplib::http::body_segment const> segments,
                                                      bool more,
                                                      boost::system::error_code& ec) override;
        void reset_request_writer() noexcept override;

        net::awaitable<void> read_response_head(httplib::http::method method, boost::system::error_code& ec) override;
        httplib::http::response_message& response_message() override;
        httplib::http::response_message const& response_message() const override;
        std::optional<std::uint64_t> response_content_length() const override;
        bool response_body_done() const override;
        net::awaitable<std::size_t> read_response_body(net::mutable_buffer buf, boost::system::error_code& ec) override;

        net::awaitable<void> reset_for_retry() override;
        void cancel() noexcept override;
        void release_request() noexcept override;
        void attach_response(std::shared_ptr<void> response_token) override;
        void finish_response() noexcept override;

      private:
        friend class http1_frontend;

        httplib::http::request_serializer& ensure_request_serializer(httplib::http::request_message& msg);

        net::awaitable<void> write_request_head_on_strand(httplib::http::request_message& msg,
                                                          bool headers_only,
                                                          boost::system::error_code& ec);
        net::awaitable<void> write_request_head_deferred_on_strand(httplib::http::request_message& msg,
                                                                   boost::system::error_code& ec);
        net::awaitable<void> write_request_body_on_strand(net::const_buffer data,
                                                          bool more,
                                                          boost::system::error_code& ec);
        net::awaitable<void> write_request_body_batch_on_strand(std::span<httplib::http::body_segment const> segments,
                                                                bool more,
                                                                boost::system::error_code& ec);
        /// 单步写出请求序列化器；@return 本次消费的字节数（出错或无需写出时为 0）。
        net::awaitable<std::size_t> write_some_on_strand(httplib::http::request_serializer& serializer,
                                                         boost::system::error_code& ec);

        net::awaitable<void> read_response_head_on_strand(httplib::http::method method, boost::system::error_code& ec);
        net::awaitable<std::size_t> read_response_body_on_strand(net::mutable_buffer buf,
                                                                 boost::system::error_code& ec);

        std::shared_ptr<http1_frontend> frontend_;

        /// picohttpparser 响应解析器（每次交换一个响应）。
        std::unique_ptr<httplib::http::response_parser> parser_;

        /// HTTP/1 请求序列化器，惰性绑定到当前请求消息。
        std::optional<httplib::http::request_serializer> request_serializer_;
        httplib::http::request_message* request_serializer_msg_ = nullptr;

        /// 头是否延迟到首个 body 批次一并写出。
        bool head_deferred_ = false;
        /// 本次请求是否已有字节成功写入连接（deferred 头下的死连接重试判定）。
        bool request_started_ = false;
        /// deferred 首写失败后是否已在本交换内重连重发过一次。
        bool request_retried_ = false;

        /// 单飞槽位身份（裸指针仅用于与前端槽位匹配，不拥有对象）。
        std::atomic<void const*> write_token_ { nullptr };
        std::atomic<void const*> read_token_ { nullptr };
    };
} // namespace httplib::client
