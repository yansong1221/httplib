#include "session.hpp"
#include "server_impl.h"
#include "body/source.hpp"
#include "http/accept_content.hpp"
#include "http/error.h"
#include "httplib/server/response.hpp"
#include "httplib/server/router.hpp"
#include "httplib/server/server.hpp"
#include "request_impl.hpp"
#include "request_parser.hpp"
#include "response_impl.hpp"
#include "stream/detect_ssl.hpp"
#include "util/logging.hpp"
#include "websocket_conn_impl.hpp"
#include <boost/algorithm/string/join.hpp>
#include <boost/asio/experimental/awaitable_operators.hpp>
#include <boost/asio/this_coro.hpp>
#include <boost/asio/write.hpp>
#include "httplib/util/string_util.hpp"
#include <algorithm>
#include <cassert>
#include <cstring>
#include <tuple>

namespace httplib::server
{

    namespace detail
    {

        /// Range 响应不得压缩：206 的 body 就是原始文件的字节区间，Content-Range 描述的
        /// 正是这些原始字节；压缩会改写传输字节，使二者不再对应（Express/nginx/Apache
        /// 同此处理）。判据取状态码 206，再补一条 Content-Range 头存在性，以覆盖状态被写成
        /// 200 却仍带区间的脏响应。
        inline bool
        is_range_response(response const& resp)
        {
            return resp.result() == http::status::partial_content || !resp[http::field::content_range].empty();
        }

        /// 仅 debug 日志启用时才计时的 RAII 计时器；stop() 可提前定格，析构兜底。
        /// 日志级别关闭时构造、stop 与析构都不读时钟。
        class debug_timer
        {
          public:
            explicit debug_timer(spdlog::logger const* logger) noexcept
                : active_(logger && logger->should_log(spdlog::level::debug))
            {
                if (active_)
                {
                    start_ = std::chrono::steady_clock::now();
                }
            }

            debug_timer(debug_timer const&) = delete;
            debug_timer& operator=(debug_timer const&) = delete;

            ~debug_timer() noexcept
            {
                (void) stop();
            }

            std::chrono::milliseconds
            stop() noexcept
            {
                if (!active_)
                {
                    return {};
                }
                active_ = false;
                return std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - start_);
            }

          private:
            std::chrono::steady_clock::time_point start_ {};
            bool active_ = false;
        };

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

#ifdef HTTPLIB_ENABLED_COMPRESS
        /// 内容协商：命中可压缩类型时设置 Content-Encoding，body_writer 写 body 时自动压缩。
        /// Range 响应必须跳过，否则传输字节与 Content-Range 不再对应。
        inline void
        apply_content_negotiation(request const& req, response& resp, runtime_config const* config)
        {
            if (is_range_response(resp))
            {
                return;
            }
            if (auto accept_encoding = req[http::field::accept_encoding]; !accept_encoding.empty())
            {
                if (auto encoding = httplib::http::encoding_content::select_encoding(accept_encoding);
                    !encoding.empty())
                {
                    if (auto content_type = resp[http::field::content_type]; config->compress(content_type))
                    {
                        resp.set(http::field::content_encoding, encoding);
                    }
                }
            }
        }
#endif

    } // namespace detail

    session::state_t
    session::make_initial_state(tcp::socket&& stream, http_server::impl const& server_impl)
    {
        using protocol = http_server::impl::listen_protocol;

#ifdef HTTPLIB_ENABLED_SSL
        if (server_impl.protocol() == protocol::tls)
        {
            // 专用 TLS 监听：直接进入握手阶段，不存在 detect_state 与协议探测。
            auto const& ssl_ctx = server_impl.ssl_context();
            return state_t { std::in_place_type<tls_handshake_state>,
                             httplib::detail::http_stream::tls_stream(
                                 httplib::detail::http_stream::plain_stream(std::move(stream)),
                                 ssl_ctx) };
        }
#endif
        if (server_impl.protocol() == protocol::plain)
        {
            // 明文监听直接进入 HTTP 阶段，省去每个连接一次 detect_state。
            return state_t { std::in_place_type<http_state>,
                             httplib::detail::http_stream(
                                 httplib::detail::http_stream::plain_stream(std::move(stream))) };
        }
        // 混合监听（配置证书后调用 listen）：每个连接探测一次明文/TLS。
        return state_t { std::in_place_type<detect_state>, std::move(stream) };
    }

    session::session(tcp::socket&& stream,
                     std::shared_ptr<http_server::impl> server_impl,
                     std::size_t core_index)
        : server_impl_(std::move(server_impl))
        , core_index_(core_index)
        , read_timeout_entry_(server_impl_->scheduler_for(core_index))
        , write_timeout_entry_(server_impl_->scheduler_for(core_index))
        , last_activity_(std::chrono::steady_clock::now())
        , state_(make_initial_state(std::move(stream), *server_impl_))
    {
    }

    session::~session()
    {
        // 正常情况下连接完成回调会先摘链；若执行器提前销毁导致回调未执行，
        // 这里兜底摘除，避免留下悬空链表节点。
        server_impl_->unlink_session(*this);
    }

    net::io_context::executor_type
    session::executor() const noexcept
    {
        return server_impl_->workers_.core(core_index_).ioc.get_executor();
    }

    void
    session::abort()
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
                if constexpr (std::is_same_v<T, detect_state>)
                {
                    st.stream.socket().close(ec);
                }
#ifdef HTTPLIB_ENABLED_SSL
                else if constexpr (std::is_same_v<T, tls_handshake_state>)
                {
                    st.stream->shutdown(ec);
                }
#endif
                else if constexpr (std::is_same_v<T, http_state>)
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
    session::run()
    {
        read_timeout_entry_.bind(weak_from_this(), &session::on_read_timeout);
        write_timeout_entry_.bind(weak_from_this(), &session::on_write_timeout);

        // run() 在所属核线程上执行，state_ 只在此处、时间轮回调与 abort() 中访问。
        for (;;)
        {
            if (abort_)
            {
                break;
            }

            auto next = co_await std::visit(
                [this](auto& st) -> net::awaitable<state_t>
                {
                    return session::step(*this, st);
                },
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

        // 释放连接级复用的槽位（打破 request::impl::conn_ -> session 的引用环），
        // 再无条件收敛到 closed_state：释放 state 中持有的 stream / conn / request。
        req_slot_.reset();
        resp_slot_.reset();
        state_.emplace<closed_state>();
        co_return;
    }

    request&
    session::acquire_request(tcp::endpoint const& local_endp,
                             tcp::endpoint const& remote_endp,
                             bool is_ssl,
                             std::uint64_t header_limit,
                             std::uint64_t body_limit,
                             httplib::form_data::param const* form_data_params)
    {
        auto* arena = connection_arena_.resource();
        if (!req_slot_)
        {
            auto self_ptr = shared_from_this();
            req_slot_ = std::make_unique<request>(request::impl::make_request(self_ptr,
                                                                             local_endp,
                                                                             remote_endp,
                                                                             is_ssl,
                                                                             arena,
                                                                             header_limit,
                                                                             body_limit,
                                                                             form_data_params));
        }
        else
        {
            get_impl(*req_slot_)
                .restart(local_endp, remote_endp, is_ssl, arena, header_limit, body_limit, form_data_params);
        }
        return *req_slot_;
    }

    response&
    session::acquire_response(unsigned int version, bool keep_alive)
    {
        auto* arena = connection_arena_.resource();
        if (!resp_slot_)
        {
            auto self_ptr = shared_from_this();
            // response 未声明移动构造，直接 new 出对象交给 unique_ptr（无额外分配）。
            resp_slot_ = std::unique_ptr<response>(
                new response(response::impl::create(version, keep_alive, std::move(self_ptr), arena)));
        }
        else
        {
            get_impl(*resp_slot_).restart(version, keep_alive);
        }
        return *resp_slot_;
    }

    net::awaitable<session::state_t>
    session::step(session& self, detect_state& st)
    {
        boost::system::error_code ec;
#ifdef HTTPLIB_ENABLED_SSL
        if (auto const& ssl_ctx = self.server_impl_->ssl_context(); ssl_ctx)
        {
            timeout_scope guard(
                self.read_timeout_entry_, self.read_timeout_token_, self.server_impl_->read_timeout());
            bool is_ssl = co_await httplib::detail::async_detect_ssl(
                st.stream, self.read_buffer_, util::net_awaitable[ec]);
            if (ec)
            {
                LOG_TRACE(self.server_impl_->get_logger(), "async_detect_ssl failed: {}", ec.message());
                co_return state_t { std::in_place_type<closed_state> };
            }
            if (is_ssl)
            {
                co_return state_t { std::in_place_type<tls_handshake_state>,
                                    httplib::detail::http_stream::tls_stream(std::move(st.stream), ssl_ctx) };
            }
        }
#endif
        co_return state_t { std::in_place_type<http_state>,
                            httplib::detail::http_stream(std::move(st.stream)) };
    }

#ifdef HTTPLIB_ENABLED_SSL
    net::awaitable<session::state_t>
    session::step(session& self, tls_handshake_state& st)
    {
        boost::system::error_code ec;
        timeout_scope guard(self.read_timeout_entry_, self.read_timeout_token_, self.server_impl_->read_timeout());
        auto bytes_used = co_await st.stream->async_handshake(ssl::stream_base::server,
                                                              self.read_buffer_.data(),
                                                              util::net_awaitable[ec]);
        if (ec)
        {
            LOG_TRACE(self.server_impl_->get_logger(), "ssl handshake failed: {}", ec.message());
            co_return state_t { std::in_place_type<closed_state> };
        }
        self.read_buffer_.consume(bytes_used);

        co_return state_t { std::in_place_type<http_state>,
                            httplib::detail::http_stream(std::move(st.stream)) };
    }
#endif

    net::awaitable<session::state_t>
    session::step(session& self, http_state& st)
    {
        auto& stream = st.stream;
        auto& server_impl = self.server_impl_;
        boost::system::error_code ec;
        auto& _router = server_impl->router_backend();

        auto local_endp = stream.socket().local_endpoint(ec);
        auto remote_endp = stream.socket().remote_endpoint(ec);

        // 端点格式化只用于诊断日志；不要为未启用的日志级别在每条连接上构造字符串。
        auto format_endpoints = [&local_endp, &remote_endp]()
        {
            return fmt::format("({}:{} -> {}:{})",
                               remote_endp.address().to_string(),
                               remote_endp.port(),
                               local_endp.address().to_string(),
                               local_endp.port());
        };

        for (;;)
        {
            // 进入请求边界：没有预读残留时把连接读缓冲归还池，空闲连接不再持有 16KB。
            if (self.read_buffer_.size() == 0)
            {
                self.read_buffer_.release();
            }

            auto const* config = server_impl->config();
            // 每 512 次请求在边界重建连接级槽位并 reset arena，限制长连接内存高水位；
            // 其余请求直接原地复用 request / response，保留 header map 与序列化器容量。
            if (self.http_requests_ != 0 && self.http_requests_ % 512 == 0)
            {
                self.req_slot_.reset();
                self.resp_slot_.reset();
                self.connection_arena_.reset();
            }
            ++self.http_requests_;
            self.last_activity_ = std::chrono::steady_clock::now();

            // 解析器随 request::impl 连接级复用；头部字段由 llhttp 填充到其消息字段集合。
            auto& req = self.acquire_request(local_endp,
                                             remote_endp,
                                             stream.is_ssl(),
                                             server_impl->header_limit(),
                                             server_impl->body_limit(),
                                             &config->form_data);

            // 原地读取并解析请求头：不再每请求套一层 read_header 协程帧。
            bool borrowed_read_buffer = false;
            {
#ifndef NDEBUG
                // socket I/O 直接在调用方协程上执行，必须在连接所属核执行器上。
                auto const current_executor = co_await net::this_coro::executor;
                assert(current_executor == net::any_io_executor(self.executor())
                       && "session::step(http_state) must run on the connection's core executor");
#endif
                // 读空闲超时由本核周期性扫描器统一判定，避免每请求两次时间轮操作。
                self.awaiting_read_ = true;
                ec.clear();
                auto& parser = get_impl(req).parser();
                auto& read_buffer = self.read_buffer_;
                for (;;)
                {
                    if (read_buffer.size() != 0)
                    {
                        borrowed_read_buffer = true;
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
                    // 请求头值可直接借用其中字节；仅当头部后有残留时才转入连接读缓冲。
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
                        self.last_activity_ = std::chrono::steady_clock::now();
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
                    self.last_activity_ = std::chrono::steady_clock::now();
                    read_buffer.commit(n);
                }
                self.awaiting_read_ = false;
            }
            if (ec)
            {
                LOG_TRACE(config->logger, "read http header failed: {}", ec.message());
                co_return state_t { std::in_place_type<closed_state> };
            }

            // 投机缓冲跨请求稳定，头值可直接借用；若头来自连接读缓冲（半包续读/管道化
            // 残留），后续读取可能 compact 该缓冲，先把借用值转为自有缓冲。
            if (borrowed_read_buffer)
            {
                get_impl(req).get().materialize_borrowed_values();
            }

            if (httplib::http::is_websocket_upgrade(get_impl(req).get()))
            {
                LOG_TRACE(config->logger, "ws upgrade {}", req.target());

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
                    // 移交 request 的所有权：先把借用投机缓冲的头值转为自有，
                    // 否则 http_state 销毁后这些 string_view 将悬垂。
                    get_impl(req).get().materialize_borrowed_values();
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
                LOG_DEBUG(config->logger, "ws upgrade miss ws routes, downgrade to http {}", req.target());
            }
            auto& resp = self.acquire_response(get_impl(req).get().version(),
                                                get_impl(req).get().keep_alive());
            detail::debug_timer total_timer(config->logger.get());
            auto handler_ms = std::chrono::milliseconds::zero();

            try
            {
                auto match = _router.pre_routing(req);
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
                        auto self_ptr = self.shared_from_this();
                        auto cont_resp = response::impl::create(get_impl(req).get().version(),
                                                                true,
                                                                self_ptr,
                                                                self.connection_arena_.resource());
                        cont_resp.set_empty_content(http::status::continue_);
                        if (!co_await self.async_write(req, cont_resp, config))
                        {
                            co_return state_t { std::in_place_type<closed_state> };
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
                            LOG_TRACE(config->logger, "read http body failed: {}", body_ec.message());
                            co_return state_t { std::in_place_type<closed_state> };
                        }
                    }
                }

                // 全局切面、路由处理器（或 404/405）、not-found / post-routing handler
                // 统一由 dispatch 收口，未命中路由也走同一条管线。
                detail::debug_timer handler_timer(config->logger.get());
                bool executed = true;
                if (!_router.try_dispatch_sync(match, req, resp))
                {
                    executed = co_await _router.dispatch(std::move(match), req, resp);
                }
                handler_ms = handler_timer.stop();

                if (!executed && resp.result() == httplib::http::status::not_found && !get_impl(resp).header_sent())
                {
                    // before 返回 false 却没写响应：会落回默认 404 页，通常是中间件的 bug。
                    LOG_DEBUG(config->logger,
                              "{} {} global before short-circuited without writing a response; serving default 404",
                              req.method_string(),
                              req.target());
                }

                if (!match.node)
                {
                    LOG_DEBUG(config->logger,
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
                LOG_ERROR(config->logger,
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
                LOG_ERROR(config->logger,
                          "unknown exception in handler for {} {} {}",
                          req.method_string(),
                          req.target(),
                          format_endpoints());
                resp.keep_alive(false);
                resp.set_error_content(http::status::internal_server_error);
            }

            if (req.method() == http::method::connect)
            {
                // 放行(<300)进入隧道；否则回写拒绝响应后结束本会话（不再继续读下一个请求）。
                if (resp.result_int() < 300)
                {
                    // CONNECT 升级：移交 request 所有权并作废复用槽位；
                    // 头值借用投机缓冲，须先转为自有。
                    get_impl(req).get().materialize_borrowed_values();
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
            auto const wres = self.try_write_response(req, resp, config, write_ec);
            if (wres == sync_write_status::fallback)
            {
                if (!co_await self.async_write(req, resp, config))
                {
                    co_return state_t { std::in_place_type<closed_state> };
                }
            }
            else
            {
                if (wres == sync_write_status::resume)
                {
                    write_ec = co_await self.resume_write_response(resp, config);
                }
                if (write_ec)
                {
                    co_return state_t { std::in_place_type<closed_state> };
                }
            }

            auto const total_ms = total_timer.stop();
            using namespace std::chrono_literals;
            LOG_DEBUG(config->logger,
                      "{} {} {} {} handler={}ms total={}ms",
                      req.method_string(),
                      req.target(),
                      resp.result_int(),
                      format_endpoints(),
                      handler_ms.count(),
                      total_ms.count());

            if (!resp.keep_alive())
            {
                co_await stream.async_close();
                co_return state_t { std::in_place_type<closed_state> };
            }
        }
    }

    net::awaitable<session::state_t>
    session::step(session& self, websocket_state& st)
    {
        auto conn = st.conn; // 保持强引用跨越 co_await
        co_await conn->run();
        co_return state_t { std::in_place_type<closed_state> };
    }

    net::awaitable<session::state_t>
    session::step(session& self, proxy_state& st)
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

    net::awaitable<session::state_t>
    session::step(session& self, closed_state& st)
    {
        (void)self;
        (void)st;
        co_return state_t { std::in_place_type<closed_state> };
    }

    std::chrono::steady_clock::duration
    session::read_timeout() const
    {
        return server_impl_->read_timeout();
    }
    std::uint64_t
    session::body_limit() const
    {
        return server_impl_->body_limit();
    }
    trusted_proxies const*
    session::get_trusted_proxies() const
    {
        return server_impl_->get_trusted_proxies();
    }

    std::chrono::steady_clock::duration
    session::write_timeout() const
    {
        return server_impl_->write_timeout();
    }

    net::awaitable<void>
    session::read_some(server_request_parser& parser, boost::system::error_code& ec)
    {
#ifndef NDEBUG
        auto const current_executor = co_await net::this_coro::executor;
        assert(current_executor == net::any_io_executor(executor()) && "session::read_some must run on the connection's core executor");
#endif
        auto* st = std::get_if<http_state>(&state_);
        if (!st)
        {
            ec = net::error::operation_aborted;
            co_return;
        }
        // 读空闲超时交由本核扫描器；本作用域仅标记「正在等待读」。
        struct read_wait_scope
        {
            session* self;
            explicit read_wait_scope(session* s) noexcept : self(s) { self->awaiting_read_ = true; }
            ~read_wait_scope() noexcept { self->awaiting_read_ = false; }
        } guard(this);
        auto& stream = st->stream;
        ec.clear();

        auto& body = parser.get().body();
        auto* out = static_cast<char*>(body.data);
        auto const cap = body.size;
        std::size_t written = 0;

        if (parser.is_done())
        {
            body.size = cap;
            co_return;
        }

        if (parser.kind() == server_request_parser::body_mode::content_length)
        {
            // 先消费头部读取时预取到连接读缓冲里的 body 前缀；只消费 body 剩余
            // 长度范围内的字节，多出的留给管道化的下一请求。
            if (read_buffer_.size() != 0 && parser.body_remaining() != 0)
            {
                auto const n = static_cast<std::size_t>(std::min<std::uint64_t>(
                    parser.body_remaining(),
                    static_cast<std::uint64_t>(std::min<std::size_t>(read_buffer_.size(), cap))));
                if (n != 0)
                {
                    auto const data = read_buffer_.data();
                    std::memcpy(out, data.data(), n);
                    read_buffer_.consume(n);
                    parser.consume_content_body(n);
                    written += n;
                }
            }

            if (parser.is_done() || written != 0)
            {
                body.size = cap - written;
                co_return;
            }

            // 后续字节直接从 socket 读入调用方目标缓冲（单次拷贝），读取长度
            // 严格不超过 body 剩余长度与目标剩余空间。一次只做一次 socket 读：
            // timeout_scope 覆盖本函数整段执行，循环填满整个目标缓冲会让读超时
            // 从“相邻两次读无进展”退化为“整个 body 总时长”。
            auto const want = static_cast<std::size_t>(std::min<std::uint64_t>(parser.body_remaining(), cap - written));
            auto const n = co_await stream.async_read_some(net::buffer(out + written, want), util::net_awaitable[ec]);
            if (!ec)
            {
                if (n == 0)
                {
                    ec = make_error_code(httplib::http::error::end_of_stream);
                }
                else
                {
                    last_activity_ = std::chrono::steady_clock::now();
                    written += n;
                    parser.consume_content_body(n);
                }
            }
            body.size = cap - written;
            co_return;
        }

        if (parser.kind() == server_request_parser::body_mode::chunked)
        {
            parser.resume_chunked();
            while (written < cap && !parser.is_done())
            {
                if (read_buffer_.size() != 0)
                {
                    auto const feed_cap = cap - written;
                    auto const feed_len = std::min(read_buffer_.size(), feed_cap);
                    auto const data = read_buffer_.data();
                    auto const r = parser.feed_chunked(static_cast<char const*>(data.data()),
                                                       feed_len,
                                                       out + written,
                                                       feed_cap,
                                                       ec);
                    read_buffer_.consume(r.consumed);
                    written += r.produced;
                    if (ec || parser.is_done())
                    {
                        break;
                    }
                    if (written != 0)
                    {
                        break;
                    }
                    if (r.consumed == 0)
                    {
                        ec = make_error_code(httplib::http::error::bad_line_ending);
                        break;
                    }
                    continue;
                }

                auto mb = read_buffer_.prepare(read_buffer_.max_size() - read_buffer_.size());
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
                last_activity_ = std::chrono::steady_clock::now();
                read_buffer_.commit(n);
            }
            body.size = cap - written;
            co_return;
        }

        body.size = cap;
    }

    net::awaitable<void>
    session::proxy_state::write_header(httplib::http::response_serializer& sr, boost::system::error_code& ec)
    {
        co_await httplib::http::async_write_response_header(stream, sr, ec);
    }

    net::awaitable<void>
    session::proxy_state::write(httplib::http::response_serializer& sr, boost::system::error_code& ec)
    {
        co_await httplib::http::async_write_response(stream, sr, ec);
    }

    session::sync_write_status
    session::try_write_response(request const& req,
                                response& resp,
                                runtime_config const* config,
                                boost::system::error_code& ec)
    {
        ec.clear();
        auto& impl = get_impl(resp);
        if (impl.stream_incomplete())
        {
            resp.keep_alive(false);
        }
        if (impl.header_sent())
        {
            return sync_write_status::done;
        }
#ifdef HTTPLIB_ENABLED_COMPRESS
        detail::apply_content_negotiation(req, resp, config);
#endif
        using sync_write_result = httplib::detail::body_writer<false, session>::sync_write_result;
        switch (impl.writer().try_write_message_coalesced_sync(req.method() == http::method::head, ec))
        {
            case sync_write_result::done:
                if (ec)
                {
                    LOG_TRACE(config->logger, "write http body failed: {}", ec.message());
                }
                return sync_write_status::done;
            case sync_write_result::resume_async:
                return sync_write_status::resume;
            default:
                return sync_write_status::fallback;
        }
    }

    net::awaitable<boost::system::error_code>
    session::resume_write_response(response& resp, runtime_config const* config)
    {
        auto ec = co_await get_impl(resp).writer().resume_write_after_partial();
        if (ec)
        {
            LOG_TRACE(config->logger, "write http body failed: {}", ec.message());
        }
        co_return ec;
    }

    bool
    session::try_write_header(httplib::http::response_serializer& sr, boost::system::error_code& ec)
    {
        auto* st = std::get_if<http_state>(&state_);
        if (!st)
        {
            ec = net::error::operation_aborted;
            return true;
        }
        auto& stream = st->stream;
        if (stream.is_ssl())
        {
            return false;
        }
        ec.clear();
        auto& sock = stream.socket();
        while (!sr.is_header_done())
        {
            sr.prepare_header();
            auto const bufs = sr.buffers();
            if (bufs.empty())
            {
                return true;
            }
            auto const n = sock.write_some(bufs, ec);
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
        return true;
    }

    bool
    session::try_write(httplib::http::response_serializer& sr, boost::system::error_code& ec)
    {
        auto* st = std::get_if<http_state>(&state_);
        if (!st)
        {
            ec = net::error::operation_aborted;
            return true;
        }
        auto& stream = st->stream;
        if (stream.is_ssl())
        {
            return false;
        }
        ec.clear();
        auto& sock = stream.socket();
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
            auto const n = sock.write_some(bufs, ec);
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

    net::awaitable<void>
    session::write_header(httplib::http::response_serializer& sr, boost::system::error_code& ec)
    {
#ifndef NDEBUG
        auto const current_executor = co_await net::this_coro::executor;
        assert(current_executor == net::any_io_executor(executor()) && "session::write_header must run on the connection's core executor");
#endif
        auto* st = std::get_if<http_state>(&state_);
        if (!st)
        {
            ec = net::error::operation_aborted;
            co_return;
        }
        auto& stream = st->stream;
        timeout_scope guard(write_timeout_entry_, write_timeout_token_, write_timeout());
        co_await httplib::http::async_write_response_header(stream, sr, ec);
    }

    net::awaitable<void>
    session::write(httplib::http::response_serializer& sr, boost::system::error_code& ec)
    {
#ifndef NDEBUG
        auto const current_executor = co_await net::this_coro::executor;
        assert(current_executor == net::any_io_executor(executor()) && "session::write must run on the connection's core executor");
#endif
        auto* st = std::get_if<http_state>(&state_);
        if (!st)
        {
            ec = net::error::operation_aborted;
            co_return;
        }
        auto& stream = st->stream;
        timeout_scope guard(write_timeout_entry_, write_timeout_token_, write_timeout());
        co_await httplib::http::async_write_response(stream, sr, ec);
    }

    net::awaitable<bool>
    session::async_write(request const& req, response& resp, runtime_config const* config)
    {
        auto& impl = get_impl(resp);
        if (get_impl(resp).stream_incomplete())
        {
            resp.keep_alive(false);
        }

        if (impl.header_sent())
        {
            co_return true;
        }

#ifdef HTTPLIB_ENABLED_COMPRESS
        detail::apply_content_negotiation(req, resp, config);
#endif
        auto& writer = get_impl(resp).writer();

        // HEAD 只写头，一个 body 字节都不写。body 仍留在 source_ 里不消费——这样
        // prepare_payload 照样按真实 source 算出分帧，HEAD 的头与同一 URL 的 GET 逐字相同
        // （RFC 9112 §6.3）。不要改成"先 discard_body() 再整消息写"：丢了 source 之后分帧
        // 无从重算，配了 Content-Encoding 时会落成 Content-Length: 0（谎报资源为空）；而走完
        // 收尾写又会给 chunked 响应补上 "0\r\n\r\n" 终止块，那几字节就是 body。
        auto ec = co_await writer.write_message_coalesced(req.method() == http::method::head);
        if (ec)
        {
            LOG_TRACE(config->logger, "write http body failed: {}", ec.message());
            co_return false;
        }
        co_return true;
    }

    void
    session::check_read_idle(std::chrono::steady_clock::time_point now) noexcept
    {
        if (!awaiting_read_)
        {
            return;
        }
        auto const timeout_ns = server_impl_->workers_.core(core_index_).idle_timeout_ns.load(std::memory_order_relaxed);
        if (timeout_ns <= 0 || now - last_activity_ < std::chrono::nanoseconds(timeout_ns))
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
    session::on_read_timeout(void* owner, std::uint64_t token)
    {
        static_cast<session*>(owner)->handle_timeout(token, timeout_kind::read);
    }

    void
    session::on_write_timeout(void* owner, std::uint64_t token)
    {
        static_cast<session*>(owner)->handle_timeout(token, timeout_kind::write);
    }

    void
    session::handle_timeout(std::uint64_t token, timeout_kind kind)
    {
        // token 已被后续 timeout_scope 或本次处理递增时，说明回调已过期，直接忽略。
        auto& current = kind == timeout_kind::read ? read_timeout_token_ : write_timeout_token_;
        if (current != token)
        {
            return;
        }
        ++current;

        boost::system::error_code ec;
        std::visit(
            [&](auto& st)
            {
                using T = std::decay_t<decltype(st)>;
                if constexpr (std::is_same_v<T, detect_state>)
                {
                    st.stream.socket().close(ec);
                }
#ifdef HTTPLIB_ENABLED_SSL
                else if constexpr (std::is_same_v<T, tls_handshake_state>)
                {
                    st.stream->next_layer().socket().close(ec);
                }
#endif
                else if constexpr (std::is_same_v<T, http_state>)
                {
                    st.stream.socket().close(ec);
                }
            },
            state_);
    }

} // namespace httplib::server
