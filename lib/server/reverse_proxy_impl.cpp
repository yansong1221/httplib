#include "reverse_proxy_impl.h"
#include "client/lazy_request_impl.hpp"
#include "httplib/url/url.hpp"
#include "httplib/util/misc.hpp"
#include "httplib/util/string_util.hpp"
#include "proxy_util.hpp"
#include "stream_writer_impl.hpp"
#include <boost/algorithm/string/trim.hpp>
#include <spdlog/spdlog.h>
#include <string_view>

namespace httplib::server::detail
{
    namespace
    {
        /// Maps an upstream transport error to a client-facing status code.
        httplib::http::status
        upstream_error_to_status(boost::system::error_code ec)
        {
            if (ec == boost::asio::error::timed_out)
            {
                return http::status::gateway_timeout;
            }
            return http::status::bad_gateway;
        }

        /// RFC 7230 §6.1 hop-by-hop headers. These must never be forwarded between
        /// a client and an upstream server (nor the reverse).
        ///
        /// Transfer-Encoding is the one RFC 7230 hop-by-hop field intentionally
        /// NOT removed. This proxy is a streaming relay: it never buffers and
        /// reassembles bodies, so it must carry the framing through unchanged --
        /// in the request direction it re-chunks the de-chunked bytes via
        /// buffer_body, and in the response direction it passes the upstream's raw
        /// chunked bytes straight through. Stripping it would leave the relayed
        /// body without valid framing.
        void
        strip_hop_by_hop(httplib::headers& headers)
        {
            // Connection may nominate additional hop-by-hop headers. Copy its value
            // because erasing fields invalidates views into the header collection.
            std::string const connection(headers[http::field::connection]);

            headers.erase(http::field::connection);
            headers.erase(http::field::keep_alive);
            headers.erase(http::field::proxy_connection);
            headers.erase(http::field::te);
            headers.erase(http::field::trailer);
            headers.erase(http::field::upgrade);

            if (!connection.empty())
            {
                util::split_visit(connection,
                                  ",",
                                  [&](std::string_view token)
                                  {
                                      if (!token.empty())
                                      {
                                          headers.erase(token);
                                      }
                                      return true;
                                  });
            }
        }

        /// The upstream sets a Set-Cookie Domain that points at its own (internal)
        /// host, which the public client cannot see. Rewrite that attribute to the
        /// host the client used to reach this proxy so the cookie still applies;
        /// when the public host is not a valid cookie domain (IPv6 literal, or a
        /// host:port) fall back to dropping the attribute so the cookie becomes
        /// host-only and still scopes to the proxy's public host.
        void
        rewrite_set_cookie_domain(httplib::headers& headers, std::string_view public_host)
        {
            std::string public_domain;
            if (public_host.find(']') == std::string_view::npos)
            {
                public_domain = std::string(public_host.substr(0, public_host.rfind(':')));
                if (public_domain.empty())
                {
                    public_domain = std::string(public_host);
                }
            }
            // A cookie Domain must be a bare hostname: no port and not an IP address.
            bool usable = false;
            if (!public_domain.empty() && public_domain.find(':') == std::string::npos)
            {
                boost::system::error_code ec;
                (void)net::ip::make_address(public_domain, ec);
                usable = static_cast<bool>(ec); // valid hostname => not an IP => usable
            }

            std::vector<std::string> rewritten;
            for (auto const& f : headers.fields())
            {
                if (f.name() != http::field::set_cookie)
                {
                    continue;
                }
                std::string rewritten_value;
                bool has_attr = false;
                util::split_visit(f.value(),
                                  ";",
                                  [&](std::string_view item)
                                  {
                                      auto pos = item.find('=');
                                      auto key = pos == std::string_view::npos ? std::string(item)
                                                                               : std::string(item.substr(0, pos));
                                      boost::algorithm::trim(key);
                                      if (httplib::util::iequals(key, "Domain"))
                                      {
                                          // Replace with the public domain, or drop to make host-only.
                                          if (usable)
                                          {
                                              if (has_attr)
                                              {
                                                  rewritten_value += ';';
                                              }
                                              rewritten_value += std::format("Domain={}", public_domain);
                                              has_attr = true;
                                          }
                                          return true;
                                      }
                                      if (has_attr)
                                      {
                                          rewritten_value += ';';
                                      }
                                      rewritten_value += item;
                                      has_attr = true;
                                      return true;
                                  });
                rewritten.push_back(std::move(rewritten_value));
            }

            if (!rewritten.empty())
            {
                headers.erase(http::field::set_cookie);
                for (auto const& value : rewritten)
                {
                    headers.insert(http::field::set_cookie, value);
                }
            }
        }
    } // namespace

    reverse_proxy_context::reverse_proxy_context(std::shared_ptr<client::http_client_pool> pool,
                                                 std::string prefix,
                                                 std::shared_ptr<upstream_provider> provider,
                                                 http_server::proxy_interceptor_factory factory,
                                                 std::shared_ptr<spdlog::logger> logger)
        : pool_(std::move(pool))
        , prefix_(std::move(prefix))
        , provider_(std::move(provider))
        , factory_(std::move(factory))
        , logger_(std::move(logger))
    {
    }

    net::awaitable<void>
    reverse_proxy_context::run(request& req, response& resp)
    {
        if (!co_await prepare_upstream(req, resp))
        {
            co_return;
        }

        build_upstream_headers(req, resp);

        if (!co_await forward_request(req, resp))
        {
            co_return;
        }

        if (!co_await read_upstream_response(req, resp))
        {
            co_return;
        }

        co_await relay_response(resp);
    }

    net::awaitable<bool>
    reverse_proxy_context::prepare_upstream(request& req, response& resp)
    {
        interceptor_ = factory_ ? factory_(req) : nullptr;

        auto result = co_await resolve_upstream(provider_, req, prefix_, false);
        if (result.rc == upstream_resolve_rc::no_target)
        {
            logger_->trace("[proxy] provider is null");
            resp.set_error_content(http::status::bad_gateway);
            co_return false;
        }

        // Acquire the ticket before parsing succeeds so a bad upstream URL still
        // releases the selected backend (and re-arms a half-open probe).
        if (provider_ && !result.value.raw_url.empty())
        {
            lease_ = std::make_unique<upstream_lease>(provider_, result.value.raw_url, result.ticket);
            lease_->begin();
        }

        logger_->debug("[proxy] {} {} -> {}", req.method_string(), req.target(), result.value.raw_url);
        if (result.rc == upstream_resolve_rc::bad_url)
        {
            logger_->trace("[proxy] invalid upstream url: {}", result.value.raw_url);
            resp.set_error_content(http::status::bad_gateway);
            co_return false;
        }

        upstream_ = std::move(result.value);

        co_return true;
    }

    void
    reverse_proxy_context::build_upstream_headers(request& req, response& resp)
    {
        (void)resp;

        // Copy the client's request headers, then remove hop-by-hop headers so they
        // are not (mis)interpreted as applying to the client->proxy hop.
        // 必须 merge 到自有集合：req.base() 是借用视图，用它拷贝构造会得到同样
        // 借用的 headers，后面 strip_hop_by_hop 会就地改写客户端请求自己的头。
        httplib::headers upstream_headers;
        upstream_headers.merge(req.base());
        strip_hop_by_hop(upstream_headers);

        // Forward the client's Cookie scope unchanged. Domain/Path are Set-Cookie
        // attributes, not Cookie attributes, so they must not be injected here.
        // (Cookie rewriting across origins is an application-level concern.)

        auto client_ip = req.remote_endpoint().address().to_string();
        if (auto xff = req["X-Forwarded-For"]; !xff.empty())
        {
            client_ip = std::format("{},{}", xff, client_ip);
        }
        upstream_headers.set("X-Forwarded-For", client_ip);
        // X-Forwarded-Proto must reflect the client's connection to *this* proxy,
        // not the proxy's own transport to the upstream server.
        upstream_headers.set("X-Forwarded-Proto", req.is_ssl() ? "https" : "http");
        upstream_headers.set("X-Forwarded-Host", req["Host"]);

        // Rewrite Referer to upstream
        if (auto ref = req[http::field::referer]; !ref.empty())
        {
            auto r = url::parse_url(ref);
            if (r)
            {
                auto const& u = *r;
                auto ref_path = u.path;
                if (ref_path.starts_with(prefix_))
                {
                    ref_path = ref_path.substr(prefix_.size());
                }
                if (!upstream_.prefix_path.empty())
                {
                    ref_path.insert(0, upstream_.prefix_path);
                }
                if (ref_path.empty() || ref_path[0] != '/')
                {
                    ref_path.insert(0, 1, '/');
                }

                auto new_ref = std::format("{}://{}{}",
                                           upstream_.scheme,
                                           url::make_host_value(upstream_.host,
                                                                upstream_.port,
                                                                upstream_.ssl ? url::scheme::tls : url::scheme::plain),
                                           ref_path);
                if (!u.query.empty())
                {
                    new_ref += std::format("?{}", u.query);
                }
                if (!u.fragment.empty())
                {
                    new_ref += std::format("#{}", u.fragment);
                }
                upstream_headers.set(http::field::referer, new_ref);
            }
        }

        upstream_headers_ = std::move(upstream_headers);
    }

    net::awaitable<bool>
    reverse_proxy_context::forward_request(request& req, response& resp)
    {
        if (interceptor_)
        {
            co_await interceptor_->on_upstream_request(req, upstream_headers_, upstream_.url);
        }

        client_ = co_await pool_->async_acquire(upstream_.host,
                                                upstream_.port,
                                                upstream_.ssl ? url::scheme::tls : url::scheme::plain);
        if (!client_)
        {
            // Pool capacity/acquire timeout is local; do not mark the backend unhealthy.
            logger_->trace("[proxy] acquire client failed for {}:{}", upstream_.host, upstream_.port);
            resp.set_error_content(http::status::service_unavailable);
            co_return false;
        }

        // Legacy providers are accounted at the old point: after the upstream
        // connection handle was acquired. Ticket providers already hold a ticket.
        if (lease_)
        {
            lease_->start_legacy();
        }

        writer_ = client_->create_lazy_request();

        boost::system::error_code ec;
        // 反代走内部 relay：保留上游分帧、按原始字节转发，不套 chunked / 压缩。
        auto relay = std::static_pointer_cast<client::lazy_request_impl>(writer_);
        co_await relay->write_header_relay(req.method(), upstream_.target_path, upstream_headers_, ec);
        if (ec)
        {
            logger_->trace("[proxy] write_header to {}:{} failed: {}", upstream_.host, upstream_.port, ec.message());
            if (lease_)
            {
                lease_->failure(ec);
            }
            resp.set_error_content(upstream_error_to_status(ec));
            co_return false;
        }

        while (!req.is_body_done())
        {
            // 反代走内部 relay：请求体按原始字节转发，不套解压。
            auto bytes = co_await get_impl(req).read_some_raw(net::buffer(relay_buf_), ec);
            if (ec)
            {
                logger_->trace("[proxy] read request body failed: {}", ec.message());
                resp.set_error_content(http::status::bad_request);
                co_return false;
            }

            auto more = !req.is_body_done();

            if (interceptor_)
            {
                co_await interceptor_->on_upstream_request_body(net::buffer(relay_buf_, bytes), more);
            }
            co_await writer_->write_body(net::buffer(relay_buf_, bytes), more, ec);
            if (ec)
            {
                logger_->trace("[proxy] write_body to {}:{} failed: {}", upstream_.host, upstream_.port, ec.message());
                if (lease_)
                {
                    lease_->failure(ec);
                }
                resp.set_error_content(upstream_error_to_status(ec));
                co_return false;
            }
        }

        co_return true;
    }

    net::awaitable<bool>
    reverse_proxy_context::read_upstream_response(request& req, response& resp)
    {
        auto up_result = co_await writer_->read_response_lazy();
        if (up_result.has_error())
        {
            logger_->trace("[proxy] read_header from {}:{} failed: {}",
                           upstream_.host,
                           upstream_.port,
                           up_result.error().message());
            if (lease_)
            {
                lease_->failure(up_result.error());
            }
            resp.set_error_content(upstream_error_to_status(up_result.error()));
            co_return false;
        }
        upstream_response_ = std::move(up_result.value());

        // The upstream answered at the HTTP layer; body-level failures below can
        // still demote it via report_failure().
        if (lease_)
        {
            lease_->success();
        }

        auto const& headers = upstream_response_.headers();
        auto const result = upstream_response_.result();
        logger_->debug("[proxy] {} {} <- {} {}",
                       req.method_string(),
                       req.target(),
                       static_cast<unsigned>(result),
                       upstream_.host);

        if (interceptor_)
        {
            co_await interceptor_->on_upstream_response(req, result, headers);
        }

        // headers 是 upstream_response_ 的借用视图，必须 merge 到自有集合：
        // 拷贝构造只会再得到一个借用视图，后面改写的就是上游响应自己的头，
        // 且 upstream_response_ 一旦销毁 response_hdrs 就悬垂。
        httplib::headers response_hdrs;
        response_hdrs.merge(headers);
        // Strip hop-by-hop headers before relaying to the client. Transfer-Encoding
        // is preserved because the relay streams the raw (possibly chunked) body.
        strip_hop_by_hop(response_hdrs);
        // The upstream hosts cookies on its own internal domain; rebind them to
        // the public host the client actually reached.
        rewrite_set_cookie_domain(response_hdrs, req[http::field::host]);

        if (result >= http::status::moved_permanently && result <= http::status::permanent_redirect
            && result != http::status::not_modified)
        {
            auto upstream_base = url::make_url_value(upstream_.host,
                                                     upstream_.port,
                                                     upstream_.ssl ? url::scheme::tls : url::scheme::plain);
            std::string location(response_hdrs[http::field::location]);
            if (location.starts_with(upstream_base))
            {
                response_hdrs.set(http::field::location, prefix_ + location.substr(upstream_base.size()));
            }
        }
        auto writer = std::static_pointer_cast<stream_writer_impl>(resp.create_stream_writer());

        boost::system::error_code ec;
        co_await writer->write_header_relay(result, response_hdrs, ec);
        if (ec)
        {
            logger_->trace("[proxy] write response header failed: {}", ec.message());
            co_return false;
        }

        co_return true;
    }

    net::awaitable<void>
    reverse_proxy_context::relay_response(response& resp)
    {
        boost::system::error_code ec;
        auto writer = resp.create_stream_writer();
        if (upstream_response_.is_body_done())
        {
            // 上游本来就没有 body（204/304/CL:0）：relay 头已上线，直接写空收尾
            // 驱动 serializer 到 done，否则 session 会当成流式未收尾而关连接。
            co_await writer->write_body(net::const_buffer {}, false, ec);
            if (ec)
            {
                logger_->trace("[proxy] finish empty response body failed: {}", ec.message());
            }
            co_return;
        }
        while (!upstream_response_.is_body_done())
        {
            // 响应方向同理：原始字节回写，解压交给下游客户端。
            auto bytes = co_await get_impl(upstream_response_).read_some_raw(net::buffer(relay_buf_), ec);
            if (ec)
            {
                logger_->trace("[proxy] read response body failed: {}", ec.message());
                if (lease_)
                {
                    lease_->failure(ec);
                }
                // 上游 body 中途失败：下游已收到响应头（多半还有 body 前缀），chunked
                // 终止块 / Content-Length 都无法补齐。这里显式标脏表达意图；session 的
                // 流式未收尾兜底也会覆盖本路径，避免复用连接造成跨响应协议错乱。
                resp.keep_alive(false);
                co_return;
            }
            auto more = !upstream_response_.is_body_done();
            if (interceptor_)
            {
                co_await interceptor_->on_upstream_response_body(net::buffer(relay_buf_, bytes), more);
            }

            co_await writer->write_body(net::buffer(relay_buf_, bytes), more, ec);
            if (ec)
            {
                logger_->trace("[proxy] write response body failed: {}", ec.message());
                // 下游写失败时 body_writer 已置 keep_alive(false)，无需重复标脏。
                co_return;
            }
        }
        co_return;
    }
} // namespace httplib::server::detail
