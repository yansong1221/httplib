#include "client_impl.h"
#include "body/codec.hpp"
#include "compress/compressor.hpp"
#include "headers_impl.hpp"
#include "http/error.h"
#include "httplib/client/error.hpp"
#include "httplib/fs.hpp"
#include "httplib/http/enums.hpp"
#include "httplib/url/url.hpp"
#include "httplib/util/misc.hpp"
#include "httplib/util/use_awaitable.hpp"
#include "lazy_request_impl.hpp"
#include "redirect_util.hpp"
#include "request_impl.h"
#include "response_impl.h"
#include "util/logging.hpp"
#include <boost/algorithm/string/join.hpp>
#include <boost/asio/experimental/awaitable_operators.hpp>
#include <boost/asio/use_future.hpp>
#include <boost/asio/write.hpp>
#include <boost/system/system_error.hpp>
#include <fmt/format.h>
#include <limits>
#include <optional>
#include <spdlog/spdlog.h>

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

        : strand_(net::make_strand(ex))
        , resolver_(strand_)
        , host_(host)
        , host_value_(url::make_host_value(host, port, s))
        , port_(port)
        , scheme_(s)
        , httplib::detail::logger("httplib.client")
    {
    }

    void
    http_client::impl::apply_rate_limits() const
    {
        if (auto s = stream_.load(); s)
        {
            net::dispatch(strand_,
                          [self = shared_from_this(), s]()
                          {
                              auto to_limit = [](std::uint64_t bytes_per_second) -> std::size_t
                              {
                                  return bytes_per_second == 0 ? (std::numeric_limits<std::size_t>::max)()
                                                               : static_cast<std::size_t>(bytes_per_second);
                              };
                              s->rate_policy().read_limit(to_limit(self->download_rate_limit_.load()));
                              s->rate_policy().write_limit(to_limit(self->upload_rate_limit_.load()));
                          });
        }
    }

    void
    http_client::impl::copy_settings_from(impl const& other)
    {
        timeout_policy_.store(other.timeout_policy_.load());
        timeout_.store(other.timeout_.load());
        verify_ssl_.store(other.verify_ssl_.load());
        header_limit_.store(other.header_limit_.load());
        body_limit_.store(other.body_limit_.load());
        download_rate_limit_.store(other.download_rate_limit_.load());
        upload_rate_limit_.store(other.upload_rate_limit_.load());
        set_logger(other.get_logger());
        ca_cert_.store(other.ca_cert_.load());
    }

    void
    http_client::impl::set_download_rate_limit(std::uint64_t bytes_per_second)
    {
        download_rate_limit_ = bytes_per_second;
        apply_rate_limits();
    }

    void
    http_client::impl::set_upload_rate_limit(std::uint64_t bytes_per_second)
    {
        upload_rate_limit_ = bytes_per_second;
        apply_rate_limits();
    }

    void
    http_client::impl::set_ca_cert(std::string_view cert)
    {
        ca_cert_.store(std::make_shared<std::string const>(cert));
    }

    bool
    http_client::impl::is_open() const
    {
        auto s = stream_.load();
        return s && s->is_open();
    }

    bool
    http_client::impl::has_active_session() const
    {
        // 只要还有一个 writer 活着，连接就不能回池：它在任意时刻都可能开始新的请求。
        // 这是对象寿命约束，不是“是否有请求在途”——writer 空闲也算占用。
        if (live_writers_.load() != 0)
        {
            return true;
        }
        std::unique_lock<std::recursive_mutex> lck(stream_mutex_);
        return !read_impl_.expired() || !write_impl_.expired();
    }

    net::awaitable<void>
    http_client::impl::write_header(httplib::http::request_serializer& sr, boost::system::error_code& ec)
    {
        co_await async_write(sr, true, ec);
    }

    net::awaitable<void>
    http_client::impl::write_some(httplib::http::request_serializer& sr, boost::system::error_code& ec)
    {
        co_await async_write_some(sr, ec);
    }

    net::awaitable<void>
    http_client::impl::write(httplib::http::request_serializer& sr, boost::system::error_code& ec)
    {
        co_await async_write(sr, false, ec);
        if (ec == httplib::http::error::need_buffer)
        {
            ec = {};
        }
    }

    net::awaitable<void>
    http_client::impl::async_write(httplib::http::request_serializer& serializer,
                                   bool headers_only,
                                   boost::system::error_code& ec)
    {
        co_return co_await net::co_spawn(
            strand_,
            [&]() -> net::awaitable<void>
            {
                bool header_done = serializer.is_header_done();
                if (!header_done)
                {
                    co_await co_connect(ec);
                    if (ec)
                    {
                        co_return;
                    }
                }
                bool retry = !header_done;

                serializer.split(headers_only);
                while (headers_only ? !serializer.is_header_done() : !serializer.is_done())
                {
                    co_await async_write_some(serializer, ec);
                    if (ec)
                    {
                        if (is_retryable(ec) && retry)
                        {
                            ec = {};
                            co_await async_close();
                            get_logger()->trace("retrying request...");
                            co_await co_connect(ec);
                            if (ec)
                            {
                                co_return;
                            }
                        }
                        else
                        {
                            break;
                        }
                    }
                    retry = false;
                }
            },
            net::use_awaitable);
    }

    net::awaitable<void>
    http_client::impl::async_write_some(httplib::http::request_serializer& serializer, boost::system::error_code& ec)
    {
        co_return co_await net::co_spawn(
            strand_,
            [&]() -> net::awaitable<void>
            {
                auto s = stream_.load();
                if (!s)
                {
                    ec = net::error::make_error_code(net::error::not_connected);
                    co_return;
                }

                begin_io();
                co_await httplib::http::async_write_request_some(*s, serializer, ec);
                if (ec)
                {
                    if (ec != httplib::http::error::need_buffer)
                    {
                        co_await async_close();
                    }
                }
                end_io();
            },
            net::use_awaitable);
    }

    net::awaitable<void>
    http_client::impl::async_read(httplib::http::parser& parser,
                                  bool headers_only,
                                  boost::system::error_code& ec)
    {
        co_return co_await net::co_spawn(
            strand_,
            [&]() -> net::awaitable<void>
            {
                while (headers_only ? !parser.is_header_done() : !parser.is_done())
                {
                    co_await async_read_some(parser, ec);
                    if (ec)
                    {
                        break;
                    }
                }
            },
            net::use_awaitable);
    }

    net::awaitable<void>
    http_client::impl::async_read_some(httplib::http::parser& parser, boost::system::error_code& ec)
    {
        co_return co_await net::co_spawn(
            strand_,
            [&]() -> net::awaitable<void>
            {
                auto s = stream_.load();
                if (!s)
                {
                    ec = net::error::make_error_code(net::error::not_connected);
                    co_return;
                }
                begin_io();
                ec.clear();
                bool const header_done_at_entry = parser.is_header_done();

                auto pump_buffer = [&]() -> bool
                {
                    bool progressed = false;
                    while (buffer_.size() > 0 && !parser.is_done())
                    {
                        auto const data = static_cast<char const*>(buffer_.data().data());
                        auto const avail = buffer_.size();
                        if (!parser.is_header_done())
                        {
                            auto const n = parser.feed_head(data, avail, ec);
                            buffer_.consume(n);
                            if (n > 0)
                            {
                                progressed = true;
                            }
                            if (ec)
                            {
                                return progressed;
                            }
                            if (parser.is_header_done())
                            {
                                // 头部阶段只解析到头部结束；body 字节留在读缓冲里交给后续读取。
                                break;
                            }
                            if (n == 0)
                            {
                                ec = make_error_code(httplib::http::error::bad_line_ending);
                                return progressed;
                            }
                        }
                        else
                        {
                            auto const n = parser.feed_body(data, avail, ec);
                            buffer_.consume(n);
                            if (n > 0)
                            {
                                progressed = true;
                            }
                            if (ec)
                            {
                                return progressed;
                            }
                            if (n == 0)
                            {
                                if (!parser.is_done())
                                {
                                    ec = httplib::http::error::need_buffer;
                                }
                                return progressed;
                            }
                        }
                    }
                    return progressed;
                };

                for (;;)
                {
                    auto const progressed = pump_buffer();
                    if (ec || parser.is_done())
                    {
                        break;
                    }
                    if (!header_done_at_entry && parser.is_header_done())
                    {
                        // 本次调用只负责把头部解析完；body 留在缓冲区/连接上。
                        break;
                    }
                    if (progressed)
                    {
                        if (buffer_.size() == 0)
                        {
                            break;
                        }
                        continue;
                    }

                    auto mb = buffer_.prepare(httplib::detail::fixed_read_buffer::capacity_value);
                    if (mb.size() == 0)
                    {
                        ec = make_error_code(httplib::http::error::buffer_overflow);
                        break;
                    }
                    boost::system::error_code rd_ec;
                    auto const n = co_await s->async_read_some(mb, util::net_awaitable[rd_ec]);
                    if (rd_ec)
                    {
                        if (rd_ec == net::error::eof)
                        {
                            ec.clear();
                            parser.finish_eof(ec);
                        }
                        else
                        {
                            ec = rd_ec;
                        }
                        break;
                    }
                    if (n == 0)
                    {
                        ec = make_error_code(httplib::http::error::end_of_stream);
                        break;
                    }
                    buffer_.commit(n);
                }

                if (ec)
                {
                    if (ec != httplib::http::error::need_buffer)
                    {
                        co_await async_close();
                    }
                }
                end_io();
                if (parser.is_done())
                {
                    finish_io();
                    if (!parser.keep_alive())
                    {
                        co_await async_close();
                    }
                }
            },
            net::use_awaitable);
    }

    net::awaitable<void>
    http_client::impl::write_request(request::impl& req, boost::system::error_code& ec)
    {
        co_await co_connect(ec);
        if (ec)
        {
            co_return;
        }
        ec = co_await req.write_message();
    }

    net::awaitable<http_client::response_result>
    http_client::impl::async_send_request_lazy(request::impl& req)
    {
        req.prepare_for_send();
        prepare_request(req);
        req.attach(this, strand_);

        boost::system::error_code ec;
        co_await write_request(req, ec);
        // 复用连接池里的死连接：header 尚未写出时透明重连并重发一次。
        if (ec && is_retryable(ec) && !req.header_done())
        {
            ec = {};
            co_await async_close();
            req.reset_serializer();
            co_await write_request(req, ec);
        }
        if (ec)
        {
            co_return ec;
        }
        co_return co_await read_response_lazy(req.base().method());
    }
    net::awaitable<httplib::client::http_client::response_result>
    http_client::impl::read_response_lazy(httplib::http::method method)
    {
        co_return co_await net::co_spawn(
            strand_,
            [&]() -> net::awaitable<httplib::client::http_client::response_result>
            {
                // 新响应从干净的缓冲区开始（上一连接/上一响应可能残留字节）。
                buffer_.clear();

                auto header_parser = std::make_unique<httplib::http::parser>();
                header_parser->skip(method == httplib::http::method::head);
                header_parser->header_limit(header_limit_.load());
                header_parser->body_limit(body_limit_.load());

                boost::system::error_code ec;
                co_await async_read(*header_parser, true, ec);
                if (ec)
                {
                    co_return ec;
                }
                auto resp = client::response::impl::create(std::move(header_parser), shared_from_this());
                {
                    // 响应头已到手，写侧结束；余下的“响应体是否读完”由 read_impl_ 跟踪。
                    std::unique_lock<std::recursive_mutex> lck(stream_mutex_);
                    write_impl_.reset();
                }
                co_return resp;
            },
            net::use_awaitable);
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
                    co_await async_close();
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
                    co_await async_close();
                }
                co_return make_error_code(error::too_many_redirects);
            }

            get_logger()->trace("redirect {} -> {}", req_msg.base().target(), std::string_view(loc));

            // 逐块丢弃 redirect 响应的 body，保证连接可复用且不整体读入内存
            boost::system::error_code drain_ec;
            co_await resp.drain(drain_ec);
            if (drain_ec)
            {
                co_await async_close();
            }

            // Absolute URL (cross-domain) create new impl; network-path
            // references ("//host/path") inherit the current scheme.
            std::string target;
            auto classified = detail::classify_location(loc, scheme_);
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

                if (new_host != host_ || new_port != port_ || new_ssl != (scheme_ == url::scheme::tls))
                {
                    // CL-02: 跨 origin 重定向时移除 origin-bound 敏感头，避免认证凭据泄露到新主机
                    // 借一个 httplib::headers 视图过去
                    auto req_headers = httplib::headers::impl::borrow(req_msg.base());
                    detail::strip_origin_bound_headers(req_headers);

                    req_msg.base().target(new_target);

                    auto new_impl = std::make_shared<impl>(strand_.get_inner_executor(),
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
    http_client::impl::begin_io()
    {
        auto s = stream_.load();
        if (!s)
        {
            return;
        }
        switch (timeout_policy_.load())
        {
            case httplib::client::http_client::timeout_policy::overall:
            {
                if (!overall_timer_active_.load())
                {
                    s->expires_after(timeout_.load());
                    overall_timer_active_.store(true);
                }
            }
            break;
            case httplib::client::http_client::timeout_policy::step:
                s->expires_after(timeout_.load());
                break;
            case httplib::client::http_client::timeout_policy::never:
                s->expires_never();
                break;
            default:
                break;
        }
    }

    void
    http_client::impl::end_io()
    {
        switch (timeout_policy_.load())
        {
            case http_client::timeout_policy::step:
            case http_client::timeout_policy::never:
                finish_io();
                break;
            default:
                break;
        }
    }

    void
    http_client::impl::finish_io()
    {
        overall_timer_active_.store(false);
        if (auto s = stream_.load())
        {
            s->expires_never();
        }
    }
    void
    http_client::impl::prepare_request(request::impl& req)
    {
        auto& msg = req.base();
        if (msg.find(httplib::http::field_name(httplib::http::field::host)) == msg.end())
        {
            msg.set(httplib::http::field::host, host_value_);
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
    net::awaitable<void>
    http_client::impl::co_connect(boost::system::error_code& ec)
    {
        finish_io();
        begin_io();

        if (!is_open() || !co_await async_is_alive())
        {
            co_await async_close();

            auto ca_cert = ca_cert_.load();
            auto stream_result
                = httplib::detail::http_stream::create(strand_,
                                                       host_,
                                                       scheme_ == url::scheme::tls,
                                                       verify_ssl_.load(),
                                                       ca_cert ? std::string_view(*ca_cert) : std::string_view {});
            if (!stream_result)
            {
                ec = stream_result.error();
                co_return;
            }
            auto s = std::make_shared<httplib::detail::http_stream>(std::move(*stream_result));
            stream_.store(s);

            apply_rate_limits();

            boost::system::error_code addr_ec;
            auto addr = net::ip::make_address(host_, addr_ec);
            if (!addr_ec)
            {
                co_await s->async_connect(tcp::endpoint(addr, port_), ec);
            }
            else
            {
                auto endpoints
                    = co_await resolver_.async_resolve(host_, std::to_string(port_), util::net_awaitable[ec]);
                if (!ec)
                {
                    co_await s->async_connect(endpoints, ec);
                }
            }
            if (ec)
            {
                get_logger()->warn("connect [{}] error {}", url::make_url_value(host_, port_, scheme_), ec.message());
                co_await async_close();
                co_return;
            }
        }
        end_io();
    }

    std::shared_ptr<lazy_request>
    http_client::impl::create_lazy_request()
    {
        // 工厂语义：每次返回新对象。请求互斥由 begin_write() 在真正开始发送时裁决；
        // 但 writer 只要存活就占用连接（live_writers_），见 has_active_session()。
        return std::make_shared<lazy_request_impl>(strand_, shared_from_this());
    }

    boost::system::error_code
    http_client::impl::begin_write(std::shared_ptr<lazy_request_impl> const& writer)
    {
        std::unique_lock<std::recursive_mutex> lck(stream_mutex_);

        // 上一条响应体还没读完：这条连接上不能再发下一个请求。
        if (!read_impl_.expired())
        {
            return make_error_code(error::already_in_use);
        }

        // 已有请求在写或等待响应头。包括 writer 自己：同一条连接上不允许 pipeline
        // 第二个请求，否则读走第一个响应后第二个响应残留、连接回池即协议 desync。
        if (!write_impl_.expired())
        {
            return make_error_code(error::already_in_use);
        }

        write_impl_ = writer;
        return {};
    }

    net::awaitable<void>
    http_client::impl::async_close()
    {
        co_await net::dispatch(strand_, net::use_awaitable);
        resolver_.cancel();
        if (auto s = stream_.exchange(nullptr); s)
        {
            boost::system::error_code ec;
            s->close(ec);
        }
    }
    std::future<void>
    http_client::impl::close()
    {
        return net::co_spawn(
            strand_,
            [self = shared_from_this()]() -> net::awaitable<void>
            {
                co_await self->async_close();
                co_return;
            },
            net::use_future);
    }

    net::awaitable<bool>
    http_client::impl::async_is_alive() const
    {
        co_await net::dispatch(strand_, net::use_awaitable);

        auto s = stream_.load();
        if (!s || !s->is_open())
        {
            co_return false;
        }
        boost::system::error_code ec;
        co_return s->is_peer_alive(ec);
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
        return impl_->host_;
    }

    uint16_t
    http_client::port() const
    {
        return impl_->port_;
    }

    httplib::url::scheme
    http_client::scheme() const
    {
        return impl_->scheme_;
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
            impl->strand_,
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
