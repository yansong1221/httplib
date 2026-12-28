#include "httplib/server/router.hpp"
#include "router_handle.h"
#include "router_impl.h"
#include <algorithm>
#include <exception>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace httplib::server
{
    namespace
    {
        std::string
        join_path_prefix(std::string_view prefix, std::string_view path)
        {
            if (prefix.empty())
            {
                return std::string(path);
            }
            if (path.empty())
            {
                return std::string(prefix);
            }
            if (path == "/")
            {
                std::string out(prefix);
                out.push_back('/');
                return out;
            }
            if (path.front() == '/')
            {
                std::string out(prefix);
                out.append(path);
                return out;
            }
            std::string out(prefix);
            out.push_back('/');
            out.append(path);
            return out;
        }

        /// 规范 group 前缀：去掉尾部 '/'，非空时补齐前导 '/'。
        /// "/" 与空串归一为空前缀（表示不追加前缀）。
        std::string
        normalize_group_prefix(std::string_view prefix)
        {
            std::string out(prefix);
            if (out.empty())
            {
                return out;
            }
            if (out.front() != '/')
            {
                out.insert(out.begin(), '/');
            }
            while (!out.empty() && out.back() == '/')
            {
                out.pop_back();
            }
            return out;
        }

        /// 前缀中不允许出现通配段（精确等于 "*" 的段），否则注册出的
        /// 路由会与组作用域语义混淆且无法可靠匹配子路由。
        bool
        has_wildcard_segment(std::string_view path)
        {
            std::size_t start = 0;
            while (start <= path.size())
            {
                auto end = path.find('/', start);
                if (end == std::string_view::npos)
                {
                    end = path.size();
                }
                if (path.substr(start, end - start) == "*")
                {
                    return true;
                }
                if (end == path.size())
                {
                    break;
                }
                start = end + 1;
            }
            return false;
        }
    } // namespace

    sub_router::impl&
    get_impl(sub_router& self)
    {
        return *self.impl_;
    }

    sub_router::impl const&
    get_impl(sub_router const& self)
    {
        return *self.impl_;
    }

    std::shared_ptr<router_impl>
    sub_router::impl::require_backend() const
    {
        auto locked = backend_.lock();
        if (!locked)
        {
            throw std::logic_error("httplib: router handle expired (http_server has been destroyed)");
        }
        return locked;
    }

    router
    sub_router::impl::make_root(std::shared_ptr<router_impl> backend)
    {
        return router(std::make_shared<impl>(std::weak_ptr<router_impl>(backend), nullptr));
    }

    sub_router::sub_router(std::shared_ptr<impl> state) : impl_(std::move(state)) {}

    router::router(std::shared_ptr<impl> state) : sub_router(std::move(state)) {}

    void
    sub_router::require_backend() const
    {
        (void)get_impl(*this).require_backend();
    }

    bool
    sub_router::is_root_scope() const
    {
        return !get_impl(*this).scope_;
    }

    void
    sub_router::append_middleware(coro_mw_handler_type before, coro_mw_handler_type after)
    {
        auto const& self = get_impl(*this);
        if (self.is_root())
        {
            self.require_backend()->use_impl(std::move(before), std::move(after));
            return;
        }
        self.scope_->middlewares.push_back(impl::middleware { std::move(before), std::move(after) });
    }

    sub_router::coro_exception_dispatch_type
    sub_router::make_exception_dispatch() const
    {
        auto backend = get_impl(*this).require_backend();
        std::weak_ptr<router_impl> weak = backend;
        return [weak](request& req, response& resp, std::exception_ptr eptr) mutable -> net::awaitable<bool>
        {
            if (auto locked = weak.lock())
            {
                co_return co_await locked->handle_exception(req, resp, eptr);
            }
            co_return false;
        };
    }

    sub_router::coro_http_handler_type
    sub_router::wrap_with_group(coro_http_handler_type inner) const
    {
        auto scope = get_impl(*this).scope_;
        if (!scope)
        {
            return inner;
        }

        std::vector<impl::group_scope const*> layers;
        for (auto* current = scope.get(); current; current = current->parent.get())
        {
            layers.push_back(current);
        }
        std::reverse(layers.begin(), layers.end());

        return [scope = std::move(scope),
                layers = std::move(layers),
                inner = std::move(inner)](request& req, response& resp) mutable -> net::awaitable<void>
        {
            bool ok = true;
            std::size_t entered_layers = 0;
            for (auto const* layer : layers)
            {
                ++entered_layers;
                for (auto const& middleware : layer->middlewares)
                {
                    if (!ok)
                    {
                        break;
                    }
                    ok = co_await middleware.before(req, resp);
                }
                if (!ok)
                {
                    break;
                }
            }

            std::exception_ptr eptr;
            if (ok)
            {
                try
                {
                    co_await inner(req, resp);
                }
                catch (...)
                {
                    eptr = std::current_exception();
                }
            }

            // after 从最内层已进入的组向最外层执行；即使 before 短路或 handler 抛错也会执行。
            bool after_ok = true;
            for (std::size_t index = entered_layers; index-- > 0;)
            {
                for (auto const& middleware : layers[index]->middlewares)
                {
                    if (!after_ok)
                    {
                        break;
                    }
                    after_ok = co_await middleware.after(req, resp);
                }
                if (!after_ok)
                {
                    break;
                }
            }

            if (eptr)
            {
                std::rethrow_exception(eptr);
            }
        };
    }

    sub_router
    sub_router::make_group_child(std::string_view prefix) const
    {
        auto const& self = get_impl(*this);
        (void)self.require_backend();

        auto normalized = normalize_group_prefix(prefix);
        if (has_wildcard_segment(normalized))
        {
            throw std::invalid_argument("httplib: router group prefix must not contain a '*' segment: "
                                        + std::string(prefix));
        }

        auto scope = std::make_shared<impl::group_scope>();
        scope->parent = self.scope_;
        scope->prefix = std::string(self.prefix());
        scope->prefix.append(normalized);
        return sub_router(std::make_shared<impl>(self.backend_, std::move(scope)));
    }

    void
    sub_router::register_http_handler(httplib::http::method method,
                                      std::string_view route,
                                      coro_http_handler_type handler,
                                      bool lazy)
    {
        auto backend = get_impl(*this).require_backend();
        if (lazy)
        {
            backend->set_lazy_http_handler_impl(method, route, std::move(handler));
        }
        else
        {
            backend->set_http_handler_impl(method, route, std::move(handler));
        }
    }

    void
    sub_router::register_sync_http_handler(httplib::http::method method,
                                           std::string_view route,
                                           sync_http_handler_type handler,
                                           bool lazy)
    {
        auto backend = get_impl(*this).require_backend();
        backend->set_sync_http_handler_impl(method, route, std::move(handler), lazy);
    }

    void
    sub_router::register_not_found_handler(coro_http_handler_type handler)
    {
        auto backend = get_impl(*this).require_backend();
        backend->set_not_found_handler_impl(std::move(handler));
    }

    void
    sub_router::register_exception_handler(coro_exception_handler_type handler)
    {
        auto backend = get_impl(*this).require_backend();
        backend->set_exception_handler_impl(std::move(handler));
    }

    void
    sub_router::register_ws_handler(std::string_view route,
                                    websocket_conn::coro_open_handler_type open_handler,
                                    websocket_conn::coro_message_handler_type message_handler,
                                    websocket_conn::coro_close_handler_type close_handler)
    {
        auto backend = get_impl(*this).require_backend();
        backend->set_ws_handler_impl(route,
                                     std::move(open_handler),
                                     std::move(message_handler),
                                     std::move(close_handler));
    }

    void
    sub_router::register_post_routing_handler(coro_http_handler_type handler)
    {
        auto backend = get_impl(*this).require_backend();
        backend->set_post_routing_handler_impl(std::move(handler));
    }

    std::string
    sub_router::join_key(std::string_view key) const
    {
        return join_path_prefix(get_impl(*this).prefix(), key);
    }

    mount_point_entry
    sub_router::apply_group_prefix(mount_point_entry entry) const
    {
        auto const prefix = get_impl(*this).prefix();
        if (!prefix.empty())
        {
            entry = entry.with_mount_point(join_path_prefix(prefix, entry.mount_point()));
        }
        return entry;
    }

} // namespace httplib::server
