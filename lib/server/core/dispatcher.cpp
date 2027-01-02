#include "dispatcher.hpp"
#include "debug_timer.hpp"
#include "httplib/server/response.hpp"
#include "httplib/util/string_util.hpp"
#include "server/core/exchange.hpp"
#include "server/core/server_context.hpp"
#include "server/request_impl.hpp"
#include "server/response_impl.hpp"
#include "util/logging.hpp"
#include <boost/asio/co_spawn.hpp>
#include <boost/system/error_code.hpp>
#include <exception>

namespace httplib::server
{
    dispatcher::dispatcher(server_context& context) noexcept : context_(&context) {}

    bool
    dispatcher::try_dispatch_direct(request& req, response& resp)
    {
        auto& ctx = *context_;
        auto& router = ctx.router_backend();
        if (!router.can_direct_dispatch())
        {
            return false;
        }
        auto const match = router.pre_routing(req);
        if (!match.node || match.lazy)
        {
            return false;
        }
        if (util::iequals(req[http::field::expect], "100-continue"))
        {
            return false;
        }
        auto const* entry = match.node->find_handler(req.method());
        if (!entry || !entry->direct || !get_impl(req).try_store_empty_body())
        {
            return false;
        }

        auto* logger = ctx.get_logger();
        try
        {
            entry->direct(req, resp);
        }
        catch (std::exception const& e)
        {
            LOG_ERROR(logger, "exception in handler for {} {}: {}", req.method_string(), req.target(), e.what());
            resp.keep_alive(false);
            resp.set_error_content(http::status::internal_server_error);
        }
        catch (...)
        {
            LOG_ERROR(logger, "unknown exception in handler for {} {}", req.method_string(), req.target());
            resp.keep_alive(false);
            resp.set_error_content(http::status::internal_server_error);
        }
        return true;
    }

    net::awaitable<dispatcher::result>
    dispatcher::dispatch(std::shared_ptr<http_exchange> exchange,
                         request& req,
                         response& resp,
                         dispatch_log_context log_context)
    {
        auto& ctx = *context_;
        auto& router = ctx.router_backend();
        auto* logger = ctx.get_logger();

        auto format_endpoints = [&log_context]() -> std::string
        {
            if (log_context.format_endpoints)
            {
                return log_context.format_endpoints(log_context.owner);
            }
            return {};
        };

        result out;
        try
        {
            auto match = router.pre_routing(req);
            if (!match.node)
            {
                switch (req.method())
                {
                    case http::method::get:
                    case http::method::head:
                    case http::method::options:
                    case http::method::trace:
                        break;
                    default:
                        resp.keep_alive(false);
                        break;
                }
            }
            else if (req.method() != http::method::connect)
            {
                if (util::iequals(req[http::field::expect], "100-continue"))
                {
                    auto cont_resp = response::impl::create(get_impl(req).get().version(),
                                                            true,
                                                            exchange,
                                                            get_impl(req).arena_resource());
                    cont_resp.set_empty_content(http::status::continue_);
                    auto ec = co_await get_impl(cont_resp).writer().write_message(false);
                    if (ec)
                    {
                        LOG_TRACE(logger, "write http body failed: {}", ec.message());
                        out.state = status::transport_failed;
                        co_return out;
                    }
                }

                // make_request 已把 header_parser 归入 lazy 读取栈：
                // 非 lazy 路由立即全量读入并物化（等同 read_body），
                // lazy 路由则留给处理函数按需流式读取。
                if (!match.lazy && !get_impl(req).try_store_empty_body())
                {
                    boost::system::error_code body_ec;
                    co_await req.read_body(body_ec);
                    if (body_ec)
                    {
                        LOG_TRACE(logger, "read http body failed: {}", body_ec.message());
                        out.state = status::transport_failed;
                        co_return out;
                    }
                }
            }

            // 无全局中间件/钩子且命中无切面同步处理器时直达，省去三层协程帧与
            // std::function 间接调用；异常仍由本协程的 catch 统一收口成 500。
            detail::debug_timer handler_timer(logger);
            bool direct_executed = false;
            if (router.can_direct_dispatch() && match.node)
            {
                if (auto const* entry = match.node->find_handler(req.method()); entry && entry->direct)
                {
                    entry->direct(req, resp);
                    out.executed = true;
                    direct_executed = true;
                }
            }
            if (!direct_executed)
            {
                // 全局切面、路由处理器（或 404/405）、not-found / post-routing handler
                // 统一由 dispatch 收口，未命中路由也走同一条管线。
                out.executed = co_await router.dispatch(std::move(match), req, resp);
            }
            out.handler_time = handler_timer.stop();

            if (!out.executed && resp.result() == httplib::http::status::not_found && !get_impl(resp).header_sent())
            {
                // before 返回 false 却没写响应：会落回默认 404 页，通常是中间件的 bug。
                LOG_DEBUG(logger,
                          "{} {} global before short-circuited without writing a response; serving default 404",
                          req.method_string(),
                          req.target());
            }

            if (!match.node)
            {
                LOG_DEBUG(logger,
                          "{} {} {} {} not matched",
                          req.method_string(),
                          req.target(),
                          resp.result_int(),
                          format_endpoints());
            }

            // 非 lazy 请求在进入 handler 前已物化 body（含空 body 快路径），无需再探测；
            // lazy 请求可能只消费了部分流，未读完则不能复用连接。
            if (match.lazy && !req.is_body_done())
            {
                resp.keep_alive(false);
            }
        }
        catch (std::exception const& e)
        {
            LOG_ERROR(logger,
                      "exception in handler for {} {} {}: {}",
                      req.method_string(),
                      req.target(),
                      format_endpoints(),
                      e.what());
            resp.keep_alive(false);
            resp.set_error_content(http::status::internal_server_error);
        }
        catch (...)
        {
            LOG_ERROR(logger,
                      "unknown exception in handler for {} {} {}",
                      req.method_string(),
                      req.target(),
                      format_endpoints());
            resp.keep_alive(false);
            resp.set_error_content(http::status::internal_server_error);
        }

        co_return out;
    }
} // namespace httplib::server
