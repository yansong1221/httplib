#pragma once
#include "beast_alias.hpp"
#include "httplib/server/router.hpp"
#include "httplib/util/string_hash.hpp"
#include <boost/beast/http/verb.hpp>
#include <functional>
#include <memory>
#include <regex>
#include <set>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

namespace httplib::server
{

    class router_impl : public router
    {
      public:
        router_impl();

        coro_http_handler_type wrap_global(coro_http_handler_type&& handler) const;

        struct Node;

        struct route_match
        {
            std::set<std::string> allows;
            bool lazy = false;
            Node const* node = nullptr;
            util::string_map<std::string> params;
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
            bool lazy = false;
        };

        struct Node
        {
            std::string key;
            std::string param_name;
            std::regex regex;

            std::unordered_map<method, http_handler_entry> handlers;
            std::optional<ws_handler_entry> ws_handler;

            util::string_map<std::unique_ptr<Node>> static_children;
            std::vector<std::unique_ptr<Node>> param_children;
            std::vector<std::unique_ptr<Node>> regex_children;
            std::unique_ptr<Node> wildcard_children;
        };

        std::optional<ws_handler_entry> query_ws_handler(request& req) const;

        net::awaitable<route_match> pre_routing(request& req) const;
        net::awaitable<void> process_routing(route_match const& match, request& req, response& resp) const;
        net::awaitable<void> post_routing(request& req, response& resp) const;

        void reset();

      protected:
        void set_http_handler_impl(method m, std::string_view key, coro_http_handler_type&& handler) override;
        void set_not_found_handler_impl(coro_http_handler_type&& handler) override;
        void set_exception_handler_impl(coro_exception_handler_type&& handler) override;
        net::awaitable<bool> handle_exception(request& req, response& resp, std::exception_ptr eptr) override;
        void set_ws_handler_impl(std::string_view path,
                                 websocket_conn::coro_open_handler_type&& open_handler,
                                 websocket_conn::coro_message_handler_type&& message_handler,
                                 websocket_conn::coro_close_handler_type&& close_handler) override;
        void set_post_routing_handler_impl(coro_http_handler_type&& handler) override;
        void set_lazy_http_handler_impl(method m, std::string_view key, coro_http_handler_type&& handler) override;
        void use_impl(coro_mw_handler_type&& before, coro_mw_handler_type&& after) override;

      private:
        std::unique_ptr<Node> root_;

        // 这里刻意不加锁：路由表只在配置阶段（run 之前）写入，stop 时框架会在
        // 排空所有会话之后从 strand 上调用 reset()。请求期只读，且每次请求的
        // pre_routing -> process_routing 之间不持有任何同步原语。详见
        // httplib::server::router 的线程安全说明。
        coro_http_handler_type post_routing_handler_;
        coro_http_handler_type not_found_handler_;
        coro_exception_handler_type exception_handler_;

        std::vector<coro_mw_handler_type> global_before_;
        std::vector<coro_mw_handler_type> global_after_;

        // 内部函数
        static Node* insert(Node* node, std::vector<std::string_view> const& segments, size_t index);

        using MatchHandlerType = std::function<bool(Node const* node)>;

        Node const* match_nodes(Node const* node,
                                std::span<std::string const> segments,
                                size_t index,
                                util::string_map<std::string>& params,
                                MatchHandlerType const& handler) const;
    };
} // namespace httplib::server