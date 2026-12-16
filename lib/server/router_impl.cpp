#include "router_impl.h"
#include "beast_alias.hpp"
#include "enum_conv.hpp"
#include "path_segments.hpp"
#include "request_impl.hpp"
#include "response_impl.hpp"
#include <cstddef>
#include <exception>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace httplib::server
{

    namespace detail
    {

        /// 单条路由正则的长度上限。超长 pattern 既是编译期开销，也是匹配期开销。
        constexpr std::size_t regex_pattern_max = 256;

        /// 参与正则匹配的路径段长度上限。超长段直接判定为不匹配，
        /// 避免病态 pattern 在超长输入上做无意义的回溯。
        constexpr std::size_t regex_subject_max = 1024;

        /// 路由正则走 `std::regex`（回溯实现，非 RE2），而**被匹配的路径段完全由
        /// 请求方控制**。因此在注册阶段做一次准入检查，把「灾难性回溯」从请求期
        /// 挂死执行线程前移成启动期报错。
        ///
        /// 拒绝的结构（经典 ReDoS 形态）：
        /// - 量词嵌套：`(a+)+`、`(a*)*`、`(a{2,})+` …；
        /// - 被量词作用且内部含交替的分组：`(a|aa)+` …；
        /// - 上述结构被额外括号包裹：`((a+))+`、`(((a+)))+`、`((a|aa))+` …。
        ///
        /// 这是一层启发式防线，不等价于线性时间保证；未覆盖的形态（例如不带分组的
        /// 多重无界量词 `a*a*a*b`）由 regex_subject_max 限制最坏输入规模来兜底。
        bool
        has_redos_shape(std::string_view pattern)
        {
            // 每个分组内是否已出现「量词」或「交替」。
            std::vector<bool> groups;
            bool in_class = false;

            for (std::size_t i = 0; i < pattern.size(); ++i)
            {
                auto c = pattern[i];

                if (c == '\\')
                {
                    ++i; // 跳过被转义的字符
                    continue;
                }
                if (in_class)
                {
                    if (c == ']')
                    {
                        in_class = false;
                    }
                    continue;
                }

                switch (c)
                {
                    case '[':
                        in_class = true;
                        break;
                    case '(':
                        groups.push_back(false);
                        break;
                    case ')':
                    {
                        if (groups.empty())
                        {
                            // 括号不配对，交给 std::regex 报 std::regex_error。
                            return false;
                        }
                        // 必须显式取 bool：vector<bool>::back() 返回代理引用，
                        // 用 auto 承接会得到一个指向内部存储的悬垂代理。
                        bool const risky = groups.back();
                        groups.pop_back();
                        // 内层分组的风险必须向上传递：`((a+))+` 这类形态的危险量词
                        // 跟在外层分组之后，只看紧邻的 ')' 会漏检。
                        if (risky && !groups.empty())
                        {
                            groups.back() = true;
                        }
                        if (risky && i + 1 < pattern.size())
                        {
                            auto q = pattern[i + 1];
                            if (q == '*' || q == '+' || q == '{')
                            {
                                return true;
                            }
                        }
                        break;
                    }
                    case '|':
                    case '*':
                    case '+':
                    case '{':
                        if (!groups.empty())
                        {
                            groups.back() = true;
                        }
                        break;
                    default:
                        break;
                }
            }
            return false;
        }

        /// 单遍匹配在叶子处顺带收集 Allow；与原先第二遍收集完全同构。
        void
        collect_allows(router_impl::Node const* node, router_impl::allow_set& allows)
        {
            auto* resource = allows.get_allocator().resource();
            auto add = [&](std::string_view name)
            { allows.insert(httplib::detail::make_pmr_string(name, resource)); };

            for (auto const& entry : node->handlers)
            {
                auto name = to_string(httplib::detail::to_verb(entry.first));
                add(std::string_view(name.data(), name.size()));
            }
            if (node->ws_handler)
            {
                auto name = to_string(http::verb::get);
                add(std::string_view(name.data(), name.size()));
            }
        }

        void
        set_param(router_impl::param_map& params, std::string_view key, std::string_view value)
        {
            auto* resource = params.get_allocator().resource();
            if (auto it = params.find(key); it != params.end())
            {
                it->second.assign(value.data(), value.size());
                return;
            }
            params.emplace(httplib::detail::make_pmr_string(key, resource),
                           httplib::detail::make_pmr_string(value, resource));
        }

        void
        erase_param(router_impl::param_map& params, std::string_view key)
        {
            if (auto it = params.find(key); it != params.end())
            {
                params.erase(it);
            }
        }

    } // namespace detail

    router_impl::router_impl() : root_(std::make_unique<Node>()) {}

    void
    router_impl::set_http_handler_impl(method m, std::string_view key, coro_http_handler_type&& handler)
    {
        auto segments = detail::split_path_segments(key);
        auto node = insert(root_.get(), segments, 0);
        node->handlers[m] = http_handler_entry { std::move(handler), false };
    }

    router_impl::Node*
    router_impl::insert(Node* parent, std::vector<std::string_view> const& segments, size_t index)
    {
        if (index >= segments.size())
        {
            return parent;
        }

        auto const& seg = segments.at(index);

        if (segments.size() - 1 == index && seg == "*")
        {
            if (!parent->wildcard_children)
            {
                auto node = std::make_unique<Node>();
                node->key = seg;
                parent->wildcard_children = std::move(node);
            }
            return insert(parent->wildcard_children.get(), segments, index + 1);
        }

        if (!seg.empty() && seg.starts_with(":"))
        {
            auto iter
                = std::ranges::find_if(parent->param_children, [&](auto const& node) { return node->key == seg; });

            if (iter != parent->param_children.end())
            {
                return insert(iter->get(), segments, index + 1);
            }

            auto node = std::make_unique<Node>();
            node->key = seg;
            node->param_name = seg.substr(1);

            parent->param_children.push_back(std::move(node));
            return insert(parent->param_children.back().get(), segments, index + 1);
        }

        if (!seg.empty() && seg.front() == '{' && seg.back() == '}')
        {
            auto iter
                = std::ranges::find_if(parent->regex_children, [&](auto const& node) { return node->key == seg; });

            if (iter != parent->regex_children.end())
            {
                return insert(iter->get(), segments, index + 1);
            }

            std::string_view inside = seg.substr(1, seg.size() - 2);
            size_t pos = inside.find(':');
            if (pos == std::string_view::npos || pos == 0)
            {
                throw std::invalid_argument("httplib: regex route segment requires a parameter name: "
                                            + std::string(seg));
            }
            auto key = inside.substr(pos + 1);

            if (key.size() > detail::regex_pattern_max)
            {
                throw std::invalid_argument("httplib: route regex pattern is too long (limit "
                                            + std::to_string(detail::regex_pattern_max) + "): " + std::string(key));
            }
            if (detail::has_redos_shape(key))
            {
                throw std::invalid_argument("httplib: route regex pattern rejected, it may backtrack catastrophically "
                                            "(nested quantifier or quantified alternation): "
                                            + std::string(key));
            }

            auto node = std::make_unique<Node>();
            node->key = seg;
            node->param_name = inside.substr(0, pos);
            node->regex = std::regex(key.begin(), key.end());

            parent->regex_children.push_back(std::move(node));
            return insert(parent->regex_children.back().get(), segments, index + 1);
        }
        auto [iter, inserted] = parent->static_children.try_emplace(std::string(seg), nullptr);
        if (inserted)
        {
            iter->second = std::make_unique<Node>();
            iter->second->key = seg;
        }
        return insert(iter->second.get(), segments, index + 1);
    }

    // ---------------- 请求级派发 ----------------
    net::awaitable<bool>
    router_impl::dispatch(route_match&& match, request& req, response& resp) const
    {
        bool executed = true;
        for (auto& before : global_before_)
        {
            if (!co_await before(req, resp))
            {
                executed = false;
                break;
            }
        }

        std::exception_ptr eptr;
        if (executed)
        {
            try
            {
                if (match.node)
                {
                    get_impl(req).set_path_param(std::move(match.params));
                    auto iter = match.node->handlers.find(req.method());
                    if (iter != match.node->handlers.end())
                    {
                        co_await iter->second.handler(req, resp);
                    }
                }
                else
                {
                    if (!match.allows.empty())
                    {
                        std::string allow;
                        for (auto const& name : match.allows)
                        {
                            if (!allow.empty())
                            {
                                allow.push_back(',');
                            }
                            allow.append(name.data(), name.size());
                        }
                        resp.set(field::allow, allow);
                        resp.set_error_content(httplib::status::method_not_allowed);
                    }
                    else
                    {
                        resp.set_error_content(httplib::status::not_found);
                    }
                }
            }
            catch (...)
            {
                eptr = std::current_exception();
            }
        }

        // not-found 处理器不绑定「是否命中节点」：未命中路由、路由 handler / 静态挂载产出的
        // 404、以及 before 短路后留下的 404 都走这里。它在 global_after 之前执行，让 after
        // 看到最终响应体；已在流式写出后则不再介入。
        if (not_found_handler_ && resp.result() == httplib::status::not_found && !get_impl(resp).header_sent())
        {
            try
            {
                co_await not_found_handler_(req, resp);
            }
            catch (...)
            {
                eptr = std::current_exception();
            }
        }

        // 短路与异常都不跳过 after，语义与原先的 wrap_global 一致。
        for (auto& after : global_after_)
        {
            if (!co_await after(req, resp))
            {
                break;
            }
        }

        // post-routing 是最后一个全局钩子。它的异常同样绕过 exception handler。
        if (post_routing_handler_ && !get_impl(resp).header_sent())
        {
            try
            {
                co_await post_routing_handler_(req, resp);
            }
            catch (...)
            {
                eptr = std::current_exception();
            }
        }

        if (eptr)
        {
            std::rethrow_exception(eptr);
        }
        co_return executed;
    }

    void
    router_impl::use_impl(coro_mw_handler_type&& before, coro_mw_handler_type&& after)
    {
        global_before_.push_back(std::move(before));
        global_after_.push_back(std::move(after));
    }

    void
    router_impl::set_not_found_handler_impl(coro_http_handler_type&& handler)
    {
        not_found_handler_ = std::move(handler);
    }

    void
    router_impl::set_exception_handler_impl(coro_exception_handler_type&& handler)
    {
        exception_handler_ = std::move(handler);
    }

    net::awaitable<bool>
    router_impl::handle_exception(request& req, response& resp, std::exception_ptr eptr)
    {
        // 无论是否注册了用户处理器，都先收口成 500 并关闭 keep-alive：
        // after aspect 与之后上行的异常都能看到一个确定的错误响应。
        resp.keep_alive(false);
        resp.set_error_content(httplib::status::internal_server_error);

        if (!exception_handler_)
        {
            co_return false;
        }

        co_await exception_handler_(req, resp, eptr);
        co_return true;
    }

    void
    router_impl::set_ws_handler_impl(std::string_view path,
                                     websocket_conn::coro_open_handler_type&& open_handler,
                                     websocket_conn::coro_message_handler_type&& message_handler,
                                     websocket_conn::coro_close_handler_type&& close_handler)
    {
        auto segments = detail::split_path_segments(path);

        auto node = insert(root_.get(), segments, 0);

        ws_handler_entry entry;
        entry.open_handler = std::move(open_handler);
        entry.message_handler = std::move(message_handler);
        entry.close_handler = std::move(close_handler);
        node->ws_handler = std::move(entry);
    }

    std::optional<router_impl::ws_handler_entry>
    router_impl::query_ws_handler(request& req) const
    {
        auto const segments = get_impl(req).decoded_segments();

        auto params = httplib::detail::make_pmr_string_map<std::pmr::string>(get_impl(req).arena_resource());
        match_context ctx;
        auto node = match_nodes(root_.get(),
                                segments,
                                0,
                                params,
                                [&](Node const* node) { return node->ws_handler.has_value(); },
                                ctx);

        if (!node)
        {
            return std::nullopt;
        }

        return node->ws_handler;
    }
    net::awaitable<router_impl::route_match>
    router_impl::pre_routing(request& req) const
    {
        route_match result(get_impl(req).arena_resource());

        auto const segments = get_impl(req).decoded_segments();

        // allows 与命中判定合并为一遍：每个被访问的叶子先贡献 method，再由 handler
        // 决定是否继续。命中时允许集不再被使用，未命中时则已完整收集。
        match_context ctx;
        ctx.allows = &result.allows;
        result.node = match_nodes(root_.get(),
                                  segments,
                                  0,
                                  result.params,
                                  [&](Node const* node)
                                  {
                                      auto iter = node->handlers.find(req.method());

                                      if (iter != node->handlers.end())
                                      {
                                          result.lazy = iter->second.lazy;
                                          return true;
                                      }
                                      return false;
                                  },
                                  ctx);

        // 显式 move：避免协程按拷贝构造返回值，导致 pmr 容器按
        // polymorphic_allocator 的 SOCCC 退回默认堆资源。
        co_return std::move(result);
    }

    router_impl::Node const*
    router_impl::match_nodes(Node const* parent,
                             std::span<std::string const> segments,
                             size_t index,
                             param_map& params,
                             MatchHandlerType const& handler,
                             match_context& ctx)
    {
        if (!parent || ctx.exhausted)
        {
            return nullptr;
        }

        if (++ctx.steps > ctx.max_steps)
        {
            ctx.exhausted = true;
            return nullptr;
        }

        if (index == segments.size())
        {
            if (ctx.allows)
            {
                detail::collect_allows(parent, *ctx.allows);
            }
            return handler(parent) ? parent : nullptr;
        }

        auto const& seg = segments[index];
        Node const* matched = nullptr;

        // 1) static
        if (auto iter = parent->static_children.find(seg); iter != parent->static_children.end())
        {
            matched = match_nodes(iter->second.get(), segments, index + 1, params, handler, ctx);
        }

        // 2) regex
        if (!matched && !ctx.exhausted && seg.size() <= detail::regex_subject_max)
        {
            for (auto& child : parent->regex_children)
            {
                if (std::regex_match(seg.data(), seg.data() + seg.length(), child->regex))
                {
                    detail::set_param(params, child->param_name, seg);
                    matched = match_nodes(child.get(), segments, index + 1, params, handler, ctx);
                    if (matched || ctx.exhausted)
                    {
                        if (!matched)
                        {
                            detail::erase_param(params, child->param_name);
                        }
                        break;
                    }
                    detail::erase_param(params, child->param_name);
                }
            }
        }

        // 3) param
        if (!matched && !ctx.exhausted)
        {
            for (auto& child : parent->param_children)
            {
                detail::set_param(params, child->param_name, seg);
                matched = match_nodes(child.get(), segments, index + 1, params, handler, ctx);
                if (matched || ctx.exhausted)
                {
                    if (!matched)
                    {
                        detail::erase_param(params, child->param_name);
                    }
                    break;
                }
                detail::erase_param(params, child->param_name);
            }
        }

        // 4) wildcard
        if (!matched && !ctx.exhausted && parent->wildcard_children)
        {
            auto* resource = params.get_allocator().resource();
            auto rest = httplib::detail::make_pmr_string({}, resource);
            for (size_t i = index; i < segments.size(); ++i)
            {
                if (i != index)
                {
                    rest.push_back('/');
                }
                rest.append(segments[i].data(), segments[i].size());
            }
            params.insert_or_assign(httplib::detail::make_pmr_string("*", resource), std::move(rest));
            matched = match_nodes(parent->wildcard_children.get(), segments, segments.size(), params, handler, ctx);
            if (!matched || ctx.exhausted)
            {
                detail::erase_param(params, "*");
            }
        }

        return matched;
    }

    void
    router_impl::reset()
    {
        root_ = std::make_unique<Node>();
        post_routing_handler_ = nullptr;
        not_found_handler_ = nullptr;
        exception_handler_ = nullptr;
        global_before_.clear();
        global_after_.clear();
    }
    void
    router_impl::set_post_routing_handler_impl(coro_http_handler_type&& handler)
    {
        post_routing_handler_ = std::move(handler);
    }

    void
    router_impl::set_lazy_http_handler_impl(method m, std::string_view key, coro_http_handler_type&& handler)
    {
        auto segments = detail::split_path_segments(key);
        auto node = insert(root_.get(), segments, 0);
        node->handlers[m] = http_handler_entry { std::move(handler), true };
    }

} // namespace httplib::server
