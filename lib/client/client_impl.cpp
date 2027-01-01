#include "client_impl.h"
#include "body/codec.hpp"
#include "client/core/connection.hpp"
#include "client/core/protocol_selector.hpp"
#include "client/core/retry.hpp"
#ifdef HTTPLIB_ENABLED_HTTP3
#include "client/http3/quic_connection.hpp"
#endif
#include "compress/compressor.hpp"
#include "headers_impl.hpp"
#include "httplib/client/error.hpp"
#include "httplib/fs.hpp"
#include "httplib/http/enums.hpp"
#include "httplib/url/url.hpp"
#include "lazy_request_impl.hpp"
#include "redirect_util.hpp"
#include "request_impl.h"
#include "response_impl.h"
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/use_future.hpp>
#include <boost/system/system_error.hpp>
#include <format>
#include <spdlog/spdlog.h>
#include <stdexcept>

namespace httplib::client
{

    std::shared_ptr<http_client::impl>&
    get_impl(http_client& self)
    {
        return self.impl_;
    }

    std::shared_ptr<http_client::impl> const&
    get_impl(http_client const& self)
    {
        return self.impl_;
    }

    http_client::impl::impl(net::any_io_executor const& ex,
                            std::string_view host,
                            uint16_t port,
                            httplib::url::scheme s)
        : executor_(ex)
        , config_(std::make_shared<client_config>())
        , host_(host)
        , port_(port)
        , scheme_(s)
    {
        config_->protocols.store(http_protocol::http1);
        rebuild_frontend();
    }

    void
    http_client::impl::rebuild_frontend()
    {
        // 切换协议时旧前端可能仍有已建立的空闲连接（HTTP/2 还会持有读写循环），
        // 先异步关闭再替换，避免会话与 socket 泄漏。
        if (frontend_ && frontend_->is_open())
        {
            try
            {
                (void)frontend_->close();
            }
            catch (...)
            {
            }
        }
        // HTTP/3 走 QUIC/UDP 传输，连接类型与 TCP/TLS 的 client_connection 不同。
#ifdef HTTPLIB_ENABLED_HTTP3
        if (config_->protocols.load() == http_protocol::http3)
        {
            auto quic = std::make_shared<quic_connection>(executor_, host_, port_, scheme_, config_);
            frontend_ = make_client_frontend(std::move(quic), config_->protocols.load(), scheme_);
            return;
        }
#endif
        auto connection = std::make_shared<client_connection>(executor_, host_, port_, scheme_, config_);
        frontend_ = make_client_frontend(std::move(connection), config_->protocols.load(), scheme_);
    }

    void
    http_client::impl::set_http_protocol(httplib::http_protocol protocols)
    {
        http_protocol normalized = http_protocol::http1;
        auto const ec = validate_client_protocols(protocols, scheme_, normalized);
        if (ec == boost::system::errc::make_error_code(boost::system::errc::invalid_argument))
        {
            throw std::invalid_argument("http_protocol is not valid for this endpoint");
        }
        if (ec)
        {
            throw boost::system::system_error(ec, "requested http protocol is not available");
        }
        if (config_->protocols.load() == normalized)
        {
            return;
        }
        config_->protocols.store(normalized);
        rebuild_frontend();
    }

    void
    http_client::impl::copy_settings_from(impl const& other)
    {
        config_->copy_settings_from(*other.config_);
        rebuild_frontend();
    }

    void
    http_client::impl::set_download_rate_limit(std::uint64_t bytes_per_second)
    {
        config_->download_rate_limit.store(bytes_per_second);
        frontend_->apply_rate_limits();
    }

    void
    http_client::impl::set_upload_rate_limit(std::uint64_t bytes_per_second)
    {
        config_->upload_rate_limit.store(bytes_per_second);
        frontend_->apply_rate_limits();
    }

    bool
    http_client::impl::is_open() const
    {
        return frontend_->is_open();
    }

    bool
    http_client::impl::has_active_session() const
    {
        return frontend_->has_active_session();
    }

    net::awaitable<void>
    http_client::impl::async_close()
    {
        co_await frontend_->async_close();
    }

    std::future<void>
    http_client::impl::close()
    {
        return frontend_->close();
    }

    net::awaitable<bool>
    http_client::impl::async_is_alive() const
    {
        co_return co_await frontend_->async_is_alive();
    }

    net::awaitable<http_client::response_result>
    http_client::impl::async_send_request_lazy(request::impl& req)
    {
        req.prepare_for_send();
        prepare_request(req);

        boost::system::error_code ec;
        auto exchange = co_await frontend_->begin_exchange(nullptr, ec);
        if (ec)
        {
            co_return ec;
        }
        req.attach_exchange(exchange);

        ec = co_await detail::write_request_with_retry(*exchange, req);
        if (ec)
        {
            exchange->release_request();
            co_return ec;
        }
        co_return co_await response::impl::read(exchange, req.base().method(), config_->body_limit.load());
    }

    net::awaitable<http_client::response_result>
    http_client::impl::async_send_request_lazy_with_redirect(request::impl& req)
    {
        co_return co_await async_send_request_lazy_with_redirect(req, max_redirects_.load(), false);
    }

    net::awaitable<http_client::response_result>
    http_client::impl::async_send_request_lazy_with_redirect(request::impl& req,
                                                             int max_redirects,
                                                             bool exhausted_is_error)
    {
        auto& req_msg = req;

        auto const is_redirect = [](httplib::http::status s)
        {
            return s == http::status::moved_permanently || s == http::status::found || s == http::status::see_other
                   || s == http::status::temporary_redirect || s == http::status::permanent_redirect;
        };

        if (max_redirects <= 0)
        {
            auto result = co_await async_send_request_lazy(req);
            if (result.has_error() || !exhausted_is_error)
            {
                co_return result;
            }

            auto& resp = result.value();
            if (is_redirect(resp.result()) && !resp[http::field::location].empty())
            {
                // 跨 origin 递归后预算已为 0：再遇到重定向不能把 3xx 当成功返回。
                boost::system::error_code drain_ec;
                co_await resp.drain(drain_ec);
                if (drain_ec)
                {
                    co_await frontend_->async_close();
                }
                co_return make_error_code(error::too_many_redirects);
            }
            co_return result;
        }

        for (int r = 0; r <= max_redirects; ++r)
        {
            auto result = co_await async_send_request_lazy(req);
            if (result.has_error())
            {
                co_return result;
            }
            auto& resp = result.value();
            auto s = resp.result();
            if (!is_redirect(s))
            {
                co_return result;
            }

            auto loc = resp[http::field::location];
            if (loc.empty())
            {
                co_return result;
            }

            if (r >= max_redirects)
            {
                // 预算耗尽：读完 redirect body 后返回模块错误，而不是把 3xx 当成功。
                boost::system::error_code drain_ec;
                co_await resp.drain(drain_ec);
                if (drain_ec)
                {
                    co_await frontend_->async_close();
                }
                co_return make_error_code(error::too_many_redirects);
            }

            get_logger()->trace("redirect {} -> {}", req_msg.base().target(), std::string_view(loc));

            // 逐块丢弃 redirect 响应的 body，保证连接可复用且不整体读入内存
            boost::system::error_code drain_ec;
            co_await resp.drain(drain_ec);
            if (drain_ec)
            {
                co_await frontend_->async_close();
            }

            // Absolute URL (cross-domain) create new impl; network-path
            // references ("//host/path") inherit the current scheme.
            std::string target;
            auto classified = detail::classify_location(loc, frontend_->scheme());
            if (classified.absolute)
            {
                auto parsed = url::parse_url(classified.value);
                if (!parsed)
                {
                    co_return make_error_code(error::invalid_url);
                }
                auto& u = *parsed;
                std::string new_host = u.host;
                auto new_port = u.effective_port();
                auto new_ssl = u.is_ssl();
                auto new_target = u.target(false);

                if (new_host != frontend_->host() || new_port != frontend_->port()
                    || new_ssl != (frontend_->scheme() == url::scheme::tls))
                {
                    // 跨 origin 重定向时移除 origin-bound 敏感头，避免认证凭据泄露到新主机
                    // 借一个 httplib::headers 视图过去
                    auto req_headers = httplib::headers::impl::borrow(req_msg.base());
                    detail::strip_origin_bound_headers(req_headers);

                    req_msg.base().target(new_target);

                    http_protocol normalized = http_protocol::http1;
                    auto const protocol_ec = validate_client_protocols(config_->protocols.load(),
                                                                       new_ssl ? url::scheme::tls : url::scheme::plain,
                                                                       normalized);
                    if (protocol_ec)
                    {
                        co_return protocol_ec;
                    }

                    auto new_impl = std::make_shared<impl>(executor_,
                                                           new_host,
                                                           new_port,
                                                           new_ssl ? url::scheme::tls : url::scheme::plain);
                    new_impl->copy_settings_from(*this);
                    new_impl->max_redirects_.store(max_redirects - r - 1);

                    // 跨 origin 递归时预算同样要传递；剩余为 0 时再遇到重定向要报错，
                    // 不能让新 impl 把 0 解释成“用户主动不跟随”而返回 3xx。
                    co_return co_await new_impl->async_send_request_lazy_with_redirect(req,
                                                                                       max_redirects - r - 1,
                                                                                       true);
                }

                // 同 host/port/ssl 的完整 URL，仅取 path 作为新 target
                target = new_target;
            }
            else
            {
                // 相对 Location：按 RFC 3986 针对当前 target 解析，兼容
                // "final"、"../a/b"、"?q=1" 等形式。
                target = url::resolve(req_msg.base().target(), classified.value);
            }

            // s 来自 resp.result()，是 httplib::http::status
            if (s == http::status::see_other
                || ((s == http::status::moved_permanently || s == http::status::found)
                    && req_msg.base().method() != httplib::http::method::head))
            {
                req_msg.base().method(httplib::http::method::get);
                req.reset();
                req_msg.base().erase(httplib::http::field::content_type);
                req_msg.base().erase(httplib::http::field::content_length);
                req_msg.content_length(0);
            }

            req_msg.base().target(std::move(target));

            continue;
        }

        co_return make_error_code(error::too_many_redirects);
    }

    void
    http_client::impl::prepare_request(request::impl& req)
    {
        auto& msg = req.base();
        if (msg.find(httplib::http::field_name(httplib::http::field::host)) == msg.end())
        {
            msg.set(httplib::http::field::host, frontend_->host_value());
        }
        // 声明了不支持的 Content-Encoding：不会被真正压缩，头却留在线上会让对端误判，
        // 这里删掉头并告警。identity 表示不转换，保留头即可。
        auto content_encoding = msg[httplib::http::field::content_encoding];
        if (!httplib::detail::is_identity_encoding(content_encoding)
            && !compress::compressor_factory::instance().is_supported_encoding(content_encoding))
        {
            get_logger()->warn("unsupported request content-encoding '{}', remove the header",
                               std::string(content_encoding));
            msg.erase(httplib::http::field::content_encoding);
        }
    }

    std::shared_ptr<lazy_request>
    http_client::impl::create_lazy_request()
    {
        // 工厂语义：每次返回新对象。请求互斥由前端 begin_exchange() 在真正开始发送时裁决；
        // 但 writer 只要存活就占用连接（live_writers_），见 has_active_session()。
        return std::make_shared<lazy_request_impl>(frontend_);
    }

    http_client::http_client(net::io_context& ex, std::string_view host, uint16_t port, httplib::url::scheme s)
        : http_client(ex.get_executor(), host, port, s)
    {
    }

    http_client::http_client(net::any_io_executor const& ex,
                             std::string_view host,
                             uint16_t port,
                             httplib::url::scheme s)
        : impl_(std::make_shared<http_client::impl>(ex, host, port, s))
    {
    }

    http_client::http_client(net::io_context& ex, std::string_view url) : http_client(ex.get_executor(), url) {}

    http_client::http_client(net::any_io_executor const& ex, std::string_view url) : impl_(nullptr)
    {
        auto r = url::parse_url(url);
        if (!r)
        {
            throw boost::system::system_error(make_error_code(error::invalid_url), std::format("invalid url: {}", url));
        }

        auto const& u = *r;

        impl_ = std::make_shared<http_client::impl>(ex, u.host, u.effective_port(), u.transport());
    }

    http_client::~http_client() {}

    void
    http_client::set_timeout_policy(timeout_policy const& policy)
    {
        impl_->set_timeout_policy(policy);
    }

    void
    http_client::set_timeout(std::chrono::steady_clock::duration const& duration)
    {
        impl_->set_timeout(duration);
    }

    std::string_view
    http_client::host() const
    {
        return impl_->host();
    }

    uint16_t
    http_client::port() const
    {
        return impl_->port();
    }

    httplib::url::scheme
    http_client::scheme() const
    {
        return impl_->scheme();
    }

    std::shared_ptr<spdlog::logger>
    http_client::logger() const
    {
        return impl_->get_logger();
    }

    void
    http_client::set_logger(std::shared_ptr<spdlog::logger> logger)
    {
        impl_->set_logger(std::move(logger));
    }

    // =============================================================================
    // core send
    // =============================================================================

    net::awaitable<http_client::response_result>
    http_client::async_send_request(request& req, http_client::body_mode mode)
    {
        auto result = co_await impl_->async_send_request_lazy_with_redirect(get_impl(req));
        if (result.has_error())
        {
            co_return result.error();
        }
        if (mode == body_mode::eager)
        {
            boost::system::error_code body_ec;
            co_await result->read_body(body_ec);
            if (body_ec)
            {
                co_return body_ec;
            }
        }
        co_return result;
    }
    net::awaitable<httplib::client::http_client::response_result>
    http_client::async_send_request(request&& req, body_mode mode /*= body_mode::eager*/)
    {
        request hold_req(std::move(req));
        co_return co_await async_send_request(hold_req, mode);
    }

    // =============================================================================
    // lazy request
    // =============================================================================

    std::shared_ptr<lazy_request>
    http_client::create_lazy_request()
    {
        return impl_->create_lazy_request();
    }

    // =============================================================================
    // HTTP method shorthands (no body)
    // =============================================================================

    net::awaitable<http_client::response_result>
    http_client::async_get(std::string_view path, httplib::query::params const& params, httplib::headers const& headers)
    {
        request req(http::method::get, path, params, headers);
        co_return co_await async_send_request(req);
    }

    net::awaitable<http_client::response_result>
    http_client::async_head(std::string_view path,
                            httplib::query::params const& params,
                            httplib::headers const& headers)
    {
        request req(http::method::head, path, params, headers);
        co_return co_await async_send_request(req);
    }

    net::awaitable<http_client::response_result>
    http_client::async_post(std::string_view path,
                            httplib::query::params const& params,
                            httplib::headers const& headers)
    {
        request req(http::method::post, path, params, headers);

        co_return co_await async_send_request(req);
    }

    net::awaitable<http_client::response_result>
    http_client::async_put(std::string_view path, httplib::query::params const& params, httplib::headers const& headers)
    {
        request req(http::method::put, path, params, headers);

        co_return co_await async_send_request(req);
    }

    net::awaitable<http_client::response_result>
    http_client::async_patch(std::string_view path,
                             httplib::query::params const& params,
                             httplib::headers const& headers)
    {
        request req(http::method::patch, path, params, headers);

        co_return co_await async_send_request(req);
    }

    net::awaitable<http_client::response_result>
    http_client::async_del(std::string_view path, httplib::query::params const& params, httplib::headers const& headers)
    {
        request req(http::method::delete_, path, params, headers);

        co_return co_await async_send_request(req);
    }

    net::awaitable<http_client::response_result>
    http_client::async_options(std::string_view path,
                               httplib::query::params const& params,
                               httplib::headers const& headers)
    {
        request req(http::method::options, path, params, headers);

        co_return co_await async_send_request(req);
    }

    // =============================================================================
    // HTTP method shorthands (with body)
    // =============================================================================

    net::awaitable<http_client::response_result>
    http_client::async_post(std::string_view path,
                            std::string_view body,
                            std::string_view content_type,
                            httplib::query::params const& params,
                            httplib::headers const& headers)
    {
        auto req = request(http::method::post, path, params, headers);

        req.set_body(body, content_type);
        co_return co_await async_send_request(req);
    }

    net::awaitable<http_client::response_result>
    http_client::async_post(std::string_view path,
                            boost::json::value&& body,
                            httplib::query::params const& params,
                            httplib::headers const& headers)
    {
        auto req = request(http::method::post, path, params, headers);

        req.set_body(std::move(body));
        co_return co_await async_send_request(req);
    }

    net::awaitable<http_client::response_result>
    http_client::async_put(std::string_view path,
                           std::string_view body,
                           std::string_view content_type,
                           httplib::query::params const& params,
                           httplib::headers const& headers)
    {
        auto req = request(http::method::put, path, params, headers);

        req.set_body(body, content_type);
        co_return co_await async_send_request(req);
    }

    net::awaitable<http_client::response_result>
    http_client::async_put(std::string_view path,
                           boost::json::value&& body,
                           httplib::query::params const& params,
                           httplib::headers const& headers)
    {
        auto req = request(http::method::put, path, params, headers);
        req.set_body(std::move(body));
        co_return co_await async_send_request(req);
    }

    net::awaitable<http_client::response_result>
    http_client::async_patch(std::string_view path,
                             std::string_view body,
                             std::string_view content_type,
                             httplib::query::params const& params,
                             httplib::headers const& headers)
    {
        auto req = request(http::method::patch, path, params, headers);

        req.set_body(body, content_type);
        co_return co_await async_send_request(req);
    }

    net::awaitable<http_client::response_result>
    http_client::async_patch(std::string_view path,
                             boost::json::value&& body,
                             httplib::query::params const& params,
                             httplib::headers const& headers)
    {
        auto req = request(http::method::patch, path, params, headers);

        req.set_body(std::move(body));
        co_return co_await async_send_request(req);
    }

    // =============================================================================
    // Download
    // =============================================================================

    net::awaitable<http_client::response_result>
    http_client::async_download(httplib::http::method method,
                                std::string_view path,
                                fs::path const& save_path,
                                httplib::headers const& headers)
    {
        auto req = request(method, path, headers);
        auto result = co_await impl_->async_send_request_lazy_with_redirect(get_impl(req));
        if (result.has_error())
        {
            co_return result.error();
        }

        boost::system::error_code file_ec;
        co_await result->read_to_file(save_path, file_ec);
        if (file_ec)
        {
            co_return file_ec;
        }
        co_return result;
    }

    std::future<void>
    http_client::close()
    {
        return impl_->close();
    }
    net::awaitable<void>
    http_client::async_close()
    {
        co_return co_await impl_->async_close();
    }

    bool
    http_client::is_open() const
    {
        return impl_->is_open();
    }

    bool
    http_client::has_active_session() const
    {
        return impl_->has_active_session();
    }

    net::awaitable<bool>
    http_client::async_is_alive() const
    {
        co_return co_await impl_->async_is_alive();
    }
    std::future<bool>
    http_client::is_alive() const
    {
        auto impl = impl_;
        return net::co_spawn(
            impl->executor(),
            [impl]() -> net::awaitable<bool> { co_return co_await impl->async_is_alive(); },
            net::use_future);
    }
    void
    http_client::set_max_redirects(int n)
    {
        impl_->set_max_redirects(n);
    }

    void
    http_client::set_verify_ssl(bool verify)
    {
        impl_->set_verify_ssl(verify);
    }

    void
    http_client::set_ca_cert(std::string_view cert)
    {
        impl_->set_ca_cert(cert);
    }

    void
    http_client::set_http_protocol(httplib::http_protocol protocols)
    {
        impl_->set_http_protocol(protocols);
    }

    void
    http_client::set_header_limit(std::uint32_t limit)
    {
        impl_->set_header_limit(limit);
    }

    void
    http_client::set_body_limit(std::uint64_t limit)
    {
        impl_->set_body_limit(limit);
    }

    void
    http_client::set_download_rate_limit(std::uint64_t bytes_per_second)
    {
        impl_->set_download_rate_limit(bytes_per_second);
    }

    void
    http_client::set_upload_rate_limit(std::uint64_t bytes_per_second)
    {
        impl_->set_upload_rate_limit(bytes_per_second);
    }
} // namespace httplib::client
