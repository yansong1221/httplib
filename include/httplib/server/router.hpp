#pragma once
#include "httplib/export.hpp"
#include "httplib/forward.hpp"
#include "httplib/fs.hpp"
#include "httplib/http/headers.hpp"
#include "httplib/server/fwd.hpp"
#include "httplib/server/mount_point_entry.hpp"
#include "httplib/server/websocket_conn.hpp"
#include "httplib/util/type_traits.hpp"
#include <exception>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <type_traits>

namespace httplib::server
{
    /**
     * @brief 路由作用域句柄：把当前作用域内的 HTTP/WebSocket 路由注册到共享路由表，
     *        并承载全局与组中间件。
     *
     * @par 作用域句柄
     * sub_router 是共享同一张路由表的可拷贝值语义句柄，表示一个注册作用域：根作用域
     * 或 @ref group "group()" 创建的分组作用域。根作用域的公开句柄类型是派生类
     * @ref router。对子句柄的注册操作写回同一张路由表；句柄可保存、按值传给模块初始化
     * 函数，也可由 @ref group "group()" 直接返回。底层路由表由 http_server 持有，句柄
     * 只持弱引用，http_server 销毁后再使用句柄会抛 `std::logic_error`。
     *
     * @ref use "use()" 始终作用于当前作用域：在 @ref router 根句柄上调用是全局中间件，
     * 在 @ref group "group()" 子句柄上调用只作用于该子组及其子组（与注册顺序无关）。
     *
     * 根专属钩子（@ref router::set_http_not_found_handler "set_http_not_found_handler()"、
     * @ref router::set_exception_handler "set_exception_handler()"、
     * @ref router::set_post_routing_handler "set_post_routing_handler()"）只定义在
     * @ref router 上；子句柄类型 sub_router 没有这些接口，误用会在编译期失败。
     *
     * 子路由上的组中间件只作用于 HTTP 路由；WebSocket 路由只继承路径前缀。
     * 静态挂载点会同时加前缀并继承组中间件。
     *
     * @par 线程安全
     * 路由注册属于**配置阶段**，必须在 @ref http_server::run "run()" 之前由
     * 单一线程完成。内部**不做任何同步**：派发路径上的匹配与 handler 读取都是
     * 无锁的，服务运行期间调用下列任一方法属于未定义行为：
     *     - @ref use "use()" / @ref group "group()"
     *     - @ref set_http_handler "set_http_handler()" / @ref
     *       set_lazy_http_handler "set_lazy_http_handler()"
     *     - @ref set_ws_handler "set_ws_handler()"
     *     - @ref set_static_mount_point "set_static_mount_point()" /
     *       @ref set_connect_handler "set_connect_handler()"
     * 根句柄 @ref router 额外的全局钩子同样只能在配置阶段调用。
     *
     * @note 服务器停止时（@ref http_server::stop "stop()" 之后所有在途会话排空），
     *       框架会自动清空路由表。若同一个 @ref http_server 实例要再次
     *       @ref http_server::run "run()"，需在此之前重新注册路由。
     *
     * @par handler 使用窗口
     * 传给 @ref set_http_handler "set_http_handler()" / @ref
     * set_lazy_http_handler "set_lazy_http_handler()" 的 handler，以及全局切面
     * （@ref use "use()"），收到的 `request` / `response`（含 headers 视图、query_params、
     * lazy body reader 与 writer）只能在 handler 协程返回前用完：不得移入 detached /
     * 延迟协程，也不得在返回后继续读写。连接进入下一请求时会复用同一读取缓冲，
     * 跨窗口读写会与下一请求竞争。若需 handler 返回后继续推流，目前不支持，
     * 需 session 侧增加流结束握手。
     *
     * @par aspect 所有权
     * 每路由与全局 aspect 都在注册时按值拥有：rvalue 被 move，lvalue 被拷贝，
     * 因此调用方的局部对象在注册后即可析构。需要让多条路由共享同一个有状态、
     * 且不可拷贝的实例（如 `session_middleware`）时，传 `std::ref(instance)`
     * 显式借用——此时 `instance` 必须比句柄（以及路由表）活得久，框架无法在编译期检查。
     *
     * @par 路径匹配
     * 请求 path 先按原始字符串中的 '/' 分段，再对每段单独做百分号解码。因此
     * "%2F" 是段内容而不是段分隔符：`/api%2Fsecret` 不会命中 `/api/secret`。
     * 注册 key 使用解码后的字面文本（如 `/café`、`/a b`），不要写 `%XX` 转义。
     *
     * 同一层路径段的匹配优先级为 static > regex > param > wildcard；同类段之间
     * 按注册顺序。
     *
     * @par 路由 key 写法
     * key 按 '/' 分段，每段按以下规则解释：
     * - **字面段**：如 `users`、`café`、`a b`，按解码后的文本精确匹配。
     * - **命名参数**：`:name`，如 `/users/:id`，匹配该层任意单段（包括重复斜杠
     *   产生的空段）。
     * - **正则参数**：`{name:regex}`，如 `/regex/{id:^\d+$}`。冒号前是参数名，
     *   不能省略或为空；冒号后是 regex，对整个解码段做 `std::regex_match`
     *   （不是子串搜索）。pattern 最长 256 字符，带灾难性回溯形态的 pattern
     *   在注册期抛 `std::invalid_argument`；超过 1024 字符的段不参与正则匹配，
     *   但仍可能命中命名参数或通配段。
     * - **通配段**：`*`，只有作为 key 的最后一段时才是通配符，如 `/files/*`，
     *   匹配该层起的全部剩余段（至少一段）；出现在其它位置按字面段处理。
     *
     * 命名参数、正则参数与通配段的值均通过 @ref request::path_param "path_param()"
     * 读取（通配段的 key 是 `"*"`）。参数值是已解码文本，且同一路径上后匹配的
     * 同名参数会覆盖先写入的值；当路径/URL 或文件名使用前必须自行校验。
     */
    class HTTPLIB_API sub_router
    {
      public:
        class impl;

        sub_router(sub_router const&) = default;
        sub_router& operator=(sub_router const&) = default;
        sub_router(sub_router&&) noexcept = default;
        sub_router& operator=(sub_router&&) noexcept = default;
        ~sub_router() = default;

        /**
         * @brief 在当前作用域注册 aspect。
         *
         * 每个 aspect 可提供 `before(request&, response&)` 和/或 `after(request&, response&)`，
         * 返回 `bool` 或 `net::awaitable<bool>`。`before` 按注册顺序执行，返回 false 跳过
         * 路由 handler；`after` 在 handler 与异常处理器之后执行，即使短路或抛错也不会跳过，
         * 看到的是最终状态码与响应体。
         *
         * 在根句柄 @ref router 上调用时是全局中间件，对所有路由生效；在 @ref group "group()"
         * 创建的子句柄上调用时只作用于该子组及其子组（与注册顺序无关），不作用于根路由或
         * 其他组。
         *
         * @note 属于配置阶段，必须在 @ref http_server::run "run()" 之前调用。
         */
        template <typename... Aspects>
        void use(Aspects&&... asps);

        /**
         * @brief 创建带路径前缀与组中间件作用域的子作用域句柄。
         *
         * 变参都是组中间件 aspect，语义与所有权规则同 @ref use "use()"。返回的子句柄
         * 类型是 `sub_router`：其上的所有注册操作都会把组前缀拼到路径前面，并继承组
         * 中间件；在子句柄上再次调用 group() 可嵌套拼接前缀并叠加中间件。
         *
         * 前缀规则：去掉尾部 '/'、补齐前导 '/'；不允许前缀中出现 `*` 段（抛
         * `std::invalid_argument`）。组内注册 key 的拼接规则：
         * - `"/users"` → `"<prefix>/users"`
         * - `"/"` → `"<prefix>/"`
         * - `""` → `"<prefix>"`（组裸路径）
         *
         * 返回的子句柄可拷贝、按值保存；复制共享同一前缀与中间件作用域。句柄本身
         * 析构不会影响已注册路由的组中间件；底层路由表由 http_server 持有，句柄过期后
         * 使用会抛 `std::logic_error`。
         *
         * @return 对应子作用域的 `sub_router` 句柄。
         *
         * @note 属于配置阶段，必须在 @ref http_server::run "run()" 之前调用。
         */
        template <typename... Aspects>
        sub_router group(std::string_view prefix, Aspects&&... aspects);

        /**
         * @brief 为指定方法与路径注册 HTTP handler。
         *
         * handler 签名为 `void(request&, response&)` 或 `net::awaitable<void>(request&, response&)`。
         * 尾随的 aspect 只对这条路由生效，语义同 @ref use "use()"。可注册普通或
         * `set_lazy_http_handler` 的 lazy handler；两者的匹配规则一致。
         * key 的段写法见 sub_router 类注释中的「路由 key 写法」。
         *
         * @note 属于配置阶段，必须在 @ref http_server::run "run()" 之前调用。
         */
        template <typename Func, typename... Aspects>
        void set_http_handler(httplib::http::method method, std::string_view key, Func&& handler, Aspects&&... asps);

        /// @brief 一次为多个方法注册同一个 handler，等价于逐个调用单方法版本。
        template <httplib::http::method... method, typename Func, typename... Aspects>
        void
        set_http_handler(std::string_view key, Func handler, Aspects&&... asps)
        {
            static_assert(sizeof...(method) >= 1, "must set method");
            (set_http_handler(method, key, handler, std::forward<Aspects>(asps)...), ...);
        }
        /// @brief 注册成员函数指针形式的 handler，`owner` 必须比 router 活得久。
        template <httplib::http::method... method, typename Func, typename... Aspects>
            requires std::is_member_function_pointer_v<Func>
        void set_http_handler(std::string_view key, Func handler, util::class_type_t<Func>& owner, Aspects&&... asps);

        /**
         * @brief 注册 WebSocket handler。
         *
         * key 的段写法与 @ref set_http_handler "set_http_handler()" 相同。
         * 子句柄上注册时只继承路径前缀，组中间件不作用于 WebSocket。
         * close_handler 签名为 `f(weak_ptr, error_code)`，第二个参数是关闭错误码。
         */
        template <typename OpenFunc, typename MessageFunc, typename CloseFunc>
        void set_ws_handler(std::string_view key,
                            OpenFunc&& open_handler,
                            MessageFunc&& message_handler,
                            CloseFunc&& close_handler);

        /**
         * @brief 把本地目录挂载到 URL 前缀，提供 GET / HEAD 静态文件服务。
         *
         * 同时注册 `mount_point/*` 通配路径与不带尾斜杠的裸路径（裸路径 301 重定向到
         * 带斜杠形式）。`entry` 版本可配置目录索引、缓存与上传文件清理等细节。
         * 尾随 aspect 只作用于这条静态路由。在子路由句柄上挂载时，挂载点同样加组前缀
         * 并继承组中间件。
         *
         * @note 属于配置阶段，必须在 @ref http_server::run "run()" 之前调用。
         */
        template <typename... Aspects>
        void set_static_mount_point(std::string const& mount_point, fs::path const& dir, Aspects&&... asps);
        /// @copydoc set_static_mount_point
        template <typename... Aspects>
        void set_static_mount_point(mount_point_entry&& entry, Aspects&&... asps);

        /**
         * @brief 注册 lazy handler：框架不预先读完请求体，由 handler 自行流式读取。
         *
         * 签名与 @ref set_http_handler "set_http_handler()" 相同，区别是框架跳过
         * 自动 `read_body()`；需要 body 时通过 `request::read_body()` /
         * `read_some_body()` 按需消费。适合大文件或边读边处理。
         *
         * @note 属于配置阶段，必须在 @ref http_server::run "run()" 之前调用。
         */
        template <typename Func, typename... Aspects>
        void set_lazy_http_handler(httplib::http::method method, std::string_view key, Func&& handler, Aspects... asps);

        /// @brief 一次为多个方法注册同一个 lazy handler。
        template <httplib::http::method... method, typename Func, typename... Aspects>
        void
        set_lazy_http_handler(std::string_view key, Func handler, Aspects&&... asps)
        {
            static_assert(sizeof...(method) >= 1, "must set method");
            (set_lazy_http_handler(method, key, handler, std::forward<Aspects>(asps)...), ...);
        }
        /// @brief 注册成员函数指针形式的 lazy handler，`owner` 必须比 router 活得久。
        template <httplib::http::method... method, typename Func, typename... Aspects>
            requires std::is_member_function_pointer_v<Func>
        void set_lazy_http_handler(std::string_view key,
                                   Func handler,
                                   util::class_type_t<Func>& owner,
                                   Aspects&&... asps);

        /**
         * @brief 为 CONNECT 方法注册处理器，语义与普通 HTTP handler 一致。
         *
         * CONNECT 在路由表中是普通动词，共用匹配、中间件与异常管线。返回小于 300
         * 的状态码时升级为隧道任务，之后由 handler 负责两端字节转发。
         *
         * @note 属于配置阶段，必须在 @ref http_server::run "run()" 之前调用。
         */
        template <typename Func, typename... Aspects>
        void set_connect_handler(std::string_view key, Func&& handler, Aspects&&... asps);

      protected:
        using coro_http_handler_type = std::function<net::awaitable<void>(request& req, response& resp)>;
        using sync_http_handler_type = std::function<void(request& req, response& resp)>;
        using coro_exception_handler_type
            = std::function<net::awaitable<void>(request& req, response& resp, std::exception_ptr eptr)>;
        using coro_mw_handler_type = std::function<net::awaitable<bool>(request& req, response& resp)>;

        explicit sub_router(std::shared_ptr<impl> state);

        template <typename Func, typename... Aspects>
        coro_http_handler_type make_coro_http_handler(Func&& handler, Aspects&&... asps);

        void register_not_found_handler(coro_http_handler_type handler);
        void register_exception_handler(coro_exception_handler_type handler);
        void register_post_routing_handler(coro_http_handler_type handler);

      private:
        using coro_exception_dispatch_type
            = std::function<net::awaitable<bool>(request& req, response& resp, std::exception_ptr eptr)>;

        friend impl& get_impl(sub_router& self);
        friend impl const& get_impl(sub_router const& self);

        void require_backend() const;

        /// 当前句柄是否是根作用域（无组前缀 / 组中间件）。
        bool is_root_scope() const;

        template <typename Aspect>
        void add_middleware_aspect(Aspect&& aspect);

        void append_middleware(coro_mw_handler_type before, coro_mw_handler_type after);

        coro_exception_dispatch_type make_exception_dispatch() const;

        coro_http_handler_type wrap_with_group(coro_http_handler_type inner) const;

        sub_router make_group_child(std::string_view prefix) const;

        void register_http_handler(httplib::http::method method,
                                   std::string_view route,
                                   coro_http_handler_type handler,
                                   bool lazy);
        void register_sync_http_handler(httplib::http::method method,
                                        std::string_view route,
                                        sync_http_handler_type handler,
                                        bool lazy);
        void register_ws_handler(std::string_view route,
                                 websocket_conn::coro_open_handler_type open_handler,
                                 websocket_conn::coro_message_handler_type message_handler,
                                 websocket_conn::coro_close_handler_type close_handler);

        std::string join_key(std::string_view key) const;
        mount_point_entry apply_group_prefix(mount_point_entry entry) const;

        std::shared_ptr<impl> impl_;
    };

    /**
     * @brief 根作用域路由句柄。
     *
     * 继承 @ref sub_router 的全部作用域内注册能力：根句柄上的 @ref sub_router::use "use()"
     * 即全局中间件，@ref sub_router::group "group()" 创建带前缀与组中间件作用域的
     * `sub_router` 子句柄。此外额外提供只能在根作用域注册的全局钩子：
     * set_http_not_found_handler()、set_exception_handler()、set_post_routing_handler()。
     * 子句柄类型是 sub_router，不包含这些根钩子，误用会在编译期失败。
     *
     * 路由 key 写法、handler 使用窗口、aspect 所有权与线程安全约定见 @ref sub_router。
     */
    class HTTPLIB_API router : public sub_router
    {
      public:
        router(router const&) = default;
        router& operator=(router const&) = default;
        router(router&&) noexcept = default;
        router& operator=(router&&) noexcept = default;
        ~router() = default;

        /**
         * @brief 注册 404 处理器。
         *
         * 不绑定「是否命中路由」：未命中路由、以及路由 handler 自己产出 404 的请求
         * （静态挂载文件缺失、handler 显式设置 `http::status::not_found` 等）都会执行它。
         * 处理器在 global `after()` 之前运行，可改写响应体与状态；响应头已发送
         * （流式响应）时不再介入。405 等非 404 响应不会触发。
         *
         * 仅根句柄 router 提供；子句柄类型 sub_router 没有该接口。
         *
         * @note 与其它注册接口一样属于配置阶段，必须在 @ref http_server::run
         *       "run()" 之前调用。
         */
        template <typename Func, typename... Aspects>
        void set_http_not_found_handler(Func&& handler, Aspects&&... asps);

        /**
         * @brief 注册路由 handler 抛出异常时的兜底处理器。
         *
         * handler 形如 `void(request&, response&, std::exception_ptr)`，也可以是
         * 返回 `net::awaitable<void>` 的协程。它在路由 handler（含 lazy、静态挂载、
         * 404 处理器）抛出异常后被调用；框架会先把响应置为 500 并关闭 keep-alive，
         * 处理器可自由覆盖状态码与响应体。
         *
         * 需要区分异常类型时可 `std::rethrow_exception(eptr)` 后再捕获。若该处理器
         * 自身再次抛出，异常照旧上行，最终由框架记录日志并回 500。
         *
         * 异常会在 route aspect 的 `after()` 之前收口，因此 `after()` 在异常路径上
         * 仍会执行，并看到 500 或本处理器设置的最终状态。aspect 的 `before()` /
         * `after()` 自身、pre/post-routing 阶段抛出的异常不经过这里，仍由框架直接
         * 回 500。未注册时行为不变：记录日志并回 500。
         *
         * 仅对 HTTP 请求生效，WebSocket 不走这条管线。
         *
         * 仅根句柄 router 提供；子句柄类型 sub_router 没有该接口。
         *
         * @note 与其它注册接口一样属于配置阶段，必须在 @ref http_server::run
         *       "run()" 之前调用。
         */
        template <typename Func>
        void set_exception_handler(Func&& handler);

        /**
         * @brief 注册全局后置处理器，在路由 handler、404 处理器与全局 `after()` 之后执行。
         *
         * 是响应写出前的最后一个钩子，可统一改写状态码与响应体；响应头已发送
         * （流式响应）时不再介入。它的异常不经过 @ref set_exception_handler
         * "set_exception_handler()"，而是直接上行由框架回 500。
         *
         * 仅根句柄 router 提供；子句柄类型 sub_router 没有该接口。
         *
         * @note 属于配置阶段，必须在 @ref http_server::run "run()" 之前调用。
         */
        template <typename Func>
        void set_post_routing_handler(Func&& handler);

      private:
        explicit router(std::shared_ptr<impl> state);

        friend class sub_router;
    };

} // namespace httplib::server

#include "httplib/server/router.inl"
