#pragma once
#include "httplib/http/enums.hpp"
#include "httplib/server/router.hpp"
#include "httplib/util/string_hash.hpp"
#include "util/pmr_string_map.hpp"
#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <memory_resource>
#include <regex>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

namespace httplib::server
{

    namespace detail
    {
        /// 单次路由匹配的步数上界。树结构本身保证状态有限，该上界只兜底异常庞大的
        /// 路由表 / 病态重叠分支，避免请求期出现无界递归。
        constexpr std::size_t match_step_limit = 1u << 20;

        /// method 枚举的取值个数，供路由表按方法下标直接索引。
        inline constexpr std::size_t method_count = []() constexpr
        {
            std::size_t n = 0;
#define HTTPLIB_METHOD_COUNT(N, V, S) ++n;
            HTTPLIB_METHOD_TABLE(HTTPLIB_METHOD_COUNT)
#undef HTTPLIB_METHOD_COUNT
            return n;
        }();

        static_assert(method_count <= 64, "method bitmask cannot represent every method");
    } // namespace detail

    class router_impl
    {
      public:
        using coro_http_handler_type = std::function<net::awaitable<void>(request& req, response& resp)>;
        using coro_exception_handler_type
            = std::function<net::awaitable<void>(request& req, response& resp, std::exception_ptr eptr)>;
        using coro_mw_handler_type = std::function<net::awaitable<bool>(request& req, response& resp)>;

        router_impl();

        struct Node;

        using param_map = httplib::detail::pmr_string_map<std::pmr::string>;
        /// 方法集合位掩码：第 i 位表示 method 枚举值 i，零分配。
        using method_mask = std::uint64_t;

        /// 单次匹配结果。路径参数直接写入 request 自身的 path_params 容器，
        /// 不再在这里另建一份再整体搬移。
        struct route_match
        {
            method_mask allow_mask = 0;
            bool lazy = false;
            Node const* node = nullptr;
        };

        struct ws_handler_entry
        {
            websocket_conn::coro_open_handler_type open_handler;
            websocket_conn::coro_close_handler_type close_handler;
            websocket_conn::coro_message_handler_type message_handler;
        };
        struct http_handler_entry
        {
            coro_http_handler_type handler;
            /// 同步 handler 快速路径：无 aspect、无组中间件的 route 直接存成普通可调用对象，
            /// 请求期免去协程帧与 make_ready_awaitable 包装。
            std::function<void(request&, response&)> sync_handler;
            bool lazy = false;

            explicit
            operator bool() const noexcept
            {
                return static_cast<bool>(handler) || static_cast<bool>(sync_handler);
            }
        };

        struct Node
        {
            std::string key;
            std::string param_name;
            std::regex regex;

            /// 按 method 枚举下标直接索引，省掉每请求一次哈希查找。
            std::array<http_handler_entry, detail::method_count> handlers {};
            std::optional<ws_handler_entry> ws_handler;

            http_handler_entry&
            handler_slot(httplib::http::method m)
            {
                auto const idx = static_cast<std::size_t>(m);
                if (idx >= handlers.size())
                {
                    throw std::out_of_range("invalid HTTP method");
                }
                return handlers[idx];
            }

            http_handler_entry const*
            find_handler(httplib::http::method m) const
            {
                auto const idx = static_cast<std::size_t>(m);
                if (idx >= handlers.size() || !handlers[idx])
                {
                    return nullptr;
                }
                return &handlers[idx];
            }

            util::string_map<std::unique_ptr<Node>> static_children;
            std::vector<std::unique_ptr<Node>> param_children;
            std::vector<std::unique_ptr<Node>> regex_children;
            std::unique_ptr<Node> wildcard_children;
        };

        /// 单次匹配的 per-request 上下文；不得作为成员，路由表在请求期只读无锁。
        struct match_context
        {
            std::size_t steps = 0;
            std::size_t max_steps = detail::match_step_limit;
            bool exhausted = false;
            /// 非 null 时，未命中的叶子把其 method / WS GET 置入位掩码。
            method_mask* allow_mask = nullptr;
        };

        using MatchHandlerType = std::function<bool(Node const* node)>;

        /// 内部匹配原语。router_impl 本身是私有实现，公开仅为白盒回归；不影响公共 API。
        static Node const* match_nodes(Node const* node,
                                       std::span<std::string_view const> segments,
                                       size_t index,
                                       param_map& params,
                                       MatchHandlerType const& handler,
                                       match_context& ctx);

        std::optional<ws_handler_entry> query_ws_handler(request& req) const;

        route_match pre_routing(request& req) const;
        /// \return 后续 handler 是否被执行（false 表示被全局 before 短路，供 session 侧诊断）。
        net::awaitable<bool> dispatch(route_match&& match, request& req, response& resp) const;
        /// 无全局钩子/异常处理器且命中的是同步 handler 时直接同步执行，返回 true；
        /// 其余情况返回 false 由调用方回退协程 dispatch。
        bool try_dispatch_sync(route_match const& match, request& req, response& resp) const;

        void reset();

        void set_http_handler_impl(httplib::http::method m, std::string_view key, coro_http_handler_type&& handler);
        void set_sync_http_handler_impl(httplib::http::method m,
                                        std::string_view key,
                                        std::function<void(request&, response&)>&& handler,
                                        bool lazy);
        void set_not_found_handler_impl(coro_http_handler_type&& handler);
        void set_exception_handler_impl(coro_exception_handler_type&& handler);
        net::awaitable<bool> handle_exception(request& req, response& resp, std::exception_ptr eptr) const;
        void set_ws_handler_impl(std::string_view path,
                                 websocket_conn::coro_open_handler_type&& open_handler,
                                 websocket_conn::coro_message_handler_type&& message_handler,
                                 websocket_conn::coro_close_handler_type&& close_handler);
        void set_post_routing_handler_impl(coro_http_handler_type&& handler);
        void set_lazy_http_handler_impl(httplib::http::method m,
                                        std::string_view key,
                                        coro_http_handler_type&& handler);
        void use_impl(coro_mw_handler_type&& before, coro_mw_handler_type&& after);

      private:
        std::unique_ptr<Node> root_;

        // 这里刻意不加锁：路由表只在配置阶段（run 之前）写入，stop 时框架会在
        // 排空所有会话之后由控制协程调用 reset()。请求期只读，且每次请求的
        // pre_routing -> dispatch 之间不持有任何同步原语。详见
        // httplib::server::sub_router 的线程安全说明。
        coro_http_handler_type post_routing_handler_;
        coro_http_handler_type not_found_handler_;
        coro_exception_handler_type exception_handler_;

        std::vector<coro_mw_handler_type> global_before_;
        std::vector<coro_mw_handler_type> global_after_;

        // 内部函数
        static Node* insert(Node* node, std::vector<std::string_view> const& segments, size_t index);
    };
} // namespace httplib::server
