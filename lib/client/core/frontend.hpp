#pragma once
#include "client/core/config.hpp"
#include "client/core/exchange.hpp"
#include "httplib/forward.hpp"
#include "httplib/url/scheme.hpp"
#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/awaitable.hpp>
#include <boost/system/error_code.hpp>
#include <cstdint>
#include <future>
#include <memory>
#include <string_view>

namespace httplib::client
{
    /**
     * @brief 客户端协议前端：负责连接、协议协商、交换分配与连接级生命周期。
     *
     * http_client::impl 只保留逻辑端点配置与跨请求策略（重定向 / 重试 / 下载），
     * 所有线协议细节归各自前端：
     *   - HTTP/1 前端：单连接单飞，同一时刻一个交换；
     *   - HTTP/2 / HTTP/3 前端：连接复用、多路流并发、流控与重置，每请求独立交换。
     *
     * 前端的并发能力由 begin_exchange() 的裁决表达：无法新建交换时返回
     * error::already_in_use。
     */
    class client_frontend
    {
      public:
        virtual ~client_frontend() = default;

        /// 前端串行执行器（HTTP/1 为连接 strand）。
        virtual net::any_io_executor executor() const noexcept = 0;

        /// 与 impl 共享的运行期配置。
        virtual std::shared_ptr<client_config> const& config() const noexcept = 0;

        // ---- 逻辑端点标识（策略层生成 Host 头 / 重定向同源判定）----

        virtual std::string_view host() const noexcept = 0;
        virtual std::string_view host_value() const noexcept = 0;
        virtual uint16_t port() const noexcept = 0;
        virtual httplib::url::scheme scheme() const noexcept = 0;

        // ---- 连接生命周期 ----

        virtual bool is_open() const = 0;
        virtual bool has_active_session() const = 0;
        virtual net::awaitable<bool> async_is_alive() const = 0;
        virtual net::awaitable<void> async_close() = 0;
        virtual std::future<void> close() = 0;

        /// 把配置中的读写限速应用到当前活动连接。
        virtual void apply_rate_limits() const = 0;

        // ---- lazy writer 占用计数 ----

        /// writer 存活期间连接不能被归还连接池（即使尚未发送）。
        virtual void add_writer() noexcept = 0;
        virtual void remove_writer() noexcept = 0;

        /// 开始一次新交换。writer_token 非空表示 lazy writer 占用写槽位；
        /// 为空表示 eager 请求，以返回的交换对象自身作为写槽位 token。
        /// 前端单飞已满或上一条响应体未读完时返回 error::already_in_use。
        virtual net::awaitable<std::shared_ptr<client_exchange>> begin_exchange(std::shared_ptr<void> writer_token,
                                                                                boost::system::error_code& ec)
            = 0;
    };
} // namespace httplib::client
