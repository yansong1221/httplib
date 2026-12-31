#pragma once
#include "httplib/http/form_data.hpp"
#include "httplib/server/server.hpp"
#include "util/snapshot_store.hpp"
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace httplib::server
{
    class router_impl;
    class trusted_proxies;

    /**
     * @brief 与具体线协议无关的服务器运行期上下文。
     *
     * 持有路由表后端、日志器、压缩/表单配置、限流/超时与可信代理等请求期只读配置。
     * HTTP/1、HTTP/2、HTTP/3 前端与 core::dispatcher 只依赖本接口，不依赖
     * http_server::impl 中的套接字、内核拓扑或 TLS 状态。
     *
     * 读侧全部无锁：低频更新走不可变快照或原子量，请求路径不产生引用计数流量。
     */
    class server_context
    {
      public:
        using logger_store = httplib::detail::snapshot_store<std::shared_ptr<spdlog::logger>>;
        using compress_store = httplib::detail::snapshot_store<http_server::compress_predicate>;
        using form_data_store = httplib::detail::snapshot_store<httplib::form_data::param>;

        explicit server_context(std::shared_ptr<router_impl> router_backend);
        ~server_context();

        server_context(server_context const&) = delete;
        server_context& operator=(server_context const&) = delete;

        router_impl& router_backend() noexcept;
        router_impl const& router_backend() const noexcept;
        std::shared_ptr<router_impl> const& router_backend_ptr() const noexcept;

        std::shared_ptr<spdlog::logger> shared_logger() const;
        spdlog::logger* get_logger() const noexcept;
        void set_logger(std::shared_ptr<spdlog::logger> logger);

        http_server::compress_predicate const& get_compress_predicate() const noexcept;
        void set_compress_content_types(http_server::compress_predicate predicate);

        httplib::form_data::param const* get_form_data_params() const noexcept;
        void set_form_data_params(httplib::form_data::param const& params);

        std::uint32_t header_limit() const noexcept;
        void set_header_limit(std::uint32_t limit);

        std::uint64_t body_limit() const noexcept;
        void set_body_limit(std::uint64_t limit);

        std::chrono::steady_clock::duration read_timeout() const noexcept;
        void set_read_timeout(std::chrono::steady_clock::duration dur);

        std::chrono::steady_clock::duration write_timeout() const noexcept;
        void set_write_timeout(std::chrono::steady_clock::duration dur);

        std::chrono::steady_clock::duration websocket_idle_timeout() const;
        void set_websocket_idle_timeout(std::chrono::steady_clock::duration dur);

        /// 整体替换可信代理集合。空列表表示不采信任何 X-Forwarded-For（默认）。
        /// 仅配置期可调用（与路由表相同，不与请求并发写）。
        void set_trusted_proxies(std::vector<std::string> const& cidrs);
        trusted_proxies const* get_trusted_proxies() const noexcept;

      private:
        std::shared_ptr<router_impl> router_backend_;

        std::shared_ptr<spdlog::logger> default_logger_;
        /// 三个互不相关的运行期可替换配置各自独立发布，读侧无锁且零引用计数。
        logger_store logger_;
        compress_store compress_;
        form_data_store form_data_;

        std::atomic<std::chrono::steady_clock::duration> read_timeout_ { std::chrono::seconds(30) };
        std::atomic<std::chrono::steady_clock::duration> write_timeout_ { std::chrono::seconds(30) };
        std::atomic<std::chrono::steady_clock::duration> websocket_idle_timeout_ {
            std::chrono::steady_clock::duration::zero()
        };
        std::atomic<std::uint32_t> header_limit_ = 65536;
        std::atomic<std::uint64_t> body_limit_ = 1024ULL * 1024 * 1024;

        /// 可信代理来源。默认空指针 = 不信任任何代理，请求只按 TCP 对端地址识别
        /// 客户端。仅配置期可替换，请求期直接读取裸指针，不产生引用计数流量。
        std::shared_ptr<trusted_proxies const> trusted_proxies_;
    };
} // namespace httplib::server
