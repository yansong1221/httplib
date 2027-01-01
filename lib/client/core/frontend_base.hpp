#pragma once
#include "client/core/connection.hpp"
#include "client/core/frontend.hpp"
#include <atomic>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/use_future.hpp>
#include <cstddef>
#include <future>
#include <memory>
#include <string_view>

namespace httplib::client
{
    /**
     * @brief 客户端协议前端的公共基类：委托共享连接并维护 lazy writer 计数。
     *
     * 各前端（http1 / http2 / 协议选择器 / http3）共用同一套逻辑端点标识、存活探测、
     * 关闭、限速与 writer 计数实现，差异只留在各自的 has_active_session() /
     * begin_exchange() / 自定义 async_close() 等覆盖里。
     *
     * @tparam Derived 具体前端类型；同时提供 enable_shared_from_this<Derived> 语义，
     *         使派生类中的 shared_from_this() 仍返回具体类型。
     * @tparam Connection 共享连接类型；默认 TCP/TLS 的 client_connection，
     *         HTTP/3 前端传入 quic_connection（两者暴露同一组端点方法）。
     */
    template <typename Derived, typename Connection = client_connection>
    class client_frontend_base
        : public client_frontend
        , public std::enable_shared_from_this<Derived>
    {
      public:
        net::any_io_executor
        executor() const noexcept override
        {
            return connection_->executor();
        }

        std::shared_ptr<client_config> const&
        config() const noexcept override
        {
            return config_;
        }

        std::string_view
        host() const noexcept override
        {
            return connection_->host();
        }

        std::string_view
        host_value() const noexcept override
        {
            return connection_->host_value();
        }

        uint16_t
        port() const noexcept override
        {
            return connection_->port();
        }

        httplib::url::scheme
        scheme() const noexcept override
        {
            return connection_->scheme();
        }

        bool
        is_open() const override
        {
            return connection_->is_open();
        }

        net::awaitable<bool>
        async_is_alive() const override
        {
            co_return co_await connection_->async_is_alive();
        }

        net::awaitable<void>
        async_close() override
        {
            co_await connection_->async_close();
        }

        std::future<void>
        close() override
        {
            return net::co_spawn(
                connection_->executor(),
                [self = static_cast<Derived*>(this)->shared_from_this()]() -> net::awaitable<void>
                {
                    co_await self->async_close();
                    co_return;
                },
                net::use_future);
        }

        void
        apply_rate_limits() const override
        {
            connection_->apply_rate_limits();
        }

        void
        add_writer() noexcept override
        {
            ++live_writers_;
        }

        void
        remove_writer() noexcept override
        {
            if (live_writers_.load() > 0)
            {
                --live_writers_;
            }
        }

      protected:
        explicit client_frontend_base(std::shared_ptr<Connection> connection)
            : connection_(std::move(connection))
            , config_(connection_->config())
        {
        }

        std::shared_ptr<Connection> connection_;
        std::shared_ptr<client_config> config_;
        /// 存活的 lazy writer 数（含从未发送、已完成交换的空闲 writer）。
        std::atomic<std::size_t> live_writers_ { 0 };
    };
} // namespace httplib::client
