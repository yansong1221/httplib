#include "http1_session.hpp"
#include "http/error.h"
#include "http/request_parser.h"
#include "http1_exchange.hpp"
#include "httplib/server/response.hpp"
#include "httplib/server/router.hpp"
#include "httplib/server/server.hpp"
#include "server/core/alt_svc.hpp"
#include "server/core/content_negotiation.hpp"
#include "server/core/debug_timer.hpp"
#include "server/core/dispatcher.hpp"
#include "server/core/exchange.hpp"
#include "server/request_impl.hpp"
#include "server/response_impl.hpp"
#include "server/server_impl.h"
#include "server/websocket_conn_impl.hpp"
#include "util/logging.hpp"
#include <algorithm>
#include <boost/asio/experimental/awaitable_operators.hpp>
#include <boost/asio/this_coro.hpp>
#include <boost/asio/write.hpp>
#include <cassert>
#include <cstring>
#include <string>
#include <string_view>

namespace httplib::server
{

    namespace detail
    {
        /// dispatcher 日志回调上下文：端点格式化只在日志级别实际启用时执行。
        struct endpoint_log_context
        {
            tcp::endpoint const* local = nullptr;
            tcp::endpoint const* remote = nullptr;
        };

        std::string
        format_endpoints(void* owner)
        {
            auto const& endpoints = *static_cast<endpoint_log_context*>(owner);
            auto const& local_endp = *endpoints.local;
            auto const& remote_endp = *endpoints.remote;
            return fmt::format("({}:{} -> {}:{})",
                               remote_endp.address().to_string(),
                               remote_endp.port(),
                               local_endp.address().to_string(),
                               local_endp.port());
        }

        template <typename S1, typename S2>
        net::awaitable<void>
        transfer(S1& from, S2& to, size_t& bytes_transferred)
        {
            bytes_transferred = 0;
            uint8_t buffer[8196] = { 0 };
            boost::system::error_code ec;

            for (;;)
            {
                auto bytes = co_await from.async_read_some(net::buffer(buffer), util::net_awaitable[ec]);
                if (ec || bytes == 0)
                {
                    if (bytes > 0)
                    {
                        co_await net::async_write(to, net::buffer(buffer, bytes), util::net_awaitable[ec]);
                    }

                    to.shutdown(net::socket_base::shutdown_send, ec);
                    co_return;
                }
                co_await net::async_write(to, net::buffer(buffer, bytes), util::net_awaitable[ec]);
                if (ec)
                {
                    from.shutdown(net::socket_base::shutdown_receive, ec);
                    co_return;
                }
                bytes_transferred += bytes;
            }
        }

    } // namespace detail

    http1_session::http1_session(httplib::detail::http_stream stream,
                                 std::shared_ptr<http_server::impl> server_impl,
                                 std::size_t core_index,
                                 std::string prebuffer)
        : server_connection(core_index)
        , server_impl_(std::move(server_impl))
        , write_timeout_entry_(server_impl_->scheduler_for(core_index))
        , state_(std::in_place_type<http_state>, std::move(stream))
    {
        if (!prebuffer.empty())
        {
            read_buffer_.append(prebuffer.data(), prebuffer.size());
        }
        exchange_ = std::make_unique<http1_exchange>(*this);
    }

    http1_session::~http1_session()
    {
        // 正常情况下连接完成回调会先摘链；若执行器提前销毁导致回调未执行，
        // 这里兜底摘除，避免留下悬空链表节点。
        server_impl_->unlink_session(*this);
    }

    net::any_io_executor
    http1_session::executor() const noexcept
    {
        return server_impl_->workers_.core(core_index_).executor;
    }

    trusted_proxies const*
    http1_session::get_trusted_proxies() const noexcept
    {
        return server_impl_->get_trusted_proxies();
    }

    bool
    http1_session::is_http_transport_active() const noexcept
    {
        return std::holds_alternative<http_state>(state_);
    }

    bool
    http1_session::can_sync_write() const noexcept
    {
        auto const* st = std::get_if<http_state>(&state_);
        return st && !st->stream.is_ssl();
    }

    std::size_t
    http1_session::buffered_size() const noexcept
    {
        return read_buffer_.size();
    }

    net::const_buffer
    http1_session::buffered_data() const noexcept
    {
        return read_buffer_.data();
    }

    void
    http1_session::consume_buffered(std::size_t n) noexcept
    {
        read_buffer_.consume(n);
    }

    net::awaitable<std::size_t>
    http1_session::fill_buffered(boost::system::error_code& ec)
    {
        ec.clear();
        auto* st = std::get_if<http_state>(&state_);
        if (!st)
        {
            ec = net::error::operation_aborted;
            co_return 0;
        }
        auto mb = read_buffer_.prepare(read_buffer_.max_size() - read_buffer_.size());
        if (mb.size() == 0)
        {
            ec = make_error_code(httplib::http::error::end_of_stream);
            co_return 0;
        }
        detail::read_wait_scope guard(read_idle_);
        auto const n = co_await st->stream.async_read_some(mb, util::net_awaitable[ec]);
        if (ec)
        {
            co_return 0;
        }
        if (n == 0)
        {
            ec = make_error_code(httplib::http::error::end_of_stream);
            co_return 0;
        }
        read_idle_.touch();
        read_buffer_.commit(n);
        co_return n;
    }

    net::awaitable<std::size_t>
    http1_session::read_transport(net::mutable_buffer buf, boost::system::error_code& ec)
    {
        ec.clear();
        auto* st = std::get_if<http_state>(&state_);
        if (!st)
        {
            ec = net::error::operation_aborted;
            co_return 0;
        }
        if (buf.size() == 0)
        {
            co_return 0;
        }
        detail::read_wait_scope guard(read_idle_);
        auto const n = co_await st->stream.async_read_some(buf, util::net_awaitable[ec]);
        if (ec)
        {
            co_return 0;
        }
        if (n == 0)
        {
            ec = make_error_code(httplib::http::error::end_of_stream);
            co_return 0;
        }
        read_idle_.touch();
        co_return n;
    }

    net::awaitable<void>
    http1_session::write_transport_header(httplib::http::response_serializer& sr, boost::system::error_code& ec)
    {
        auto* st = std::get_if<http_state>(&state_);
        if (!st)
        {
            ec = net::error::operation_aborted;
            co_return;
        }
        timeout_scope guard(write_timeout_entry_, write_timeout_token_, write_timeout());
        co_await httplib::http::async_write_response_header(st->stream, sr, ec);
    }

    net::awaitable<void>
    http1_session::write_transport_response(httplib::http::response_serializer& sr, boost::system::error_code& ec)
    {
        auto* st = std::get_if<http_state>(&state_);
        if (!st)
        {
            ec = net::error::operation_aborted;
            co_return;
        }
        timeout_scope guard(write_timeout_entry_, write_timeout_token_, write_timeout());
        co_await httplib::http::async_write_response(st->stream, sr, ec);
    }

    bool
    http1_session::try_write_transport_sync(httplib::http::response_serializer& sr, boost::system::error_code& ec)
    {
        auto* st = std::get_if<http_state>(&state_);
        if (!st)
        {
            ec = net::error::operation_aborted;
            return true;
        }
        auto& sock = st->stream.socket();
        ec.clear();
        for (;;)
        {
            if (sr.is_done())
            {
                return true;
            }
            sr.prepare(ec);
            if (ec)
            {
                return true;
            }
            if (sr.is_done())
            {
                return true;
            }
            auto const bufs = sr.buffers();
            if (bufs.empty())
            {
                return true;
            }
            // 小响应（头 + body <= 512B）拼进栈上连续缓冲后单次 write，
            // 取代两块 buffer 的 writev；sr.consume(n) 仍按头/body 分段推进状态。
            std::size_t n = 0;
            if (bufs.size() == 2 && net::buffer_size(bufs) <= 512)
            {
                char scratch[512];
                std::memcpy(scratch, bufs[0].data(), bufs[0].size());
                std::memcpy(scratch + bufs[0].size(), bufs[1].data(), bufs[1].size());
                n = sock.write_some(net::buffer(scratch, net::buffer_size(bufs)), ec);
            }
            else
            {
                n = sock.write_some(bufs, ec);
            }
            if (ec)
            {
                if (ec == net::error::would_block || ec == net::error::try_again)
                {
                    ec.clear();
                    return false;
                }
                return true;
            }
            sr.consume(n);
        }
    }

    void
    http1_session::abort()
    {
        if (abort_.exchange(true))
        {
            return;
        }
        // 唯一调用方是核线程上的停机流程，已在本连接所属核线程上，可直接关闭连接资源。
        std::visit(
            [](auto& st)
            {
                using T = std::decay_t<decltype(st)>;
                boost::system::error_code ec;
                if constexpr (std::is_same_v<T, http_state>)
                {
                    st.stream.close(ec);
                }
                else if constexpr (std::is_same_v<T, websocket_state>)
                {
                    if (st.conn)
                    {
                        st.conn->abort();
                    }
                }
                else if constexpr (std::is_same_v<T, proxy_state>)
                {
                    st.stream.close(ec);
                    st.details_->resolver.cancel();
                    st.details_->proxy_socket.close(ec);
                }
                // closed_state: 无操作
            },
            state_);
    }

    httplib::net::awaitable<void>
    http1_session::run()
    {
        write_timeout_entry_.bind(weak_from_this(), &http1_session::on_write_timeout);

        // run() 在所属核线程上执行，state_ 只在此处、时间轮回调与 abort() 中访问。
        for (;;)
        {
            if (abort_)
            {
                break;
            }

            auto next = co_await std::visit([this](auto& st) -> net::awaitable<state_t>
                                            { return http1_session::step(*this, st); },
                                            state_);

            std::visit(
                [this](auto&& st)
                {
                    using T = std::decay_t<decltype(st)>;
                    state_.emplace<T>(std::move(st));
                },
                std::move(next));

            if (std::holds_alternative<closed_state>(state_))
            {
                break;
            }
        }

        // 释放连接级复用的槽位（打破 request/response 的 conn_ -> exchange -> session 引用环），
        // 再无条件收敛到 closed_state：释放 state 中持有的 stream / conn / request。
        req_slot_.reset();
        resp_slot_.reset();
        state_.emplace<closed_state>();
        exchange_->shutdown();
        co_return;
    }

    request&
    http1_session::acquire_request(tcp::endpoint const& local_endp,
                                   tcp::endpoint const& remote_endp,
                                   bool is_ssl,
                                   std::uint64_t header_limit,
                                   std::uint64_t body_limit,
                                   httplib::form_data::param const* form_data_params)
    {
        auto* arena = connection_arena_.resource();
        exchange_->begin_request(arena, header_limit, body_limit);
        if (!req_slot_)
        {
            auto self_ptr = shared_from_this();
            std::shared_ptr<http_exchange> exchange_ref(self_ptr, exchange_.get());
            req_slot_ = std::make_unique<request>(request::impl::make_request(std::move(exchange_ref),
                                                                              local_endp,
                                                                              remote_endp,
                                                                              is_ssl,
                                                                              arena,
                                                                              body_limit,
                                                                              form_data_params));
        }
        else
        {
            get_impl(*req_slot_).restart(local_endp, remote_endp, is_ssl, arena, body_limit, form_data_params);
        }
        return *req_slot_;
    }

    response&
    http1_session::acquire_response(unsigned int version, bool keep_alive)
    {
        auto* arena = connection_arena_.resource();
        if (!resp_slot_)
        {
            auto self_ptr = shared_from_this();
            std::shared_ptr<http_exchange> exchange_ref(self_ptr, exchange_.get());
            // response 未声明移动构造，直接 new 出对象交给 unique_ptr（无额外分配）。
            resp_slot_ = std::unique_ptr<response>(
                new response(response::impl::create(version, keep_alive, std::move(exchange_ref), arena)));
        }
        else
        {
            get_impl(*resp_slot_).restart(version, keep_alive);
        }
        return *resp_slot_;
    }

    net::awaitable<http1_session::state_t>
    http1_session::step(http1_session& self, http_state& st)
    {
        auto& stream = st.stream;
        auto& server_impl = self.server_impl_;
        boost::system::error_code ec;
        auto& _router = server_impl->router_backend();

        auto local_endp = stream.socket().local_endpoint(ec);
        auto remote_endp = stream.socket().remote_endpoint(ec);

        for (;;)
        {
            // 进入请求边界：没有预读残留时把连接读缓冲归还池，空闲连接不再持有 16KB。
            if (self.read_buffer_.size() == 0)
            {
                self.read_buffer_.release();
            }

            auto* logger = server_impl->get_logger();
            // 每 512 次请求在边界重建连接级槽位并 reset arena，限制长连接内存高水位；
            // 其余请求直接原地复用 request / response，保留 header map 与序列化器容量。
            if (self.http_requests_ != 0 && self.http_requests_ % 512 == 0)
            {
                self.req_slot_.reset();
                self.resp_slot_.reset();
                // 解析器消息与响应序列化器都从 request arena 分配；必须先销毁它们，
                // 再 reset arena，否则残留对象会引用已归还的块（UAF）。
                self.exchange_->shutdown();
                self.connection_arena_.reset();
            }
            ++self.http_requests_;
            self.read_idle_.touch();

            // 解析器随 http1_exchange 连接级复用；头部字段由 picohttpparser 解析后填入消息字段集合。
            auto& req = self.acquire_request(local_endp,
                                             remote_endp,
                                             stream.is_ssl(),
                                             server_impl->header_limit(),
                                             server_impl->body_limit(),
                                             server_impl->get_form_data_params());

            // 原地读取并解析请求头：不再每请求套一层 read_header 协程帧。
            {
#ifndef NDEBUG
                // socket I/O 直接在调用方协程上执行，必须在连接所属核执行器上。
                auto const current_executor = co_await net::this_coro::executor;
                assert(current_executor == net::any_io_executor(self.executor())
                       && "http1_session::step(http_state) must run on the connection's core executor");
#endif
                // 读空闲超时由本核周期性扫描器统一判定，避免每请求两次时间轮操作。
                detail::read_wait_scope wait_scope(self.read_idle_);
                ec.clear();
                auto& parser = self.exchange_->parser();
                auto& read_buffer = self.read_buffer_;
                for (;;)
                {
                    if (read_buffer.size() != 0)
                    {
                        auto const data = read_buffer.data();
                        auto const consumed = parser.feed_head(static_cast<char const*>(data.data()), data.size(), ec);
                        read_buffer.consume(consumed);
                        if (ec || parser.headers_done())
                        {
                            break;
                        }
                        continue;
                    }

                    // 连接空闲时不持有堆上读缓冲：用连接内稳定的投机缓冲读取，
                    // 常见小请求无需分配连接级读缓冲；仅当头部后有残留时才转入连接读缓冲。
                    if (!read_buffer.allocated())
                    {
                        auto const n
                            = co_await stream.async_read_some(net::buffer(st.speculative), util::net_awaitable[ec]);
                        if (ec)
                        {
                            break;
                        }
                        if (n == 0)
                        {
                            ec = make_error_code(httplib::http::error::end_of_stream);
                            break;
                        }
                        self.read_idle_.touch();
                        auto const consumed = parser.feed_head(st.speculative, n, ec);
                        if (ec)
                        {
                            break;
                        }
                        if (consumed < n)
                        {
                            read_buffer.append(st.speculative + consumed, n - consumed);
                        }
                        if (parser.headers_done())
                        {
                            break;
                        }
                        continue;
                    }

                    if (read_buffer.size() == read_buffer.max_size())
                    {
                        ec = make_error_code(httplib::http::error::header_limit);
                        break;
                    }
                    auto mb = read_buffer.prepare(read_buffer.max_size() - read_buffer.size());
                    auto const n = co_await stream.async_read_some(mb, util::net_awaitable[ec]);
                    if (ec)
                    {
                        break;
                    }
                    if (n == 0)
                    {
                        ec = make_error_code(httplib::http::error::end_of_stream);
                        break;
                    }
                    self.read_idle_.touch();
                    read_buffer.commit(n);
                }
            }
            if (ec)
            {
                LOG_TRACE(logger, "read http header failed: {}", ec.message());
                co_return state_t { std::in_place_type<closed_state> };
            }

            if (httplib::http::is_websocket_upgrade(get_impl(req).get()))
            {
                LOG_TRACE(logger, "ws upgrade {}", req.target());

                // 路由在此一次判定并随构造移交：未命中 WS 路由的升级请求按普通
                // HTTP 请求处理（中间件与 404/405 语义照常），绝不静默关闭连接。
                auto ws_entry = _router.query_ws_handler(req);
                if (ws_entry)
                {
                    // 头部解析可能已把紧跟的 WebSocket 帧读进连接读缓冲，交给
                    // stream 作为初始读缓冲，避免丢帧。
                    std::string ws_prebuffer;
                    if (self.read_buffer_.size() != 0)
                    {
                        auto const data = self.read_buffer_.data();
                        ws_prebuffer.assign(static_cast<char const*>(data.data()), data.size());
                        self.read_buffer_.clear();
                        self.read_buffer_.release();
                    }
                    auto req_owned = std::move(req);
                    self.req_slot_.reset();
                    self.resp_slot_.reset();
                    auto conn = std::make_shared<websocket_conn_impl>(
                        server_impl,
                        httplib::websocket::stream(std::move(stream), ws_prebuffer),
                        std::move(req_owned),
                        std::move(*ws_entry),
                        self.core_index_);
                    co_return state_t { std::in_place_type<websocket_state>, std::move(conn) };
                }
                LOG_DEBUG(logger, "ws upgrade miss ws routes, downgrade to http {}", req.target());
            }
            auto& resp = self.acquire_response(get_impl(req).get().version(), get_impl(req).get().keep_alive());
            detail::debug_timer total_timer(logger);

            detail::endpoint_log_context endpoint_log { &local_endp, &remote_endp };
            std::chrono::milliseconds handler_ms {};
            dispatcher request_dispatcher(*server_impl);
            if (!request_dispatcher.try_dispatch_direct(req, resp))
            {
                dispatch_log_context dispatcher_log {};
                dispatcher_log.owner = &endpoint_log;
                dispatcher_log.format_endpoints = &detail::format_endpoints;
                auto self_ptr = self.shared_from_this();
                std::shared_ptr<http_exchange> exchange_ref(self_ptr, self.exchange_.get());
                auto dispatch_result
                    = co_await request_dispatcher.dispatch(std::move(exchange_ref), req, resp, dispatcher_log);
                if (dispatch_result.state == dispatcher::status::transport_failed)
                {
                    co_return state_t { std::in_place_type<closed_state> };
                }
                handler_ms = dispatch_result.handler_time;
            }

            if (req.method() == http::method::connect)
            {
                // 放行(<300)进入隧道；否则回写拒绝响应后结束本会话（不再继续读下一个请求）。
                if (resp.result_int() < 300)
                {
                    // CONNECT 升级：移交 request 所有权并作废复用槽位。
                    auto req_owned = std::move(req);
                    self.req_slot_.reset();
                    self.resp_slot_.reset();
                    co_return state_t { std::in_place_type<proxy_state>,
                                        std::move(stream),
                                        std::move(req_owned),
                                        self.executor() };
                }
                resp.keep_alive(false);
            }

            boost::system::error_code write_ec;
            if (!get_impl(resp).header_sent())
            {
#ifdef HTTPLIB_ENABLED_COMPRESS
                detail::apply_content_negotiation(req, resp, server_impl->get_compress_predicate());
#endif
                detail::apply_alt_svc(resp, server_impl->alt_svc_header());
            }
            auto const wres = self.exchange_->try_write_response(req, resp, write_ec);
            if (wres == http1_exchange::sync_write_status::fallback)
            {
                write_ec = co_await self.exchange_->async_write(req, resp);
            }
            else if (wres == http1_exchange::sync_write_status::resume)
            {
                write_ec = co_await self.exchange_->resume_write_after_partial(resp);
            }
            if (write_ec)
            {
                LOG_TRACE(logger, "write http body failed: {}", write_ec.message());
                co_return state_t { std::in_place_type<closed_state> };
            }

            auto const total_ms = total_timer.stop();
            LOG_DEBUG(logger,
                      "{} {} {} {} handler={}ms total={}ms",
                      req.method_string(),
                      req.target(),
                      resp.result_int(),
                      detail::format_endpoints(&endpoint_log),
                      handler_ms.count(),
                      total_ms.count());

            if (!resp.keep_alive())
            {
                co_await stream.async_close();
                co_return state_t { std::in_place_type<closed_state> };
            }
        }
    }

    net::awaitable<http1_session::state_t>
    http1_session::step(http1_session& self, websocket_state& st)
    {
        auto conn = st.conn; // 保持强引用跨越 co_await
        co_await conn->run();
        co_return state_t { std::in_place_type<closed_state> };
    }

    net::awaitable<http1_session::state_t>
    http1_session::step(http1_session& self, proxy_state& st)
    {
        auto& server_impl = self.server_impl_;
        auto& details = *st.details_;
        auto& req = details.req;
        auto target = req.target();
        auto pos = target.find(":");
        if (pos == std::string_view::npos || pos == target.size() - 1)
        {
            LOG_TRACE(server_impl->get_logger(), "http_proxy: invalid target: {}", target);
            co_return state_t { std::in_place_type<closed_state> };
        }

        auto host = target.substr(0, pos);
        auto port = target.substr(pos + 1);

        boost::system::error_code ec;
        auto results = co_await details.resolver.async_resolve(host, port, util::net_awaitable[ec]);
        if (ec)
        {
            LOG_TRACE(server_impl->get_logger(), "http_proxy: resolve failed {}: {}", host, ec.message());
            co_return state_t { std::in_place_type<closed_state> };
        }

        co_await net::async_connect(details.proxy_socket, results, util::net_awaitable[ec]);
        if (ec)
        {
            LOG_TRACE(server_impl->get_logger(), "http_proxy: connect failed {}: {}", host, ec.message());
            co_return state_t { std::in_place_type<closed_state> };
        }

        auto resp = response::impl::create(get_impl(req).get().version(),
                                           get_impl(req).get().keep_alive(),
                                           nullptr,
                                           self.connection_arena_.resource());
        get_impl(resp).base().reason("Connection Established");
        get_impl(resp).base().result(httplib::http::status::ok);
        get_impl(resp).content_length(0);
        httplib::detail::body_writer<false, proxy_state> writer(self.connection_arena_.resource(),
                                                                self.shared_from_this());
        writer.attach(&st, st.stream.get_executor());
        writer.base() = get_impl(resp).base();
        writer.set_empty();
        ec = co_await writer.write_message();
        if (ec)
        {
            LOG_TRACE(server_impl->get_logger(), "http_proxy: write response failed: {}", ec.message());
            co_return state_t { std::in_place_type<closed_state> };
        }

        // proxy
        using namespace net::experimental::awaitable_operators;
        size_t l2r_transferred = 0;
        size_t r2l_transferred = 0;
        co_await (detail::transfer(st.stream, details.proxy_socket, l2r_transferred)
                  && detail::transfer(details.proxy_socket, st.stream, r2l_transferred));
        co_return state_t { std::in_place_type<closed_state> };
    }

    net::awaitable<http1_session::state_t>
    http1_session::step(http1_session& self, closed_state& st)
    {
        (void)self;
        (void)st;
        co_return state_t { std::in_place_type<closed_state> };
    }

    std::chrono::steady_clock::duration
    http1_session::read_timeout() const noexcept
    {
        return server_impl_->read_timeout();
    }
    std::chrono::steady_clock::duration
    http1_session::write_timeout() const noexcept
    {
        return server_impl_->write_timeout();
    }

    net::awaitable<void>
    http1_session::proxy_state::write_header(httplib::http::response_serializer& sr, boost::system::error_code& ec)
    {
        co_await httplib::http::async_write_response_header(stream, sr, ec);
    }

    net::awaitable<void>
    http1_session::proxy_state::write(httplib::http::response_serializer& sr, boost::system::error_code& ec)
    {
        co_await httplib::http::async_write_response(stream, sr, ec);
    }

    void
    http1_session::check_read_idle(std::chrono::steady_clock::time_point now) noexcept
    {
        if (!read_idle_.awaiting_read)
        {
            return;
        }
        auto const timeout_ns
            = server_impl_->workers_.core(core_index_).idle_timeout_ns.load(std::memory_order_relaxed);
        if (!read_idle_.expired(now, timeout_ns))
        {
            return;
        }
        boost::system::error_code ec;
        std::visit(
            [&](auto& st)
            {
                using T = std::decay_t<decltype(st)>;
                if constexpr (std::is_same_v<T, http_state>)
                {
                    st.stream.socket().close(ec);
                }
            },
            state_);
    }

    // 时间轮挂在连接所属核的单线程 io_context 上，到期回调与 run()/step() 天然在
    // 同一线程串行执行；调度器在回调期间还持有 owner 的 shared_ptr，可直接处理。
    void
    http1_session::on_write_timeout(void* owner, std::uint64_t token)
    {
        static_cast<http1_session*>(owner)->handle_timeout(token);
    }

    void
    http1_session::handle_timeout(std::uint64_t token)
    {
        // token 已被后续 timeout_scope 或本次处理递增时，说明回调已过期，直接忽略。
        if (write_timeout_token_ != token)
        {
            return;
        }
        ++write_timeout_token_;

        boost::system::error_code ec;
        std::visit(
            [&](auto& st)
            {
                using T = std::decay_t<decltype(st)>;
                if constexpr (std::is_same_v<T, http_state>)
                {
                    st.stream.socket().close(ec);
                }
            },
            state_);
    }

} // namespace httplib::server
