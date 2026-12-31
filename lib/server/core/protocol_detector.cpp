#include "protocol_detector.hpp"
#include "httplib/util/use_awaitable.hpp"
#include "server/http1/http1_session.hpp"
#ifdef HTTPLIB_ENABLED_HTTP2
#include "server/http2/http2_session.hpp"
#endif
#include "server/server_impl.h"
#include "stream/detect_ssl.hpp"
#include "util/logging.hpp"
#include <algorithm>
#include <cstring>
#include <string>
#include <string_view>

namespace httplib::server
{
    namespace
    {
#ifdef HTTPLIB_ENABLED_HTTP2
        inline constexpr std::string_view h2c_client_preface = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";

        /// 判定缓冲内容是 h2c prior-knowledge 客户端前导：1=完整匹配，0=不匹配，-1=仍需更多字节。
        int
        match_h2c_preface(net::const_buffer buf) noexcept
        {
            auto const n = std::min(buf.size(), h2c_client_preface.size());
            if (n == 0)
            {
                return -1;
            }
            if (std::memcmp(buf.data(), h2c_client_preface.data(), n) != 0)
            {
                return 0;
            }
            return n >= h2c_client_preface.size() ? 1 : -1;
        }
#endif
    } // namespace

    protocol_detector::protocol_detector(tcp::socket&& socket,
                                         std::shared_ptr<http_server::impl> server_impl,
                                         std::size_t core_index)
        : server_connection(core_index)
        , server_impl_(std::move(server_impl))
        , read_timeout_entry_(server_impl_->scheduler_for(core_index))
        , state_(make_initial_state(std::move(socket), *server_impl_))
    {
    }

    protocol_detector::~protocol_detector()
    {
        // 正常情况下连接完成回调会先摘链；若执行器提前销毁导致回调未执行，
        // 这里兜底摘除，避免留下悬空链表节点。
        server_impl_->unlink_session(*this);
    }

    protocol_detector::state_t
    protocol_detector::make_initial_state(tcp::socket&& socket, http_server::impl const& server_impl)
    {
        using protocol = http_server::impl::listen_protocol;

#ifdef HTTPLIB_ENABLED_SSL
        if (server_impl.protocol() == protocol::tls)
        {
            // 专用 TLS 监听：直接进入握手阶段，不存在明文/TLS 探测。
            auto const& ssl_ctx = server_impl.ssl_context();
            return state_t { std::in_place_type<tls_handshake_state>,
                             httplib::detail::http_stream::tls_stream(
                                 httplib::detail::http_stream::plain_stream(std::move(socket)),
                                 ssl_ctx) };
        }
#endif
        // 明文监听（HTTP/2 开启时探测 h2c 前导）或混合监听：从明文探测开始。
        return state_t { std::in_place_type<plain_probe_state>, std::move(socket) };
    }

    std::string
    protocol_detector::take_buffered(httplib::detail::fixed_read_buffer& buffer)
    {
        std::string out;
        if (buffer.size() != 0)
        {
            auto const data = buffer.data();
            out.assign(static_cast<char const*>(data.data()), data.size());
            buffer.clear();
            buffer.release();
        }
        return out;
    }

    net::awaitable<void>
    protocol_detector::run()
    {
        read_timeout_entry_.bind(weak_from_this(), &protocol_detector::on_read_timeout);

        for (;;)
        {
            if (abort_)
            {
                break;
            }

            auto next = co_await std::visit([this](auto& st) -> net::awaitable<state_t>
                                            { return protocol_detector::step(*this, st); },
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

        state_.emplace<closed_state>();
        co_return;
    }

    net::awaitable<protocol_detector::state_t>
    protocol_detector::step(protocol_detector& /*self*/, closed_state& /*st*/)
    {
        co_return state_t { std::in_place_type<closed_state> };
    }

    net::awaitable<protocol_detector::state_t>
    protocol_detector::step(protocol_detector& self, plain_probe_state& st)
    {
        boost::system::error_code ec;
#ifdef HTTPLIB_ENABLED_SSL
        if (auto const& ssl_ctx = self.server_impl_->ssl_context(); ssl_ctx)
        {
            timeout_scope guard(self.read_timeout_entry_, self.read_timeout_token_, self.server_impl_->read_timeout());
            bool is_ssl
                = co_await httplib::detail::async_detect_ssl(st.stream, self.read_buffer_, util::net_awaitable[ec]);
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
#ifdef HTTPLIB_ENABLED_HTTP2
        {
            // 逐个字节确认是否匹配 h2c 客户端前导；一旦不匹配即按 HTTP/1 处理，
            // 已读字节留在连接读缓冲里交给后续请求头解析。
            timeout_scope guard(self.read_timeout_entry_, self.read_timeout_token_, self.server_impl_->read_timeout());
            for (;;)
            {
                auto const matched = match_h2c_preface(self.read_buffer_.data());
                if (matched == 0)
                {
                    break;
                }
                if (matched == 1)
                {
                    LOG_TRACE(self.server_impl_->get_logger(),
                              "h2c client preface detected, hand off to HTTP/2 frontend");
                    auto prebuffer = take_buffered(self.read_buffer_);
                    auto remote_endp = st.stream.socket().remote_endpoint(ec);
                    auto stream = httplib::detail::http_stream(std::move(st.stream));
                    auto h2 = std::make_shared<http2_session>(std::move(stream),
                                                              self.server_impl_,
                                                              self.core_index_,
                                                              std::move(prebuffer));
                    self.server_impl_->handoff_connection(self, std::move(h2), remote_endp);
                    co_return state_t { std::in_place_type<closed_state> };
                }
                auto const want = h2c_client_preface.size() - self.read_buffer_.size();
                auto mb = self.read_buffer_.prepare(want);
                auto const n = co_await st.stream.async_read_some(mb, util::net_awaitable[ec]);
                if (ec)
                {
                    LOG_TRACE(self.server_impl_->get_logger(), "detect h2c preface failed: {}", ec.message());
                    co_return state_t { std::in_place_type<closed_state> };
                }
                if (n == 0)
                {
                    co_return state_t { std::in_place_type<closed_state> };
                }
                self.read_buffer_.commit(n);
            }
        }
#endif
        LOG_TRACE(self.server_impl_->get_logger(), "hand off to HTTP/1 frontend");
        auto prebuffer = take_buffered(self.read_buffer_);
        auto remote_endp = st.stream.socket().remote_endpoint(ec);
        auto stream = httplib::detail::http_stream(std::move(st.stream));
        auto h1 = std::make_shared<http1_session>(std::move(stream),
                                                  self.server_impl_,
                                                  self.core_index_,
                                                  std::move(prebuffer));
        self.server_impl_->handoff_connection(self, std::move(h1), remote_endp);
        co_return state_t { std::in_place_type<closed_state> };
    }

#ifdef HTTPLIB_ENABLED_SSL
    net::awaitable<protocol_detector::state_t>
    protocol_detector::step(protocol_detector& self, tls_handshake_state& st)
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

#if defined(HTTPLIB_ENABLED_HTTP2)
        unsigned char const* alpn = nullptr;
        unsigned int alpn_len = 0;
        SSL_get0_alpn_selected(st.stream->native_handle(), &alpn, &alpn_len);
        if (alpn != nullptr && alpn_len == 2 && std::memcmp(alpn, "h2", 2) == 0)
        {
            LOG_TRACE(self.server_impl_->get_logger(), "TLS ALPN selected h2, hand off to HTTP/2 frontend");
            // TLS 握手后的残留字节属于应用数据（可能与握手包合并在同一段到达），
            // 必须作为 prebuffer 交给 HTTP/2 会话，不能丢弃。
            auto prebuffer = take_buffered(self.read_buffer_);
            auto remote_endp = st.stream->next_layer().socket().remote_endpoint(ec);
            auto stream = httplib::detail::http_stream(std::move(st.stream));
            auto h2 = std::make_shared<http2_session>(std::move(stream),
                                                      self.server_impl_,
                                                      self.core_index_,
                                                      std::move(prebuffer));
            self.server_impl_->handoff_connection(self, std::move(h2), remote_endp);
            co_return state_t { std::in_place_type<closed_state> };
        }
#endif

        LOG_TRACE(self.server_impl_->get_logger(), "hand off to HTTP/1 frontend");
        auto prebuffer = take_buffered(self.read_buffer_);
        auto remote_endp = st.stream->next_layer().socket().remote_endpoint(ec);
        auto stream = httplib::detail::http_stream(std::move(st.stream));
        auto h1 = std::make_shared<http1_session>(std::move(stream),
                                                  self.server_impl_,
                                                  self.core_index_,
                                                  std::move(prebuffer));
        self.server_impl_->handoff_connection(self, std::move(h1), remote_endp);
        co_return state_t { std::in_place_type<closed_state> };
    }
#endif

    void
    protocol_detector::abort()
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
                if constexpr (std::is_same_v<T, plain_probe_state>)
                {
                    st.stream.socket().close(ec);
                }
#ifdef HTTPLIB_ENABLED_SSL
                else if constexpr (std::is_same_v<T, tls_handshake_state>)
                {
                    st.stream->shutdown(ec);
                }
#endif
                // closed_state: 无操作
            },
            state_);
    }

    void
    protocol_detector::check_read_idle(std::chrono::steady_clock::time_point /*now*/) noexcept
    {
        // 探测与握手阶段的超时由 read_timeout_entry_ 的时间轮 scope 负责。
    }

    void
    protocol_detector::on_read_timeout(void* owner, std::uint64_t token)
    {
        static_cast<protocol_detector*>(owner)->handle_read_timeout(token);
    }

    void
    protocol_detector::handle_read_timeout(std::uint64_t token)
    {
        // token 已被后续 timeout_scope 或本次处理递增时，说明回调已过期，直接忽略。
        if (read_timeout_token_ != token)
        {
            return;
        }
        ++read_timeout_token_;

        boost::system::error_code ec;
        std::visit(
            [&](auto& st)
            {
                using T = std::decay_t<decltype(st)>;
                if constexpr (std::is_same_v<T, plain_probe_state>)
                {
                    st.stream.socket().close(ec);
                }
#ifdef HTTPLIB_ENABLED_SSL
                else if constexpr (std::is_same_v<T, tls_handshake_state>)
                {
                    st.stream->next_layer().socket().close(ec);
                }
#endif
            },
            state_);
    }

} // namespace httplib::server
