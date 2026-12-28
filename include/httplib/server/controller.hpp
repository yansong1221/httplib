#pragma once
#include "httplib/http/enums.hpp"
#include "httplib/server/router.hpp"
#include "httplib/util/type_traits.hpp"
#include <string_view>
#include <type_traits>
#include <utility>

namespace httplib::server
{
    /**
     * @brief 控制器路由封装：把控制器实例与一个路由作用域绑定，简化成员函数 handler 注册。
     *
     * controller 持有 @ref sub_router 的副本与控制器实例的引用。通常由
     * @ref sub_router::group "group()" 得到的子作用域构造，这样控制器内注册的路由会自动
     * 继承组前缀与组中间件：
     *
     * ```cpp
     * user_controller ctrl{svc};
     * auto users = server.router().group("/api/users", auth_middleware{});
     * server::controller<user_controller> routes(users, ctrl);
     *
     * routes.get("/:id", &user_controller::get);
     * routes.post("/", &user_controller::create);
     * routes.del("/:id", &user_controller::remove);
     * ```
     *
     * 也可以直接传入根 @ref router；此时控制器方法上的路径不加前缀，`use()` 等同于全局中间件。
     *
     * @par handler 与所有权
     * handler 必须是 Controller 或其基类的成员函数指针，返回 `void` 或
     * `net::awaitable<void>` 均可；普通函数与协程都会由底层 `make_coro_handler` 归一化。
     * Controller 实例由调用方持有，必须比路由表（即 @ref http_server）活得久，框架不接管
     * 其生命周期。路由注册完成后销毁 controller 封装本身不会影响已经注册的路由。
     *
     * @par 配置阶段
     * 与 @ref sub_router 相同，所有注册操作必须在 @ref http_server::run "run()" 之前完成。
     * 底层路由表已销毁时，注册操作会由 `sub_router` 抛出 `std::logic_error`。
     */
    template <typename Controller>
    class controller
    {
        static_assert(!std::is_const_v<Controller>, "httplib: controller type must not be const");

      public:
        /**
         * @brief 绑定路由作用域与控制器实例。
         *
         * @param router 路由作用域句柄；传 @ref sub_router::group "group()" 返回值可使用组前缀
         *               与组中间件，传根 @ref router 则直接注册到根作用域。
         * @param instance 控制器实例；必须比路由表活得久，框架只保存指针。
         */
        controller(sub_router router, Controller& instance) noexcept : router_(std::move(router)), instance_(&instance)
        {
        }

        controller(controller const&) = default;
        controller& operator=(controller const&) = default;
        controller(controller&&) noexcept = default;
        controller& operator=(controller&&) noexcept = default;
        ~controller() = default;

        /// 返回底层路由作用域句柄，可用于注册 WebSocket、静态挂载点等非控制器路由。
        sub_router&
        router() noexcept
        {
            return router_;
        }

        /// @copydoc router()
        sub_router const&
        router() const noexcept
        {
            return router_;
        }

        /// 返回绑定的控制器实例。
        Controller&
        instance() const noexcept
        {
            return *instance_;
        }

        /**
         * @brief 在当前路由作用域注册 aspect，语义与 @ref sub_router::use "use()" 相同。
         *
         * 若绑定的是 `group()` 子作用域，只作用于该控制器及其子作用域；若绑定的是根
         * @ref router，则是全局中间件。
         */
        template <typename... Aspects>
        void
        use(Aspects&&... aspects)
        {
            router_.use(std::forward<Aspects>(aspects)...);
        }

        /**
         * @brief 注册控制器成员函数为指定一个或多个 HTTP 方法的 handler。
         *
         * 等价于 `router_.set_http_handler<M...>(key, handler, instance_, aspects...)`。
         * 尾随 aspect 只对这条路由生效。
         */
        template <httplib::http::method... M, typename Func, typename... Aspects>
            requires std::is_member_function_pointer_v<Func>
        void
        set_http_handler(std::string_view key, Func handler, Aspects&&... aspects)
        {
            require_controller_method<Func>();
            router_.template set_http_handler<M...>(key, handler, *instance_, std::forward<Aspects>(aspects)...);
        }

        /**
         * @brief 注册控制器成员函数为 lazy handler，语义同 @ref sub_router::set_lazy_http_handler。
         */
        template <httplib::http::method... M, typename Func, typename... Aspects>
            requires std::is_member_function_pointer_v<Func>
        void
        set_lazy_http_handler(std::string_view key, Func handler, Aspects&&... aspects)
        {
            require_controller_method<Func>();
            router_.template set_lazy_http_handler<M...>(key, handler, *instance_, std::forward<Aspects>(aspects)...);
        }

        /// @brief 注册 GET 成员函数 handler。
        template <typename Func, typename... Aspects>
            requires std::is_member_function_pointer_v<Func>
        void
        get(std::string_view key, Func handler, Aspects&&... aspects)
        {
            set_http_handler<httplib::http::method::get>(key, handler, std::forward<Aspects>(aspects)...);
        }

        /// @brief 注册 HEAD 成员函数 handler。
        template <typename Func, typename... Aspects>
            requires std::is_member_function_pointer_v<Func>
        void
        head(std::string_view key, Func handler, Aspects&&... aspects)
        {
            set_http_handler<httplib::http::method::head>(key, handler, std::forward<Aspects>(aspects)...);
        }

        /// @brief 注册 POST 成员函数 handler。
        template <typename Func, typename... Aspects>
            requires std::is_member_function_pointer_v<Func>
        void
        post(std::string_view key, Func handler, Aspects&&... aspects)
        {
            set_http_handler<httplib::http::method::post>(key, handler, std::forward<Aspects>(aspects)...);
        }

        /// @brief 注册 PUT 成员函数 handler。
        template <typename Func, typename... Aspects>
            requires std::is_member_function_pointer_v<Func>
        void
        put(std::string_view key, Func handler, Aspects&&... aspects)
        {
            set_http_handler<httplib::http::method::put>(key, handler, std::forward<Aspects>(aspects)...);
        }

        /// @brief 注册 PATCH 成员函数 handler。
        template <typename Func, typename... Aspects>
            requires std::is_member_function_pointer_v<Func>
        void
        patch(std::string_view key, Func handler, Aspects&&... aspects)
        {
            set_http_handler<httplib::http::method::patch>(key, handler, std::forward<Aspects>(aspects)...);
        }

        /// @brief 注册 DELETE 成员函数 handler（对应 `httplib::http::method::delete_`）。
        template <typename Func, typename... Aspects>
            requires std::is_member_function_pointer_v<Func>
        void
        del(std::string_view key, Func handler, Aspects&&... aspects)
        {
            set_http_handler<httplib::http::method::delete_>(key, handler, std::forward<Aspects>(aspects)...);
        }

        /// @brief 注册 OPTIONS 成员函数 handler。
        template <typename Func, typename... Aspects>
            requires std::is_member_function_pointer_v<Func>
        void
        options(std::string_view key, Func handler, Aspects&&... aspects)
        {
            set_http_handler<httplib::http::method::options>(key, handler, std::forward<Aspects>(aspects)...);
        }

      private:
        template <typename Func>
        static constexpr void
        require_controller_method() noexcept
        {
            static_assert(std::is_base_of_v<util::class_type_t<Func>, Controller>,
                          "httplib: controller handler must be a member function of Controller");
        }

        sub_router router_;
        Controller* instance_;
    };
} // namespace httplib::server
