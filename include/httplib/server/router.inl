#pragma once
#include "httplib/server/fwd.hpp"
#include "httplib/util/misc.hpp"
#include <exception>
#include <functional>
#include <string>
#include <tuple>
#include <utility>

namespace httplib::server
{

    namespace detail
    {

        template <class, class = void>
        struct has_before : std::false_type
        {
        };

        template <class T>
        struct has_before<
            T,
            std::void_t<decltype(std::declval<T>().before(std::declval<request&>(), std::declval<response&>()))>>
            : std::true_type
        {
        };

        template <class, class = void>
        struct has_after : std::false_type
        {
        };

        template <class T>
        struct has_after<
            T,
            std::void_t<decltype(std::declval<T>().after(std::declval<request&>(), std::declval<response&>()))>>
            : std::true_type
        {
        };

        template <class T>
        constexpr bool has_before_v = has_before<T>::value;

        /// aspect 通过 std::ref / std::cref 传入时是借用；其余按值拥有。
        template <typename T>
        struct is_reference_wrapper : std::false_type
        {
        };
        template <typename T>
        struct is_reference_wrapper<std::reference_wrapper<T>> : std::true_type
        {
        };

        /// 取出真正的 aspect 对象：reference_wrapper 解包，其余原样返回。
        template <typename T>
        decltype(auto)
        unwrap_aspect(T& aspect)
        {
            if constexpr (is_reference_wrapper<std::decay_t<T>>::value)
            {
                return aspect.get();
            }
            else
            {
                return (aspect);
            }
        }

        /// 注册期接管 aspect 的所有权：rvalue 移入，lvalue 拷贝入。
        ///
        /// 需要共享同一个有状态、不可拷贝的实例时，调用方应显式传 std::ref(instance)，
        /// 并保证 instance 的寿命长于 router——这条约束无法在编译期检查。
        template <typename T>
        std::shared_ptr<std::decay_t<T>>
        own_aspect(T&& aspect)
        {
            static_assert(std::is_constructible_v<std::decay_t<T>, T&&>,
                          "aspect is owned by value: pass std::ref(instance) to borrow a non-copyable "
                          "stateful aspect, and keep instance alive longer than the router");
            return std::make_shared<std::decay_t<T>>(std::forward<T>(aspect));
        }

        template <class T>
        constexpr bool has_after_v = has_after<T>::value;

        template <typename T>
        net::awaitable<void>
        do_before(T& aspect, request& req, response& resp, bool& ok)
        {
            if constexpr (has_before_v<T>)
            {
                if (!ok)
                {
                    co_return;
                }
                using return_type = std::decay_t<decltype(aspect.before(req, resp))>;
                if constexpr (util::is_awaitable_v<return_type>)
                {
                    ok = co_await aspect.before(req, resp);
                }
                else
                {
                    ok = aspect.before(req, resp);
                }
            }
            co_return;
        }

        template <typename T>
        net::awaitable<void>
        do_after(T& aspect, request& req, response& resp, bool& ok)
        {
            if constexpr (has_after_v<T>)
            {
                if (!ok)
                {
                    co_return;
                }
                using return_type = std::decay_t<decltype(aspect.after(req, resp))>;
                if constexpr (util::is_awaitable_v<return_type>)
                {
                    ok = co_await aspect.after(req, resp);
                }
                else
                {
                    ok = aspect.after(req, resp);
                }
            }
            co_return;
        }

    } // namespace detail

    template <typename... Aspects>
    void
    sub_router::use(Aspects&&... asps)
    {
        require_backend();
        (add_middleware_aspect(std::forward<Aspects>(asps)), ...);
    }

    template <typename... Aspects>
    sub_router
    sub_router::group(std::string_view prefix, Aspects&&... aspects)
    {
        auto child = make_group_child(prefix);
        (child.add_middleware_aspect(std::forward<Aspects>(aspects)), ...);
        return child;
    }

    template <typename Aspect>
    void
    sub_router::add_middleware_aspect(Aspect&& aspect)
    {
        auto owned = detail::own_aspect(std::forward<Aspect>(aspect));
        coro_mw_handler_type before = [owned](request& req, response& resp) mutable -> net::awaitable<bool>
        {
            bool ok = true;
            co_await detail::do_before(detail::unwrap_aspect(*owned), req, resp, ok);
            co_return ok;
        };
        coro_mw_handler_type after = [owned](request& req, response& resp) mutable -> net::awaitable<bool>
        {
            bool ok = true;
            co_await detail::do_after(detail::unwrap_aspect(*owned), req, resp, ok);
            co_return ok;
        };
        append_middleware(std::move(before), std::move(after));
    }

    template <typename Func, typename... Aspects>
    sub_router::coro_http_handler_type
    sub_router::make_coro_http_handler(Func&& handler, Aspects&&... asps)
    {
        require_backend();
        auto dispatch = make_exception_dispatch();
        auto coro_handler = util::make_coro_handler(std::forward<Func>(handler));

        coro_http_handler_type core_handler;
        if constexpr (sizeof...(Aspects) > 0)
        {
            // 注册即拥有：与 sub_router::use() 一致，rvalue 移入、lvalue 拷贝入 shared_ptr。
            // 不能存 T&——传 lvalue 时闭包会长期持有调用方栈对象的地址。
            // 需要共享不可拷贝的有状态实例时用 std::ref(instance) 显式借用。
            auto aspects = std::make_tuple(detail::own_aspect(std::forward<Aspects>(asps))...);

            core_handler = [dispatch,
                            coro_handler = std::move(coro_handler),
                            aspects = std::move(aspects)](request& req, response& resp) mutable -> net::awaitable<void>
            {
                bool ok = true;

                co_await std::apply(
                    [&](auto&... aspect) -> net::awaitable<void>
                    { ((co_await detail::do_before(detail::unwrap_aspect(*aspect), req, resp, ok)), ...); },
                    aspects);

                std::exception_ptr eptr;
                if (ok)
                {
                    try
                    {
                        co_await coro_handler(req, resp);
                    }
                    catch (...)
                    {
                        eptr = std::current_exception();
                    }
                }

                // 异常先收口成响应（默认 500 或用户注册的处理器），再执行 after，
                // 这样 after 看到的是最终状态码与响应体。
                if (eptr)
                {
                    try
                    {
                        if (co_await dispatch(req, resp, eptr))
                        {
                            eptr = nullptr;
                        }
                    }
                    catch (...)
                    {
                        eptr = std::current_exception();
                    }
                }

                // after 不因 handler 或异常处理器抛错而跳过。
                ok = true;
                co_await std::apply(
                    [&](auto&... aspect) -> net::awaitable<void>
                    { ((co_await detail::do_after(detail::unwrap_aspect(*aspect), req, resp, ok)), ...); },
                    aspects);

                if (eptr)
                {
                    std::rethrow_exception(eptr);
                }
            };
        }
        else
        {
            core_handler
                = [dispatch, coro_handler = std::move(coro_handler)](request& req,
                                                                     response& resp) mutable -> net::awaitable<void>
            {
                std::exception_ptr eptr;
                try
                {
                    co_await coro_handler(req, resp);
                }
                catch (...)
                {
                    eptr = std::current_exception();
                }

                // 用户注册了异常处理器就交由此处收尾；否则保持原行为，异常上行到
                // session 统一回 500。
                if (eptr && !co_await dispatch(req, resp, eptr))
                {
                    std::rethrow_exception(eptr);
                }
            };
        }

        return wrap_with_group(std::move(core_handler));
    }

    /// 无切面、根作用域的同步处理器可绕过协程包装，由 dispatcher 直接调用；
    /// 其余形态仍走完整的 coro_handler 管线。
    template <typename Func, typename... Aspects>
    std::function<void(request&, response&)>
    sub_router::make_direct_http_handler(Func const& handler)
    {
        using return_type = typename util::function_traits<Func>::return_type;
        if constexpr (sizeof...(Aspects) != 0
                      || util::is_awaitable_v<return_type> || !std::is_copy_constructible_v<Func>)
        {
            return {};
        }
        else if (!is_root_scope())
        {
            return {};
        }
        else
        {
            return [handler](request& req, response& resp) { (void)std::invoke(handler, req, resp); };
        }
    }

    template <typename Func, typename... Aspects>
    void
    sub_router::set_http_handler(httplib::http::method method, std::string_view key, Func&& handler, Aspects&&... asps)
    {
        require_backend();
        auto route = join_key(key);
        auto direct = make_direct_http_handler<std::decay_t<Func>, Aspects...>(handler);
        auto wrapped = make_coro_http_handler(std::forward<Func>(handler), std::forward<Aspects>(asps)...);
        register_http_handler(method, route, std::move(wrapped), false, std::move(direct));
    }

    template <httplib::http::method... method, typename Func, typename... Aspects>
        requires std::is_member_function_pointer_v<Func>
    void
    sub_router::set_http_handler(std::string_view key, Func handler, util::class_type_t<Func>& owner, Aspects&&... asps)
    {
        auto bound = [handler, &owner](request& req, response& resp) -> decltype(auto)
        { return std::invoke(handler, owner, req, resp); };
        set_http_handler<method...>(key, std::move(bound), std::forward<Aspects>(asps)...);
    }

    template <httplib::http::method... method, typename Func, typename... Aspects>
        requires std::is_member_function_pointer_v<Func>
    void
    sub_router::set_lazy_http_handler(std::string_view key,
                                      Func handler,
                                      util::class_type_t<Func>& owner,
                                      Aspects&&... asps)
    {
        auto bound = [handler, &owner](request& req, response& resp) -> decltype(auto)
        { return std::invoke(handler, owner, req, resp); };
        set_lazy_http_handler<method...>(key, std::move(bound), std::forward<Aspects>(asps)...);
    }

    template <typename Func, typename... Aspects>
    void
    router::set_http_not_found_handler(Func&& handler, Aspects&&... asps)
    {
        auto wrapped = make_coro_http_handler(std::forward<Func>(handler), std::forward<Aspects>(asps)...);
        register_not_found_handler(std::move(wrapped));
    }

    template <typename Func>
    void
    router::set_exception_handler(Func&& handler)
    {
        register_exception_handler(util::make_coro_handler(std::forward<Func>(handler)));
    }

    template <typename OpenFunc, typename MessageFunc, typename CloseFunc>
    void
    sub_router::set_ws_handler(std::string_view key,
                               OpenFunc&& open_handler,
                               MessageFunc&& message_handler,
                               CloseFunc&& close_handler)
    {
        require_backend();
        auto route = join_key(key);
        register_ws_handler(route,
                            util::make_coro_handler(std::forward<OpenFunc>(open_handler)),
                            util::make_coro_handler(std::forward<MessageFunc>(message_handler)),
                            util::make_coro_handler(std::forward<CloseFunc>(close_handler)));
    }

    template <typename... Aspects>
    void
    sub_router::set_static_mount_point(std::string const& mount_point, fs::path const& dir, Aspects&&... asps)
    {
        set_static_mount_point(mount_point_entry(mount_point, dir), std::forward<Aspects>(asps)...);
    }
    template <typename... Aspects>
    void
    sub_router::set_static_mount_point(mount_point_entry&& entry, Aspects&&... asps)
    {
        require_backend();
        entry = apply_group_prefix(std::move(entry));

        // 挂载点本身（不带尾斜杠）也要注册：只注册 "/mount/*" 时，GET /mount
        // 不会命中静态处理器，若用户另有全局兜底路由（例如 OPTIONS "/*"），
        // 路由会把它判成 405 而不是进入静态目录。裸路径由 mount_point_entry
        // 统一 301 到带尾斜杠的形式。
        std::string base = entry.mount_point();
        while (base.size() > 1 && base.back() == '/')
        {
            base.pop_back();
        }
        bool const is_root = base.empty() || base == "/";
        std::string const wildcard_key = is_root ? "/*" : base + "/*";

        // 同一个 entry 同时服务裸挂载点与通配路径；aspects 只构造一次，
        // 否则 rvalue aspect 会在第一次注册时被移走，第二次拿到 moved-from 对象。
        auto handler = make_coro_http_handler([entry = std::move(entry)](request& req, response& resp) -> void
                                              { entry(req, resp); },
                                              std::forward<Aspects>(asps)...);

        auto register_handler = [&](httplib::http::method m, std::string_view route)
        {
            auto copy = handler;
            register_http_handler(m, route, std::move(copy), false);
        };

        register_handler(httplib::http::method::get, wildcard_key);
        register_handler(httplib::http::method::head, wildcard_key);
        if (!is_root)
        {
            register_handler(httplib::http::method::get, base);
            register_handler(httplib::http::method::head, base);
        }
    }
    template <typename Func>
    void
    router::set_post_routing_handler(Func&& handler)
    {
        register_post_routing_handler(util::make_coro_handler(std::forward<Func>(handler)));
    }

    template <typename Func, typename... Aspects>
    void
    sub_router::set_connect_handler(std::string_view key, Func&& handler, Aspects&&... asps)
    {
        // CONNECT 只是路由表中的一个普通动词：与其它 HTTP 方法共用注册/匹配/中间件管线。
        set_http_handler(httplib::http::method::connect,
                         key,
                         std::forward<Func>(handler),
                         std::forward<Aspects>(asps)...);
    }

    template <typename Func, typename... Aspects>
    void
    sub_router::set_lazy_http_handler(httplib::http::method method,
                                      std::string_view key,
                                      Func&& handler,
                                      Aspects... asps)
    {
        require_backend();
        auto route = join_key(key);
        auto direct = make_direct_http_handler<std::decay_t<Func>, Aspects...>(handler);
        auto wrapped = make_coro_http_handler(std::forward<Func>(handler), std::forward<Aspects>(asps)...);
        register_http_handler(method, route, std::move(wrapped), true, std::move(direct));
    }

} // namespace httplib::server
