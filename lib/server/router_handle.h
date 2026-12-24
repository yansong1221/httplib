#pragma once
#include "httplib/server/router.hpp"
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace httplib::server
{
    class router_impl;

    /// sub_router 句柄的 PIMPL 状态（router 继承它，不额外持有状态）。
    ///
    /// 根句柄没有组作用域（`scope_ == nullptr`）；group() 创建的子句柄持有一个
    /// group_scope，记录完整路径前缀、本层中间件与父作用域。句柄只弱引用路由表
    /// （router_impl），路由表由 http_server::impl 强持有；句柄过期后使用会抛
    /// std::logic_error。
    class sub_router::impl
    {
      public:
        struct middleware
        {
            std::function<net::awaitable<bool>(request&, response&)> before;
            std::function<net::awaitable<bool>(request&, response&)> after;
        };

        /// 一个 group() 作用域：完整前缀、本层中间件与父作用域。
        /// 路由在注册时捕获所在的 scope 链，请求期再读取各层中间件列表，
        /// 因此同一作用域内先注册路由、后调用 use() 也能生效且与注册顺序无关。
        struct group_scope
        {
            std::string prefix;
            std::vector<middleware> middlewares;
            std::shared_ptr<group_scope> parent;
        };

        impl(std::weak_ptr<router_impl> backend, std::shared_ptr<group_scope> scope)
            : backend_(std::move(backend))
            , scope_(std::move(scope))
        {
        }

        static router make_root(std::shared_ptr<router_impl> backend);

        std::shared_ptr<router_impl> require_backend() const;

        /// 当前作用域的完整前缀；根句柄返回空。
        std::string_view
        prefix() const noexcept
        {
            return scope_ ? std::string_view(scope_->prefix) : std::string_view {};
        }

        bool
        is_root() const noexcept
        {
            return !scope_;
        }

        std::weak_ptr<router_impl> backend_;
        std::shared_ptr<group_scope> scope_;
    };
} // namespace httplib::server
