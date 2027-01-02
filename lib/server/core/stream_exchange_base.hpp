#pragma once
#include "http/error.h"
#include "http/hop_by_hop.hpp"
#include "http/http2_util.hpp"
#include "http/message.h"
#include "http/outgoing_body.hpp"
#include "httplib/forward.hpp"
#include "httplib/util/async_event.hpp"
#include "server/core/exchange.hpp"
#include "server/core/server_context.hpp"
#include "server/core/timeout_scheduler.hpp"
#include "util/request_arena.hpp"
#include <algorithm>
#include <boost/asio/awaitable.hpp>
#include <boost/asio/this_coro.hpp>
#include <boost/system/error_code.hpp>
#include <cassert>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace httplib::server
{
    /**
     * @brief 多路复用协议（HTTP/2、HTTP/3）服务端流交换的共用实现。
     *
     * HTTP/2 stream 与 HTTP/3 双向流的服务端交换在同一套状态机上运行：请求头/
     * 请求体由会话从 nghttp2/nghttp3 回调喂入（伪头解析、大小写与禁用头校验、
     * Content-Length 一致性检查、限额与流控窗口归还），响应头/响应体经会话提交
     * 为协议帧（带读/写超时与反压）。本基类承载全部协议无关的逻辑（此前在
     * http2_exchange / http3_exchange 中各写一份），协议差异由 @tparam Traits
     * 以静态成员注入（该结构体须在派生类定义前可见）：
     *
     *   - `stream_id_t`   流 ID 类型（std::int32_t / std::int64_t）；
     *   - `reset_code_t`  流复位错误码类型（std::uint32_t / std::uint64_t）；
     *   - `protocol_version`  请求消息版本标记（20 / 30）；
     *   - `allow_te_trailers`  请求 TE 头是否允许 "trailers" 值（HTTP/2 允许，
     *                          HTTP/3 一律禁止）；
     *   - `data_deferred` / `data_flag_eof`  桥接器响应体拉取的延迟返回值与 EOF 标志。
     *
     * 会话（@tparam Session）对交换暴露同一组方法：scheduler / executor /
     * submit_response / submit_informational / resume_response_data / wake_writer /
     * consume_request_data / reset_stream / cancel_stream；读/写超时与可信代理
     * 均取自 server_context。所有成员只在所属核线程上访问。
     *
     * @tparam Derived  具体交换类型。
     * @tparam Session  拥有本交换的会话类型（http2_session / http3_session）。
     * @tparam Traits   协议契约（见上）。
     */
    template <typename Derived, typename Session, typename Traits>
    class stream_exchange_base
        : public http_exchange
        , public std::enable_shared_from_this<Derived>
    {
        using stream_id_t = typename Traits::stream_id_t;
        using reset_code_t = typename Traits::reset_code_t;
        static constexpr unsigned protocol_version = Traits::protocol_version;
        static constexpr bool allow_te_trailers = Traits::allow_te_trailers;
        static constexpr std::ptrdiff_t data_deferred = Traits::data_deferred;
        static constexpr std::uint32_t data_flag_eof = Traits::data_flag_eof;

      public:
        stream_exchange_base(Session& connection,
                             server_context const& context,
                             stream_id_t stream_id,
                             std::uint64_t header_limit,
                             std::uint64_t body_limit) noexcept;

        stream_id_t
        stream_id() const noexcept
        {
            return stream_id_;
        }

        std::pmr::memory_resource*
        arena_resource() noexcept
        {
            return arena_.resource();
        }

        // ---- 请求头 / 请求体输入（由会话从协议回调驱动）----
        void begin_headers(bool trailers) noexcept;
        void on_header(std::string_view name, std::string_view value, bool trailers);
        void finish_headers(bool trailers, bool end_stream);
        void on_data(unsigned char const* data, std::size_t len);
        void on_end_stream() noexcept;
        void on_stream_closed(reset_code_t error_code) noexcept;
        void on_connection_closed() noexcept;

        bool
        malformed() const noexcept
        {
            return malformed_;
        }
        bool
        header_too_large() const noexcept
        {
            return header_too_large_;
        }
        bool
        body_too_large() const noexcept
        {
            return body_too_large_;
        }
        bool
        is_closed() const noexcept
        {
            return closed_ || connection_closed_;
        }
        bool
        request_ended() const noexcept
        {
            return request_ended_;
        }
        bool
        response_fully_published() const noexcept
        {
            return no_body_response_ || response_eof_published_;
        }
        std::size_t
        pending_request_bytes() const noexcept
        {
            return request_body_buf_.size() - request_body_head_;
        }
        void clear_pending_request_bytes() noexcept;

        /// 响应体数据提供者：由桥接器的读回调经会话转发到本交换。
        std::ptrdiff_t on_read_response_data(unsigned char* buf, std::size_t length, std::uint32_t* flags) noexcept;

        /// 零拷贝响应体数据提供者：返回段内指针并带出段租约；无数据返回 data_deferred。
        std::ptrdiff_t on_read_response_data_direct(std::size_t length,
                                                    unsigned char const** data,
                                                    std::uint32_t* flags,
                                                    std::shared_ptr<void>& owner) noexcept;
        /// 会话把本流的一个 DATA 帧排入输出队列后回报负载字节数（尚未写出）。
        void on_direct_bytes_queued(std::size_t n) noexcept;
        /// 输出队列真正写出或丢弃了本流的 DATA 帧后回报负载字节数并唤醒写入协程。
        void on_direct_bytes_written(std::size_t n) noexcept;

        /// 中止本流（提交 RST_STREAM / RESET_STREAM）并唤醒等待者。
        void abort_stream(reset_code_t error_code) noexcept;

        // ---- http_exchange ----
        net::any_io_executor executor() const noexcept override;
        trusted_proxies const* get_trusted_proxies() const override;
        httplib::http::request_message& request_message() override;
        httplib::http::request_message const& request_message() const override;
        std::optional<std::uint64_t> request_content_length() const override;
        bool request_body_done() const override;
        net::awaitable<std::size_t> read_request_body(net::mutable_buffer buf, boost::system::error_code& ec) override;
        net::awaitable<void> write_response_head(httplib::http::response_message& msg,
                                                 bool headers_only,
                                                 boost::system::error_code& ec) override;
        net::awaitable<void> write_response_body(net::const_buffer data,
                                                 bool more,
                                                 boost::system::error_code& ec) override;
        net::awaitable<void> write_response_body_batch(std::span<httplib::http::body_segment const> segments,
                                                       bool more,
                                                       boost::system::error_code& ec) override;
        void reset_response_writer() noexcept override;

      protected:
        ~stream_exchange_base() override = default;

        void wake_readers() noexcept;
        void wake_writers() noexcept;

        void arm_timer(std::unique_ptr<timeout_scheduler::entry>& timer,
                       std::uint64_t& token,
                       std::chrono::steady_clock::duration timeout,
                       bool is_read);
        void cancel_timer(std::unique_ptr<timeout_scheduler::entry>& timer, std::uint64_t& token) noexcept;

        static void on_read_timeout(void* owner, std::uint64_t token);
        static void on_write_timeout(void* owner, std::uint64_t token);
        void handle_timeout(std::uint64_t token, bool is_read);

        Session& connection_;
        /// 读/写超时的权威来源；生命周期由会话持有的 http_server::impl 保证。
        server_context const& context_;
        stream_id_t stream_id_ = 0;
        std::uint64_t header_limit_ = 0;
        std::uint64_t body_limit_ = 0;

        /// arena 必须最后释放：先析构请求消息，再归还 arena 块（Debug 下校验计数归零）。
        httplib::detail::request_arena arena_;
        httplib::http::request_message request_msg_;

        std::uint64_t header_bytes_ = 0;
        std::uint64_t body_received_ = 0;
        bool malformed_ = false;
        bool header_too_large_ = false;
        bool body_too_large_ = false;
        bool headers_done_ = false;
        bool request_ended_ = false;
        bool has_method_ = false;
        bool has_path_ = false;
        bool has_scheme_ = false;
        bool has_authority_ = false;
        std::optional<std::uint64_t> content_length_;
        boost::system::error_code body_error_;

        /// 已到达但尚未被业务读走的请求体字节（偏移 head 避免反复搬移）。
        std::string request_body_buf_;
        std::size_t request_body_head_ = 0;

        /// 响应写出状态：待取出的 body 段（含生命周期租约）。nghttp2/nghttp3 数据回调
        /// 按流控窗口逐段拉取；NO_COPY 模式下段指针直接进入帧队列，租约保留到帧写出。
        httplib::http::outgoing_body out_;
        bool response_headers_sent_ = false;
        bool response_eof_published_ = false;
        bool no_body_response_ = false;
        bool informational_response_ = false;
        bool data_deferred_ = false;

        bool closed_ = false;
        bool connection_closed_ = false;
        bool read_timed_out_ = false;
        bool write_timed_out_ = false;

        /// 仅在第一次需要阻塞等待时构造，避免普通无体请求为每条流分配事件对象。
        std::optional<httplib::util::async_event> body_event_;
        std::optional<httplib::util::async_event> progress_event_;

        std::unique_ptr<timeout_scheduler::entry> read_timer_;
        std::unique_ptr<timeout_scheduler::entry> write_timer_;
        std::uint64_t read_token_ = 0;
        std::uint64_t write_token_ = 0;
    };

    template <typename Derived, typename Session, typename Traits>
    stream_exchange_base<Derived, Session, Traits>::stream_exchange_base(Session& connection,
                                                                         server_context const& context,
                                                                         stream_id_t stream_id,
                                                                         std::uint64_t header_limit,
                                                                         std::uint64_t body_limit) noexcept
        : connection_(connection)
        , context_(context)
        , stream_id_(stream_id)
        , header_limit_(header_limit)
        , body_limit_(body_limit)
        , request_msg_(httplib::http::request_message::allocator_type { arena_.resource() })
    {
    }

    template <typename Derived, typename Session, typename Traits>
    void
    stream_exchange_base<Derived, Session, Traits>::begin_headers(bool /*trailers*/) noexcept
    {
    }

    template <typename Derived, typename Session, typename Traits>
    void
    stream_exchange_base<Derived, Session, Traits>::on_header(std::string_view name,
                                                              std::string_view value,
                                                              bool trailers)
    {
        if (trailers)
        {
            if (!name.empty() && name.front() == ':')
            {
                malformed_ = true;
                return;
            }
            request_msg_.insert(name, value);
            return;
        }

        header_bytes_ += name.size() + value.size() + 32;
        if (header_bytes_ > header_limit_)
        {
            header_too_large_ = true;
            return;
        }
        for (char c : name)
        {
            if (c >= 'A' && c <= 'Z')
            {
                malformed_ = true;
                return;
            }
        }
        if (!name.empty() && name.front() == ':')
        {
            if (name == ":method")
            {
                request_msg_.method_string(value);
                has_method_ = true;
            }
            else if (name == ":path")
            {
                request_msg_.target(value);
                has_path_ = true;
            }
            else if (name == ":scheme")
            {
                has_scheme_ = true;
            }
            else if (name == ":authority")
            {
                has_authority_ = true;
                request_msg_.set(httplib::http::field::host, value);
            }
            else
            {
                malformed_ = true;
            }
            return;
        }
        if (http::is_forbidden_request_header(name))
        {
            malformed_ = true;
            return;
        }
        if (name == "te")
        {
            // HTTP/2 只允许 TE: trailers（RFC 9113 §8.2.2）；HTTP/3 不得携带 TE（RFC 9114 §4.2）。
            if (!allow_te_trailers || value != "trailers")
            {
                malformed_ = true;
                return;
            }
        }
        request_msg_.insert(name, value);
    }

    template <typename Derived, typename Session, typename Traits>
    void
    stream_exchange_base<Derived, Session, Traits>::finish_headers(bool trailers, bool end_stream)
    {
        if (trailers)
        {
            if (end_stream)
            {
                request_ended_ = true;
                wake_readers();
            }
            return;
        }
        headers_done_ = true;
        request_msg_.version(protocol_version);
        request_msg_.keep_alive(true);

        // CONNECT 是 authority-form，没有 :scheme/:path；其他方法三者都必须有。
        auto const is_connect = request_msg_.method() == httplib::http::method::connect;
        if (!has_method_ || (!is_connect && (!has_scheme_ || !has_path_)) || request_msg_.target().empty())
        {
            malformed_ = true;
        }
        if (!has_authority_)
        {
            // 要求 :authority 或 Host；缺省沿用 Host 头（若客户端只发了 Host）。
            if (request_msg_.find(httplib::http::field::host) != request_msg_.end())
            {
                has_authority_ = true;
            }
        }
        if (!malformed_)
        {
            auto const range = request_msg_.equal_range("content-length");
            std::optional<std::uint64_t> parsed;
            for (auto it = range.first; it != range.second; ++it)
            {
                auto const value = http::parse_content_length(it->value());
                if (!value)
                {
                    malformed_ = true;
                    break;
                }
                if (parsed && *parsed != *value)
                {
                    malformed_ = true;
                    break;
                }
                parsed = *value;
            }
            content_length_ = parsed;
            if (content_length_ && *content_length_ > body_limit_)
            {
                body_too_large_ = true;
            }
        }
        if (end_stream)
        {
            if (content_length_ && *content_length_ != 0)
            {
                // 声明了 Content-Length 却在 HEADERS 上直接 END_STREAM，没有任何请求体。
                malformed_ = true;
            }
            request_ended_ = true;
        }
        wake_readers();
    }

    template <typename Derived, typename Session, typename Traits>
    void
    stream_exchange_base<Derived, Session, Traits>::on_data(unsigned char const* data, std::size_t len)
    {
        if (!headers_done_ || len == 0)
        {
            return;
        }
        body_received_ += len;
        if (body_too_large_ || body_received_ > body_limit_)
        {
            body_too_large_ = true;
            if (!body_error_)
            {
                body_error_ = make_error_code(httplib::http::error::body_limit);
            }
            // 超限数据直接丢弃，但必须归还接收窗口，避免拖死同一连接上的其他流。
            connection_.consume_request_data(stream_id_, len);
            wake_readers();
            return;
        }
        request_body_buf_.append(reinterpret_cast<char const*>(data), len);
        wake_readers();
    }

    template <typename Derived, typename Session, typename Traits>
    void
    stream_exchange_base<Derived, Session, Traits>::on_end_stream() noexcept
    {
        if (headers_done_ && content_length_ && body_received_ != *content_length_ && !body_error_)
        {
            // 实际收到的 DATA 字节数必须与 Content-Length 一致（RFC 9113 §8.2.1 / RFC 9114 §4.1）。
            body_error_ = make_error_code(httplib::http::error::bad_content_length);
        }
        request_ended_ = true;
        wake_readers();
    }

    template <typename Derived, typename Session, typename Traits>
    void
    stream_exchange_base<Derived, Session, Traits>::on_stream_closed(reset_code_t /*error_code*/) noexcept
    {
        closed_ = true;
        wake_readers();
        wake_writers();
    }

    template <typename Derived, typename Session, typename Traits>
    void
    stream_exchange_base<Derived, Session, Traits>::on_connection_closed() noexcept
    {
        connection_closed_ = true;
        wake_readers();
        wake_writers();
    }

    template <typename Derived, typename Session, typename Traits>
    void
    stream_exchange_base<Derived, Session, Traits>::clear_pending_request_bytes() noexcept
    {
        request_body_buf_.clear();
        request_body_head_ = 0;
    }

    template <typename Derived, typename Session, typename Traits>
    void
    stream_exchange_base<Derived, Session, Traits>::wake_readers() noexcept
    {
        if (body_event_)
        {
            body_event_->notify_all();
        }
    }

    template <typename Derived, typename Session, typename Traits>
    void
    stream_exchange_base<Derived, Session, Traits>::wake_writers() noexcept
    {
        if (progress_event_)
        {
            progress_event_->notify_all();
        }
    }

    template <typename Derived, typename Session, typename Traits>
    void
    stream_exchange_base<Derived, Session, Traits>::arm_timer(std::unique_ptr<timeout_scheduler::entry>& timer,
                                                              std::uint64_t& token,
                                                              std::chrono::steady_clock::duration timeout,
                                                              bool is_read)
    {
        if (!timer)
        {
            timer = std::make_unique<timeout_scheduler::entry>(connection_.scheduler());
            timer->bind(this->shared_from_this(),
                        is_read ? &stream_exchange_base::on_read_timeout : &stream_exchange_base::on_write_timeout);
        }
        ++token;
        timer->schedule_after(timeout, token);
    }

    template <typename Derived, typename Session, typename Traits>
    void
    stream_exchange_base<Derived, Session, Traits>::cancel_timer(std::unique_ptr<timeout_scheduler::entry>& timer,
                                                                 std::uint64_t& token) noexcept
    {
        if (timer)
        {
            ++token;
            timer->cancel();
        }
    }

    template <typename Derived, typename Session, typename Traits>
    void
    stream_exchange_base<Derived, Session, Traits>::on_read_timeout(void* owner, std::uint64_t token)
    {
        static_cast<Derived*>(owner)->handle_timeout(token, true);
    }

    template <typename Derived, typename Session, typename Traits>
    void
    stream_exchange_base<Derived, Session, Traits>::on_write_timeout(void* owner, std::uint64_t token)
    {
        static_cast<Derived*>(owner)->handle_timeout(token, false);
    }

    template <typename Derived, typename Session, typename Traits>
    void
    stream_exchange_base<Derived, Session, Traits>::handle_timeout(std::uint64_t token, bool is_read)
    {
        auto& current = is_read ? read_token_ : write_token_;
        if (current != token)
        {
            return;
        }
        ++current;
        if (is_read)
        {
            read_timed_out_ = true;
        }
        else
        {
            write_timed_out_ = true;
        }
        wake_readers();
        wake_writers();
        if (!is_closed())
        {
            connection_.cancel_stream(stream_id_);
        }
    }

    template <typename Derived, typename Session, typename Traits>
    net::any_io_executor
    stream_exchange_base<Derived, Session, Traits>::executor() const noexcept
    {
        return connection_.executor();
    }

    template <typename Derived, typename Session, typename Traits>
    trusted_proxies const*
    stream_exchange_base<Derived, Session, Traits>::get_trusted_proxies() const
    {
        return context_.get_trusted_proxies();
    }

    template <typename Derived, typename Session, typename Traits>
    httplib::http::request_message&
    stream_exchange_base<Derived, Session, Traits>::request_message()
    {
        return request_msg_;
    }

    template <typename Derived, typename Session, typename Traits>
    httplib::http::request_message const&
    stream_exchange_base<Derived, Session, Traits>::request_message() const
    {
        return request_msg_;
    }

    template <typename Derived, typename Session, typename Traits>
    std::optional<std::uint64_t>
    stream_exchange_base<Derived, Session, Traits>::request_content_length() const
    {
        return content_length_;
    }

    template <typename Derived, typename Session, typename Traits>
    bool
    stream_exchange_base<Derived, Session, Traits>::request_body_done() const
    {
        return request_ended_ && pending_request_bytes() == 0;
    }

    template <typename Derived, typename Session, typename Traits>
    net::awaitable<std::size_t>
    stream_exchange_base<Derived, Session, Traits>::read_request_body(net::mutable_buffer buf,
                                                                      boost::system::error_code& ec)
    {
#ifndef NDEBUG
        auto const current_executor = co_await net::this_coro::executor;
        assert(current_executor == net::any_io_executor(connection_.executor())
               && "stream_exchange_base::read_request_body must run on the connection's core executor");
#endif
        ec.clear();
        if (buf.size() == 0)
        {
            co_return 0;
        }

        for (;;)
        {
            if (body_error_)
            {
                ec = body_error_;
                co_return 0;
            }
            if (pending_request_bytes() != 0)
            {
                auto const avail = pending_request_bytes();
                auto const n = (std::min)(buf.size(), avail);
                std::memcpy(buf.data(), request_body_buf_.data() + request_body_head_, n);
                request_body_head_ += n;
                if (request_body_head_ == request_body_buf_.size())
                {
                    request_body_buf_.clear();
                    request_body_head_ = 0;
                }
                if (!is_closed())
                {
                    connection_.consume_request_data(stream_id_, n);
                }
                co_return n;
            }
            if (request_ended_)
            {
                co_return 0;
            }
            if (is_closed())
            {
                ec = net::error::make_error_code(net::error::operation_aborted);
                co_return 0;
            }
            if (!body_event_)
            {
                body_event_.emplace(connection_.executor());
            }
            auto const timeout = context_.read_timeout();
            read_timed_out_ = false;
            arm_timer(read_timer_, read_token_, timeout, true);
            auto const result = co_await body_event_->wait();
            cancel_timer(read_timer_, read_token_);
            if (read_timed_out_)
            {
                read_timed_out_ = false;
                ec = boost::system::errc::make_error_code(boost::system::errc::timed_out);
                co_return 0;
            }
            if (result == httplib::util::async_event::wait_result::closed)
            {
                ec = net::error::make_error_code(net::error::operation_aborted);
                co_return 0;
            }
        }
    }

    template <typename Derived, typename Session, typename Traits>
    net::awaitable<void>
    stream_exchange_base<Derived, Session, Traits>::write_response_head(httplib::http::response_message& msg,
                                                                        bool headers_only,
                                                                        boost::system::error_code& ec)
    {
#ifndef NDEBUG
        auto const current_executor = co_await net::this_coro::executor;
        assert(current_executor == net::any_io_executor(connection_.executor())
               && "stream_exchange_base::write_response_head must run on the connection's core executor");
#endif
        ec.clear();
        if (is_closed())
        {
            ec = net::error::make_error_code(net::error::operation_aborted);
            co_return;
        }
        if (response_headers_sent_)
        {
            ec = boost::system::errc::make_error_code(boost::system::errc::invalid_argument);
            co_return;
        }
        auto const code = msg.result_int();
        if (code >= 100 && code < 200)
        {
            // 1xx 信息响应：提交不带 END_STREAM 的 HEADERS，不关闭发送方向。
            if (!connection_.submit_informational(stream_id_, msg))
            {
                ec = boost::system::errc::make_error_code(boost::system::errc::operation_not_supported);
                co_return;
            }
            informational_response_ = true;
            co_return;
        }

        auto const no_body
            = headers_only || code == 204 || code == 304 || msg[httplib::http::field::content_length] == "0";
        if (!connection_.submit_response(stream_id_, msg, no_body))
        {
            ec = boost::system::errc::make_error_code(boost::system::errc::operation_not_supported);
            co_return;
        }
        response_headers_sent_ = true;
        if (no_body)
        {
            no_body_response_ = true;
            out_.mark_eof();
            response_eof_published_ = true;
        }
    }

    template <typename Derived, typename Session, typename Traits>
    net::awaitable<void>
    stream_exchange_base<Derived, Session, Traits>::write_response_body(net::const_buffer data,
                                                                        bool more,
                                                                        boost::system::error_code& ec)
    {
        httplib::http::body_segment segment { data, {} };
        co_await write_response_body_batch(std::span<httplib::http::body_segment const>(&segment, 1), more, ec);
    }

    template <typename Derived, typename Session, typename Traits>
    net::awaitable<void>
    stream_exchange_base<Derived, Session, Traits>::write_response_body_batch(
        std::span<httplib::http::body_segment const> segments,
        bool more,
        boost::system::error_code& ec)
    {
#ifndef NDEBUG
        auto const current_executor = co_await net::this_coro::executor;
        assert(current_executor == net::any_io_executor(connection_.executor())
               && "stream_exchange_base::write_response_body must run on the connection's core executor");
#endif
        ec.clear();
        if (is_closed())
        {
            ec = net::error::make_error_code(net::error::operation_aborted);
            co_return;
        }
        if (informational_response_)
        {
            // 信息响应没有 body；body_writer 的收尾空块只清掉信息响应标记。
            if (!more)
            {
                informational_response_ = false;
            }
            co_return;
        }
        if (!response_headers_sent_)
        {
            ec = boost::system::errc::make_error_code(boost::system::errc::operation_not_supported);
            co_return;
        }
        if (no_body_response_)
        {
            // 响应头已带 END_STREAM；后续空收尾块忽略，非空 body 属协议错误。
            for (auto const& segment : segments)
            {
                if (segment.data.size() != 0)
                {
                    ec = boost::system::errc::make_error_code(boost::system::errc::invalid_argument);
                    co_return;
                }
            }
            co_return;
        }
        if (out_.eof())
        {
            ec = boost::system::errc::make_error_code(boost::system::errc::invalid_argument);
            co_return;
        }

        out_.append(segments);
        if (!more)
        {
            out_.mark_eof();
        }
        if (data_deferred_)
        {
            data_deferred_ = false;
            connection_.resume_response_data(stream_id_);
        }
        connection_.wake_writer();

        auto const complete = [&]() noexcept { return out_.drained() && (!out_.eof() || response_eof_published_); };
        if (complete())
        {
            co_return;
        }

        if (!progress_event_)
        {
            progress_event_.emplace(connection_.executor());
        }
        auto const timeout = context_.write_timeout();
        write_timed_out_ = false;
        arm_timer(write_timer_, write_token_, timeout, false);
        for (;;)
        {
            if (is_closed())
            {
                cancel_timer(write_timer_, write_token_);
                ec = net::error::make_error_code(net::error::operation_aborted);
                out_.clear();
                co_return;
            }
            if (write_timed_out_)
            {
                write_timed_out_ = false;
                cancel_timer(write_timer_, write_token_);
                ec = boost::system::errc::make_error_code(boost::system::errc::timed_out);
                out_.clear();
                co_return;
            }
            if (complete())
            {
                break;
            }
            auto const result = co_await progress_event_->wait();
            if (result == httplib::util::async_event::wait_result::closed)
            {
                out_.clear();
                break;
            }
        }
        cancel_timer(write_timer_, write_token_);
    }

    template <typename Derived, typename Session, typename Traits>
    void
    stream_exchange_base<Derived, Session, Traits>::reset_response_writer() noexcept
    {
        out_.clear();
        response_headers_sent_ = false;
        response_eof_published_ = false;
        no_body_response_ = false;
        informational_response_ = false;
        data_deferred_ = false;
    }

    template <typename Derived, typename Session, typename Traits>
    std::ptrdiff_t
    stream_exchange_base<Derived, Session, Traits>::on_read_response_data(unsigned char* buf,
                                                                          std::size_t length,
                                                                          std::uint32_t* flags) noexcept
    {
        if (!out_.has_pending())
        {
            if (out_.eof())
            {
                response_eof_published_ = true;
                *flags |= data_flag_eof;
                wake_writers();
                return 0;
            }
            data_deferred_ = true;
            return data_deferred;
        }
        bool at_eof = false;
        auto const n = out_.copy_to(buf, length, at_eof);
        if (at_eof)
        {
            response_eof_published_ = true;
            *flags |= data_flag_eof;
        }
        wake_writers();
        return static_cast<std::ptrdiff_t>(n);
    }

    template <typename Derived, typename Session, typename Traits>
    std::ptrdiff_t
    stream_exchange_base<Derived, Session, Traits>::on_read_response_data_direct(std::size_t length,
                                                                                 unsigned char const** data,
                                                                                 std::uint32_t* flags,
                                                                                 std::shared_ptr<void>& owner) noexcept
    {
        if (!out_.has_pending())
        {
            if (out_.eof())
            {
                response_eof_published_ = true;
                *flags |= data_flag_eof;
                wake_writers();
                return 0;
            }
            data_deferred_ = true;
            return data_deferred;
        }
        bool at_eof = false;
        auto const n = out_.direct_view(length, data, owner, at_eof);
        if (at_eof)
        {
            response_eof_published_ = true;
            *flags |= data_flag_eof;
        }
        return static_cast<std::ptrdiff_t>(n);
    }

    template <typename Derived, typename Session, typename Traits>
    void
    stream_exchange_base<Derived, Session, Traits>::on_direct_bytes_queued(std::size_t n) noexcept
    {
        out_.add_queued(n);
    }

    template <typename Derived, typename Session, typename Traits>
    void
    stream_exchange_base<Derived, Session, Traits>::on_direct_bytes_written(std::size_t n) noexcept
    {
        out_.sub_queued(n);
        wake_writers();
    }

    template <typename Derived, typename Session, typename Traits>
    void
    stream_exchange_base<Derived, Session, Traits>::abort_stream(reset_code_t error_code) noexcept
    {
        if (is_closed())
        {
            return;
        }
        connection_.reset_stream(stream_id_, error_code);
        closed_ = true;
        wake_readers();
        wake_writers();
    }
} // namespace httplib::server
