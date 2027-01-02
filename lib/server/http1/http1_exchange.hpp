#pragma once
#include "http/serializer.h"
#include "httplib/forward.hpp"
#include "httplib/server/fwd.hpp"
#include "server/core/exchange.hpp"
#include <array>
#include <boost/system/error_code.hpp>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>

namespace httplib::http
{
    class request_parser;
}

namespace httplib::server
{
    class request;
    class response;
    class http1_session;

    /**
     * @brief HTTP/1 连接上的单个请求/响应交换。
     *
     * 持有 http::request_parser 与 response_serializer，并实现语义 http_exchange：
     * 业务侧只看到消息、语义请求体字节与语义响应写出，不接触 HTTP/1 分帧。
     * 延迟响应头、多段散列写等传输优化完全属于 HTTP/1 前端自身，不对协议无关接口暴露。
     * HTTP/2、HTTP/3 前端各自实现 http_exchange，不继承本类。
     */
    class http1_exchange : public http_exchange
    {
      public:
        explicit http1_exchange(http1_session& connection) noexcept;
        ~http1_exchange() override;

        http1_exchange(http1_exchange const&) = delete;
        http1_exchange& operator=(http1_exchange const&) = delete;

        /// 进入下一条 HTTP/1 请求：原地重启解析器，保留消息字段容量。
        void begin_request(std::pmr::memory_resource* arena, std::uint64_t header_limit, std::uint64_t body_limit);

        /// 连接收尾：释放解析器与序列化器状态（交换对象本身可被迟到的 request/response 引用）。
        void shutdown() noexcept;

        /// HTTP/1 前端内部访问（请求头解析与复用槽位共享同一解析器）。
        http::request_parser&
        parser() noexcept
        {
            return *parser_;
        }

        // ---- http_exchange ----
        net::any_io_executor executor() const noexcept override;
        trusted_proxies const* get_trusted_proxies() const override;
        httplib::http::request_message& request_message() override;
        httplib::http::request_message const& request_message() const override;
        std::optional<std::uint64_t> request_content_length() const override;
        bool request_body_done() const override;
        net::awaitable<std::size_t> read_request_body(net::mutable_buffer buf, boost::system::error_code& ec) override;
        net::awaitable<void> write_response_head(httplib::http::response_message& msg,
                                                 bool headers_only,
                                                 boost::system::error_code& ec) override;
        net::awaitable<void> write_response_head_deferred(httplib::http::response_message& msg,
                                                          boost::system::error_code& ec) override;
        net::awaitable<void> write_response_body(net::const_buffer data,
                                                 bool more,
                                                 boost::system::error_code& ec) override;
        net::awaitable<void> write_response_body_batch(std::span<httplib::http::body_segment const> segments,
                                                       bool more,
                                                       boost::system::error_code& ec) override;
        void reset_response_writer() noexcept override;

        // ---- HTTP/1 连接前端编排 ----
        enum class sync_write_status
        {
            fallback,
            done,
            resume,
        };

        /// 整响应同步写尝试：非 TLS 且走合并写快路径时直接同步完成，返回 done；需要异步
        /// 续写返回 resume（由 resume_write_after_partial 补完）；无法走快路径返回 fallback。
        sync_write_status try_write_response(request const& req, response& resp, boost::system::error_code& ec);
        net::awaitable<boost::system::error_code> resume_write_after_partial(response& resp);

        /// 异步整响应写；返回写错误（非空表示写失败，连接应关闭）。
        net::awaitable<boost::system::error_code> async_write(request const& req, response& resp);

      private:
        httplib::http::response_serializer& ensure_response_serializer(httplib::http::response_message& msg);
        /// 接续部分同步写：把已消费一半的 response_serializer 异步写完。
        net::awaitable<boost::system::error_code> resume_response_serializer();

        http1_session& connection_;

        /// HTTP/1 前端自己的请求解析器（picohttpparser + 当前请求消息）。
        std::unique_ptr<http::request_parser> parser_;

        /// HTTP/1 前端自己的响应序列化器，惰性绑定到当前 response 消息。
        std::optional<httplib::http::response_serializer> response_serializer_;
        httplib::http::response_message* response_serializer_msg_ = nullptr;

        /// 连接级响应通用头 wire 前缀（Server / Date），Date 每秒最多刷新一次。
        httplib::http::response_wire_prefix response_prefix_;
    };
} // namespace httplib::server
