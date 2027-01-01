#pragma once
#include "client/core/config.hpp"
#include "client/core/exchange.hpp"
#include "http/error.h"
#include "http/http2_util.hpp"
#include "http/outgoing_body.hpp"
#include "httplib/client/error.hpp"
#include "httplib/forward.hpp"
#include "httplib/util/async_event.hpp"
#include "httplib/util/string_util.hpp"
#include "httplib/util/use_awaitable.hpp"
#include <algorithm>
#include <atomic>
#include <boost/asio/awaitable.hpp>
#include <boost/asio/buffer.hpp>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/system/error_code.hpp>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace httplib::client
{
    /**
     * @brief 多路复用协议（HTTP/2、HTTP/3）客户端交换的共用实现。
     *
     * HTTP/2 stream 与 HTTP/3 双向流的请求/响应交换在同一套状态机上运行：请求体
     * 经桥接器按需拉取（{@ref on_read_request_data}），响应头/响应体由前端从协议
     * 回调喂入，超时只对本流复位而不影响同连接其他流。本基类承载全部协议无关的
     * 逻辑（此前在 http2_exchange / http3_exchange 中各写一份），协议差异由
     * @tparam Traits 以静态成员注入（该结构体须在派生类定义前可见）：
     *
     *   - `stream_id_t`   流 ID 类型（std::int32_t / std::int64_t）；
     *   - `reset_code_t`  复位错误码类型（std::uint32_t / std::uint64_t）；
     *   - `no_stream_id`  未提交请求的流 ID 哨兵（HTTP/2 为 0，HTTP/3 为 -1，
     *                     因客户端首个流 ID 合法值为 0）；
     *   - `forbid_101_upgrade`  1xx 信息响应是否禁止 101 升级（HTTP/3 没有 101）；
     *   - `cancel_code`   主动取消时提交给对端的复位错误码；
     *   - `data_deferred` / `data_flag_eof`  桥接器请求体拉取的延迟返回值与 EOF 标志。
     *
     * 复位错误码到客户端错误码的映射留在派生类：基类在 @ref on_stream_closed
     * 中调用 `Derived::stream_error(reset_code_t)`（静态成员，随使用点实例化）。
     *
     * 前端是本基类的 friend：桥接器回调（on_response_* / on_read_request_data /
     * on_stream_closed 等）不含 co_await，由前端的连接 strand 循环直接调用；
     * cancel()/finish_response() 等生命周期入口可从任意线程调用，内部投递回 strand。
     * 公开的异步接口统一 `net::co_spawn(executor_, ..., net::use_awaitable)`：
     * 子协程的关联执行器即连接 strand，其内部所有 co_await 的恢复点都留在 strand，
     * 无需在每个 await 后手动 dispatch。exchange 持有前端 shared_ptr（前端只以
     * weak_ptr 记录活动流），避免循环引用的同时保证响应存活期不依赖 client 对象。
     *
     * @tparam Derived   具体交换类型；需提供静态 `stream_error(reset_code_t)`。
     * @tparam Frontend  拥有本交换的前端类型（http2_frontend / http3_frontend），
     *                   两者对交换暴露同一组方法（ensure_session / submit_request /
     *                   wake_writer / resume_stream_data / consume_* / reset_stream /
     *                   unregister_exchange / release_exchange_accounting /
     *                   reset_session_for_retry）。
     * @tparam Traits    协议契约（见上）。
     */
    template <typename Derived, typename Frontend, typename Traits>
    class stream_exchange_base
        : public client_exchange
        , public std::enable_shared_from_this<Derived>
    {
        using stream_id_t = typename Traits::stream_id_t;
        using reset_code_t = typename Traits::reset_code_t;
        static constexpr stream_id_t no_stream_id = Traits::no_stream_id;
        static constexpr bool forbid_101_upgrade = Traits::forbid_101_upgrade;
        static constexpr reset_code_t cancel_code = Traits::cancel_code;
        static constexpr std::ptrdiff_t data_deferred = Traits::data_deferred;
        static constexpr std::uint32_t data_flag_eof = Traits::data_flag_eof;

      public:
        stream_exchange_base(std::shared_ptr<Frontend> frontend,
                             std::shared_ptr<client_config> config,
                             net::any_io_executor executor) noexcept
            : frontend_(std::move(frontend))
            , config_(std::move(config))
            , executor_(std::move(executor))
            , started_at_(std::chrono::steady_clock::now())
            , state_event_(executor_)
        {
        }

        ~stream_exchange_base() override { release_accounting(); }

        // ---- client_exchange ----

        net::any_io_executor
        executor() const noexcept override
        {
            return executor_;
        }

        net::awaitable<void> write_request_head(httplib::http::request_message& msg,
                                                bool headers_only,
                                                boost::system::error_code& ec) override;
        net::awaitable<void> write_request_body(net::const_buffer data,
                                                bool more,
                                                boost::system::error_code& ec) override;
        net::awaitable<void> write_request_body_batch(std::span<httplib::http::body_segment const> segments,
                                                      bool more,
                                                      boost::system::error_code& ec) override;

        net::awaitable<void> read_response_head(httplib::http::method method, boost::system::error_code& ec) override;
        httplib::http::response_message&
        response_message() override
        {
            return response_msg_;
        }
        httplib::http::response_message const&
        response_message() const override
        {
            return response_msg_;
        }
        std::optional<std::uint64_t> response_content_length() const override;
        bool
        response_body_done() const override
        {
            return response_body_done_.load();
        }
        net::awaitable<std::size_t> read_response_body(net::mutable_buffer buf, boost::system::error_code& ec) override;

        net::awaitable<void> reset_for_retry() override;
        void cancel() noexcept override;
        void release_request() noexcept override;
        void attach_response(std::shared_ptr<void> response_token) override;
        void finish_response() noexcept override;

      private:
        friend Frontend;

        static boost::system::error_code
        protocol_error() noexcept
        {
            return make_error_code(boost::system::errc::protocol_error);
        }

        /// 流是否已提交（哨兵之外即已拿到合法流 ID；客户端首个流 ID 可以是 0）。
        bool
        stream_committed() const noexcept
        {
            return stream_id_.load() != no_stream_id;
        }

        Derived&
        derived() noexcept
        {
            return static_cast<Derived&>(*this);
        }

        // ---- 由 Frontend 的桥接器回调驱动（均在 strand 上）----
        void on_response_headers_begin() noexcept;
        void on_response_header(std::string_view name, std::string_view value);
        void on_response_headers_complete(bool end_stream);
        void on_response_data(unsigned char const* data, std::size_t len);
        void on_response_end_stream() noexcept;
        void on_stream_closed(reset_code_t error_code) noexcept;
        void on_connection_closed(boost::system::error_code ec) noexcept;
        std::ptrdiff_t on_read_request_data(unsigned char* buf, std::size_t length, std::uint32_t* flags) noexcept;
        std::ptrdiff_t on_read_request_data_direct(std::size_t length,
                                                   unsigned char const** data,
                                                   std::uint32_t* flags,
                                                   std::shared_ptr<void>& owner) noexcept;
        void on_direct_bytes_queued(std::size_t n) noexcept;
        void on_direct_bytes_written(std::size_t n) noexcept;
        stream_id_t
        stream_id() const noexcept
        {
            return stream_id_.load();
        }

        net::awaitable<void> write_request_head_on_strand(httplib::http::request_message& msg,
                                                          bool headers_only,
                                                          boost::system::error_code& ec);
        net::awaitable<void> write_request_body_batch_on_strand(std::span<httplib::http::body_segment const> segments,
                                                                bool more,
                                                                boost::system::error_code& ec);
        net::awaitable<void> read_response_head_on_strand(httplib::http::method method, boost::system::error_code& ec);
        net::awaitable<std::size_t> read_response_body_on_strand(net::mutable_buffer buf,
                                                                 boost::system::error_code& ec);

        net::awaitable<httplib::util::async_event::wait_result> wait_event();
        void handle_wait_result(httplib::util::async_event::wait_result result);
        void set_error_abort(boost::system::error_code ec, reset_code_t reset_code) noexcept;
        void cancel_on_strand() noexcept;
        void release_request_on_strand() noexcept;
        void finish_response_on_strand() noexcept;
        void unregister_from_frontend() noexcept;
        void release_accounting() noexcept;
        void discard_buffered_response() noexcept;
        void update_body_done() noexcept;
        void post_to_strand(void (stream_exchange_base::*fn)() noexcept) noexcept;

        std::shared_ptr<Frontend> frontend_;
        std::shared_ptr<client_config> config_;
        net::any_io_executor executor_;
        /// 请求开始时间（overall 超时策略的固定起点）。
        std::chrono::steady_clock::time_point started_at_;

        httplib::util::async_event state_event_;

        /// 未提交请求时为 no_stream_id。
        std::atomic<stream_id_t> stream_id_ { no_stream_id };
        std::atomic<bool> accounted_ { true };
        std::atomic<bool> response_body_done_ { false };
        std::atomic<bool> has_content_length_ { false };
        std::atomic<std::uint64_t> content_length_ { 0 };

        /// 以下状态仅在 strand 上读写。
        bool headers_received_ = false;
        bool response_eof_ = false;
        bool ignore_body_ = false;
        bool stream_closed_ = false;
        bool connection_closed_ = false;
        bool aborted_ = false;
        bool finished_ = false;
        bool stream_error_set_ = false;
        boost::system::error_code stream_error_;

        // ---- 请求侧 ----
        httplib::http::method request_method_ = httplib::http::method::unknown;
        httplib::http::outgoing_body request_out_;
        bool request_eof_delivered_ = false;
        bool provider_deferred_ = false;

        // ---- 响应侧 ----
        httplib::http::response_message response_msg_;
        std::vector<std::pair<std::string, std::string>> pending_headers_;
        int pending_status_ = 0;
        bool pending_has_status_ = false;
        std::size_t header_bytes_ = 0;
        std::string response_body_;
        std::size_t response_body_head_ = 0;
        std::uint64_t response_body_received_ = 0;
    };

    // =============================================================================
    // 请求写
    // =============================================================================

    template <typename Derived, typename Frontend, typename Traits>
    net::awaitable<void>
    stream_exchange_base<Derived, Frontend, Traits>::write_request_head(httplib::http::request_message& msg,
                                                                        bool headers_only,
                                                                        boost::system::error_code& ec)
    {
        auto self = this->shared_from_this();
        co_await net::co_spawn(
            executor_,
            [self, &msg, headers_only, &ec]() -> net::awaitable<void>
            { co_await self->write_request_head_on_strand(msg, headers_only, ec); },
            net::use_awaitable);
    }

    template <typename Derived, typename Frontend, typename Traits>
    net::awaitable<void>
    stream_exchange_base<Derived, Frontend, Traits>::write_request_head_on_strand(httplib::http::request_message& msg,
                                                                                  bool headers_only,
                                                                                  boost::system::error_code& ec)
    {
        ec.clear();
        if (finished_ || stream_error_set_)
        {
            ec = stream_error_set_ ? stream_error_ : net::error::make_error_code(net::error::operation_aborted);
            co_return;
        }
        if (stream_id_.load() != no_stream_id)
        {
            ec = make_error_code(boost::system::errc::invalid_argument);
            co_return;
        }
        request_method_ = msg.method();
        co_await frontend_->ensure_session(ec);
        if (ec)
        {
            co_return;
        }

        auto const id = frontend_->submit_request(derived(), msg, headers_only, ec);
        if (ec)
        {
            co_return;
        }
        if (id <= no_stream_id)
        {
            ec = protocol_error();
            co_return;
        }
        stream_id_.store(id);
        if (headers_only)
        {
            request_out_.mark_eof();
            request_eof_delivered_ = true;
        }
    }

    template <typename Derived, typename Frontend, typename Traits>
    net::awaitable<void>
    stream_exchange_base<Derived, Frontend, Traits>::write_request_body(net::const_buffer data,
                                                                        bool more,
                                                                        boost::system::error_code& ec)
    {
        httplib::http::body_segment segment { data, {} };
        co_await write_request_body_batch(std::span<httplib::http::body_segment const>(&segment, 1), more, ec);
    }

    template <typename Derived, typename Frontend, typename Traits>
    net::awaitable<void>
    stream_exchange_base<Derived, Frontend, Traits>::write_request_body_batch(
        std::span<httplib::http::body_segment const> segments,
        bool more,
        boost::system::error_code& ec)
    {
        auto self = this->shared_from_this();
        co_await net::co_spawn(
            executor_,
            [self, segments, more, &ec]() -> net::awaitable<void>
            { co_await self->write_request_body_batch_on_strand(segments, more, ec); },
            net::use_awaitable);
    }

    template <typename Derived, typename Frontend, typename Traits>
    net::awaitable<void>
    stream_exchange_base<Derived, Frontend, Traits>::write_request_body_batch_on_strand(
        std::span<httplib::http::body_segment const> segments,
        bool more,
        boost::system::error_code& ec)
    {
        ec.clear();
        if (finished_ || stream_error_set_)
        {
            ec = stream_error_set_ ? stream_error_ : net::error::make_error_code(net::error::operation_aborted);
            co_return;
        }
        if (stream_id_.load() == no_stream_id)
        {
            ec = make_error_code(boost::system::errc::invalid_argument);
            co_return;
        }
        std::size_t total = 0;
        for (auto const& segment : segments)
        {
            total += segment.data.size();
        }
        if (more && total == 0)
        {
            co_return;
        }

        request_out_.append(segments);
        if (!more)
        {
            request_out_.mark_eof();
        }
        if (total != 0 || !more)
        {
            if (provider_deferred_)
            {
                provider_deferred_ = false;
                frontend_->resume_stream_data(stream_id_.load());
            }
            frontend_->wake_writer();
        }

        for (;;)
        {
            if (stream_error_set_)
            {
                ec = stream_error_;
                co_return;
            }
            if (finished_)
            {
                ec = net::error::make_error_code(net::error::operation_aborted);
                co_return;
            }
            bool const need_data = request_out_.has_pending() || !request_out_.queued_empty();
            bool const need_eof = request_out_.eof() && !request_eof_delivered_;
            if (!need_data && !need_eof)
            {
                co_return;
            }
            auto const result = co_await wait_event();
            if (result == httplib::util::async_event::wait_result::timed_out
                || result == httplib::util::async_event::wait_result::closed
                || result == httplib::util::async_event::wait_result::cancelled
                || result == httplib::util::async_event::wait_result::failed)
            {
                handle_wait_result(result);
                ec = stream_error_set_ ? stream_error_ : net::error::make_error_code(net::error::operation_aborted);
                co_return;
            }
        }
    }

    // =============================================================================
    // 响应读
    // =============================================================================

    template <typename Derived, typename Frontend, typename Traits>
    net::awaitable<void>
    stream_exchange_base<Derived, Frontend, Traits>::read_response_head(httplib::http::method method,
                                                                        boost::system::error_code& ec)
    {
        auto self = this->shared_from_this();
        co_await net::co_spawn(
            executor_,
            [self, method, &ec]() -> net::awaitable<void> { co_await self->read_response_head_on_strand(method, ec); },
            net::use_awaitable);
    }

    template <typename Derived, typename Frontend, typename Traits>
    net::awaitable<void>
    stream_exchange_base<Derived, Frontend, Traits>::read_response_head_on_strand(httplib::http::method method,
                                                                                  boost::system::error_code& ec)
    {
        ec.clear();
        request_method_ = method;
        while (!headers_received_ && !stream_error_set_ && !finished_)
        {
            auto const result = co_await wait_event();
            if (result == httplib::util::async_event::wait_result::timed_out
                || result == httplib::util::async_event::wait_result::closed
                || result == httplib::util::async_event::wait_result::cancelled
                || result == httplib::util::async_event::wait_result::failed)
            {
                handle_wait_result(result);
                break;
            }
        }
        if (stream_error_set_)
        {
            ec = stream_error_;
            co_return;
        }
        if (!headers_received_ || finished_)
        {
            ec = make_error_code(http::error::end_of_stream);
            co_return;
        }
    }

    template <typename Derived, typename Frontend, typename Traits>
    std::optional<std::uint64_t>
    stream_exchange_base<Derived, Frontend, Traits>::response_content_length() const
    {
        if (!has_content_length_.load())
        {
            return std::nullopt;
        }
        return content_length_.load();
    }

    template <typename Derived, typename Frontend, typename Traits>
    net::awaitable<std::size_t>
    stream_exchange_base<Derived, Frontend, Traits>::read_response_body(net::mutable_buffer buf,
                                                                        boost::system::error_code& ec)
    {
        auto self = this->shared_from_this();
        co_return co_await net::co_spawn(
            executor_,
            [self, buf, &ec]() -> net::awaitable<std::size_t>
            { co_return co_await self->read_response_body_on_strand(buf, ec); },
            net::use_awaitable);
    }

    template <typename Derived, typename Frontend, typename Traits>
    net::awaitable<std::size_t>
    stream_exchange_base<Derived, Frontend, Traits>::read_response_body_on_strand(net::mutable_buffer buf,
                                                                                  boost::system::error_code& ec)
    {
        ec.clear();
        if (buf.size() == 0)
        {
            co_return 0;
        }
        for (;;)
        {
            auto const available = response_body_.size() - response_body_head_;
            if (available > 0)
            {
                auto const n = (std::min)(available, buf.size());
                std::memcpy(buf.data(), response_body_.data() + response_body_head_, n);
                response_body_head_ += n;
                if (response_body_head_ == response_body_.size())
                {
                    response_body_.clear();
                    response_body_head_ = 0;
                }
                if (frontend_)
                {
                    frontend_->consume_response_data(stream_id_.load(), n, stream_closed_);
                }
                if (response_eof_ && response_body_.empty())
                {
                    response_body_done_.store(true);
                    finish_response_on_strand();
                }
                state_event_.notify_all();
                co_return n;
            }
            if (response_eof_)
            {
                response_body_done_.store(true);
                finish_response_on_strand();
                co_return 0;
            }
            if (stream_error_set_)
            {
                ec = stream_error_;
                co_return 0;
            }
            if (finished_)
            {
                co_return 0;
            }
            if (!headers_received_)
            {
                ec = make_error_code(error::not_initialized);
                co_return 0;
            }
            auto const result = co_await wait_event();
            if (result == httplib::util::async_event::wait_result::timed_out
                || result == httplib::util::async_event::wait_result::closed
                || result == httplib::util::async_event::wait_result::cancelled
                || result == httplib::util::async_event::wait_result::failed)
            {
                handle_wait_result(result);
                if (stream_error_set_)
                {
                    ec = stream_error_;
                }
                else
                {
                    ec = net::error::make_error_code(net::error::operation_aborted);
                }
                co_return 0;
            }
        }
    }

    // =============================================================================
    // 生命周期
    // =============================================================================

    template <typename Derived, typename Frontend, typename Traits>
    net::awaitable<void>
    stream_exchange_base<Derived, Frontend, Traits>::reset_for_retry()
    {
        auto self = this->shared_from_this();
        co_await net::co_spawn(
            executor_,
            [self]() -> net::awaitable<void>
            {
                if (self->frontend_)
                {
                    co_await self->frontend_->reset_session_for_retry();
                }
                if (self->stream_committed() && self->frontend_)
                {
                    self->frontend_->unregister_exchange(self.get(), self->stream_id_.load());
                }
                self->stream_id_.store(no_stream_id);
                self->request_out_.clear();
                self->request_eof_delivered_ = false;
                self->provider_deferred_ = false;
                self->response_body_.clear();
                self->response_body_head_ = 0;
                self->response_body_received_ = 0;
                self->pending_headers_.clear();
                self->pending_status_ = 0;
                self->pending_has_status_ = false;
                self->header_bytes_ = 0;
                self->response_msg_.clear();
                self->headers_received_ = false;
                self->response_eof_ = false;
                self->ignore_body_ = false;
                self->stream_closed_ = false;
                self->connection_closed_ = false;
                self->aborted_ = false;
                self->finished_ = false;
                self->stream_error_.clear();
                self->stream_error_set_ = false;
                self->response_body_done_.store(false);
                self->has_content_length_.store(false);
                self->content_length_.store(0);
                self->state_event_.reset();
            },
            net::use_awaitable);
    }

    template <typename Derived, typename Frontend, typename Traits>
    void
    stream_exchange_base<Derived, Frontend, Traits>::cancel() noexcept
    {
        post_to_strand(&stream_exchange_base::cancel_on_strand);
    }

    template <typename Derived, typename Frontend, typename Traits>
    void
    stream_exchange_base<Derived, Frontend, Traits>::release_request() noexcept
    {
        post_to_strand(&stream_exchange_base::release_request_on_strand);
    }

    template <typename Derived, typename Frontend, typename Traits>
    void
    stream_exchange_base<Derived, Frontend, Traits>::attach_response(std::shared_ptr<void> /*response_token*/)
    {
        if (response_body_done_.load())
        {
            post_to_strand(&stream_exchange_base::finish_response_on_strand);
        }
    }

    template <typename Derived, typename Frontend, typename Traits>
    void
    stream_exchange_base<Derived, Frontend, Traits>::finish_response() noexcept
    {
        post_to_strand(&stream_exchange_base::finish_response_on_strand);
    }

    template <typename Derived, typename Frontend, typename Traits>
    net::awaitable<httplib::util::async_event::wait_result>
    stream_exchange_base<Derived, Frontend, Traits>::wait_event()
    {
        auto const policy = config_->timeout_policy.load();
        auto const duration = config_->timeout.load();
        if (policy == http_client::timeout_policy::never || duration <= std::chrono::steady_clock::duration::zero())
        {
            co_return co_await state_event_.wait();
        }
        if (policy == http_client::timeout_policy::overall)
        {
            auto const deadline = started_at_ + duration;
            auto const now = std::chrono::steady_clock::now();
            if (now >= deadline)
            {
                co_return httplib::util::async_event::wait_result::timed_out;
            }
            co_return co_await state_event_.wait_for(deadline - now);
        }
        co_return co_await state_event_.wait_for(duration);
    }

    template <typename Derived, typename Frontend, typename Traits>
    void
    stream_exchange_base<Derived, Frontend, Traits>::handle_wait_result(httplib::util::async_event::wait_result result)
    {
        if (result == httplib::util::async_event::wait_result::timed_out)
        {
            set_error_abort(net::error::make_error_code(net::error::timed_out), cancel_code);
        }
        else if (!stream_error_set_)
        {
            set_error_abort(net::error::make_error_code(net::error::operation_aborted), cancel_code);
        }
    }

    template <typename Derived, typename Frontend, typename Traits>
    void
    stream_exchange_base<Derived, Frontend, Traits>::set_error_abort(boost::system::error_code ec,
                                                                     reset_code_t reset_code) noexcept
    {
        if (!stream_error_set_)
        {
            stream_error_ = ec;
            stream_error_set_ = true;
        }
        auto const id = stream_id_.load();
        if (id != no_stream_id && !stream_closed_ && !aborted_ && frontend_)
        {
            aborted_ = true;
            frontend_->reset_stream(id, reset_code);
        }
        state_event_.notify_all();
    }

    template <typename Derived, typename Frontend, typename Traits>
    void
    stream_exchange_base<Derived, Frontend, Traits>::cancel_on_strand() noexcept
    {
        if (finished_)
        {
            release_accounting();
            return;
        }
        finished_ = true;
        if (!stream_error_set_)
        {
            stream_error_ = net::error::make_error_code(net::error::operation_aborted);
            stream_error_set_ = true;
        }
        auto const id = stream_id_.load();
        if (id != no_stream_id && !stream_closed_ && !aborted_ && frontend_)
        {
            aborted_ = true;
            frontend_->reset_stream(id, cancel_code);
        }
        discard_buffered_response();
        unregister_from_frontend();
        release_accounting();
        state_event_.close();
    }

    template <typename Derived, typename Frontend, typename Traits>
    void
    stream_exchange_base<Derived, Frontend, Traits>::release_request_on_strand() noexcept
    {
        if (finished_)
        {
            release_accounting();
            return;
        }
        finished_ = true;
        if (!stream_error_set_)
        {
            stream_error_ = net::error::make_error_code(net::error::operation_aborted);
            stream_error_set_ = true;
        }
        auto const id = stream_id_.load();
        if (id != no_stream_id && !stream_closed_ && !aborted_ && frontend_)
        {
            aborted_ = true;
            frontend_->reset_stream(id, cancel_code);
        }
        discard_buffered_response();
        unregister_from_frontend();
        release_accounting();
        state_event_.close();
    }

    template <typename Derived, typename Frontend, typename Traits>
    void
    stream_exchange_base<Derived, Frontend, Traits>::finish_response_on_strand() noexcept
    {
        if (finished_)
        {
            release_accounting();
            return;
        }
        finished_ = true;
        response_body_done_.store(true);
        unregister_from_frontend();
        release_accounting();
        state_event_.close();
    }

    template <typename Derived, typename Frontend, typename Traits>
    void
    stream_exchange_base<Derived, Frontend, Traits>::unregister_from_frontend() noexcept
    {
        if (frontend_)
        {
            frontend_->unregister_exchange(&derived(), stream_id_.load());
        }
    }

    template <typename Derived, typename Frontend, typename Traits>
    void
    stream_exchange_base<Derived, Frontend, Traits>::release_accounting() noexcept
    {
        if (accounted_.exchange(false) && frontend_)
        {
            frontend_->release_exchange_accounting();
        }
    }

    template <typename Derived, typename Frontend, typename Traits>
    void
    stream_exchange_base<Derived, Frontend, Traits>::discard_buffered_response() noexcept
    {
        auto const unread = response_body_.size() - response_body_head_;
        response_body_.clear();
        response_body_head_ = 0;
        if (unread > 0 && frontend_)
        {
            frontend_->consume_connection_data(unread);
        }
    }

    template <typename Derived, typename Frontend, typename Traits>
    void
    stream_exchange_base<Derived, Frontend, Traits>::update_body_done() noexcept
    {
        if (headers_received_ && response_eof_ && response_body_.size() == response_body_head_)
        {
            response_body_done_.store(true);
        }
    }

    template <typename Derived, typename Frontend, typename Traits>
    void
    stream_exchange_base<Derived, Frontend, Traits>::post_to_strand(
        void (stream_exchange_base::*fn)() noexcept) noexcept
    {
        try
        {
            auto self = this->shared_from_this();
            net::post(executor_, [self, fn]() noexcept { (self.get()->*fn)(); });
        }
        catch (...)
        {
        }
    }

    // =============================================================================
    // 前端回调（仅在 strand 上）
    // =============================================================================

    template <typename Derived, typename Frontend, typename Traits>
    void
    stream_exchange_base<Derived, Frontend, Traits>::on_response_headers_begin() noexcept
    {
        pending_headers_.clear();
        pending_status_ = 0;
        pending_has_status_ = false;
    }

    template <typename Derived, typename Frontend, typename Traits>
    void
    stream_exchange_base<Derived, Frontend, Traits>::on_response_header(std::string_view name, std::string_view value)
    {
        if (stream_error_set_)
        {
            return;
        }
        header_bytes_ += name.size() + value.size() + 32;
        if (header_bytes_ > config_->header_limit.load())
        {
            set_error_abort(make_error_code(http::error::header_limit), cancel_code);
            return;
        }
        if (!name.empty() && name.front() == ':')
        {
            if (name == ":status")
            {
                int status = 0;
                if (!http::parse_status(value, status))
                {
                    set_error_abort(make_error_code(http::error::bad_status), cancel_code);
                    return;
                }
                pending_status_ = status;
                pending_has_status_ = true;
                return;
            }
            set_error_abort(protocol_error(), cancel_code);
            return;
        }
        if (headers_received_)
        {
            return;
        }
        pending_headers_.emplace_back(std::string(name), std::string(value));
    }

    template <typename Derived, typename Frontend, typename Traits>
    void
    stream_exchange_base<Derived, Frontend, Traits>::on_response_headers_complete(bool end_stream)
    {
        if (stream_error_set_)
        {
            pending_headers_.clear();
            pending_status_ = 0;
            pending_has_status_ = false;
            return;
        }
        if (!pending_has_status_)
        {
            if (headers_received_)
            {
                pending_headers_.clear();
                if (end_stream)
                {
                    on_response_end_stream();
                }
                return;
            }
            pending_headers_.clear();
            set_error_abort(make_error_code(http::error::bad_status), cancel_code);
            return;
        }
        int const status = pending_status_;

        if (status >= 100 && status < 200)
        {
            pending_headers_.clear();
            pending_status_ = 0;
            pending_has_status_ = false;
            if ((forbid_101_upgrade && status == 101) || end_stream)
            {
                set_error_abort(protocol_error(), cancel_code);
            }
            return;
        }
        if (headers_received_)
        {
            pending_headers_.clear();
            pending_status_ = 0;
            pending_has_status_ = false;
            if (end_stream)
            {
                on_response_end_stream();
            }
            return;
        }
        if (status < 200 || status > 999)
        {
            pending_headers_.clear();
            pending_status_ = 0;
            pending_has_status_ = false;
            set_error_abort(make_error_code(http::error::bad_status), cancel_code);
            return;
        }

        response_msg_.clear();
        response_msg_.version(11);
        response_msg_.result(static_cast<http::status>(status));
        auto const reason = http::status_reason(static_cast<http::status>(status));
        if (reason != "<unknown-status>")
        {
            response_msg_.reason(reason);
        }

        std::optional<std::uint64_t> parsed_content_length;
        bool malformed = false;
        for (auto const& header : pending_headers_)
        {
            if (httplib::util::iequals(header.first, "content-length"))
            {
                auto const value = http::parse_content_length(header.second);
                if (!value || (parsed_content_length && *parsed_content_length != *value))
                {
                    malformed = true;
                    break;
                }
                parsed_content_length = value;
            }
            response_msg_.insert(header.first, header.second);
        }
        pending_headers_.clear();
        pending_status_ = 0;
        pending_has_status_ = false;
        if (malformed)
        {
            set_error_abort(make_error_code(http::error::bad_content_length), cancel_code);
            return;
        }
        if (parsed_content_length)
        {
            has_content_length_.store(true);
            content_length_.store(*parsed_content_length);
        }
        headers_received_ = true;
        ignore_body_ = request_method_ == http::method::head || status == 204 || status == 304;
        if (ignore_body_)
        {
            response_eof_ = true;
            response_body_done_.store(true);
        }
        else if (end_stream)
        {
            response_eof_ = true;
            update_body_done();
        }
        state_event_.notify_all();
    }

    template <typename Derived, typename Frontend, typename Traits>
    void
    stream_exchange_base<Derived, Frontend, Traits>::on_response_data(unsigned char const* data, std::size_t len)
    {
        if (len == 0)
        {
            return;
        }
        auto const id = stream_id_.load();
        if (stream_error_set_ || aborted_)
        {
            if (frontend_)
            {
                frontend_->consume_connection_data(len);
            }
            return;
        }
        if (!headers_received_)
        {
            set_error_abort(protocol_error(), cancel_code);
            if (frontend_)
            {
                frontend_->consume_connection_data(len);
            }
            return;
        }
        if (ignore_body_)
        {
            if (frontend_)
            {
                frontend_->consume_response_data(id, len, stream_closed_);
            }
            return;
        }
        if (response_body_received_ + len > config_->body_limit.load())
        {
            set_error_abort(make_error_code(http::error::body_limit), cancel_code);
            if (frontend_)
            {
                frontend_->consume_connection_data(len);
            }
            return;
        }
        response_body_received_ += len;
        response_body_.append(reinterpret_cast<char const*>(data), len);
        state_event_.notify_all();
    }

    template <typename Derived, typename Frontend, typename Traits>
    void
    stream_exchange_base<Derived, Frontend, Traits>::on_response_end_stream() noexcept
    {
        response_eof_ = true;
        update_body_done();
        state_event_.notify_all();
    }

    template <typename Derived, typename Frontend, typename Traits>
    void
    stream_exchange_base<Derived, Frontend, Traits>::on_stream_closed(reset_code_t error_code) noexcept
    {
        stream_closed_ = true;
        boost::system::error_code err;
        if (error_code != 0)
        {
            err = Derived::stream_error(error_code);
        }
        else if (!response_eof_)
        {
            err = make_error_code(http::error::end_of_stream);
        }
        else if (!request_eof_delivered_)
        {
            err = net::error::make_error_code(net::error::operation_aborted);
        }
        if (err && !stream_error_set_)
        {
            stream_error_ = err;
            stream_error_set_ = true;
        }
        update_body_done();
        state_event_.notify_all();
    }

    template <typename Derived, typename Frontend, typename Traits>
    void
    stream_exchange_base<Derived, Frontend, Traits>::on_connection_closed(boost::system::error_code ec) noexcept
    {
        connection_closed_ = true;
        stream_closed_ = true;
        if (!stream_error_set_)
        {
            if (!response_eof_)
            {
                stream_error_ = ec ? ec : make_error_code(http::error::end_of_stream);
                stream_error_set_ = true;
            }
            else if (!request_eof_delivered_)
            {
                stream_error_ = net::error::make_error_code(net::error::operation_aborted);
                stream_error_set_ = true;
            }
        }
        update_body_done();
        state_event_.notify_all();
    }

    template <typename Derived, typename Frontend, typename Traits>
    std::ptrdiff_t
    stream_exchange_base<Derived, Frontend, Traits>::on_read_request_data(unsigned char* buf,
                                                                          std::size_t length,
                                                                          std::uint32_t* flags) noexcept
    {
        provider_deferred_ = false;
        if (finished_ || stream_error_set_ || aborted_)
        {
            *flags |= data_flag_eof;
            request_eof_delivered_ = true;
            state_event_.notify_all();
            return 0;
        }
        if (request_out_.has_pending())
        {
            bool at_eof = false;
            auto const n = request_out_.copy_to(buf, length, at_eof);
            if (at_eof)
            {
                *flags |= data_flag_eof;
                request_eof_delivered_ = true;
            }
            state_event_.notify_all();
            return static_cast<std::ptrdiff_t>(n);
        }
        if (request_out_.eof())
        {
            *flags |= data_flag_eof;
            request_eof_delivered_ = true;
            state_event_.notify_all();
            return 0;
        }
        provider_deferred_ = true;
        return data_deferred;
    }

    template <typename Derived, typename Frontend, typename Traits>
    std::ptrdiff_t
    stream_exchange_base<Derived, Frontend, Traits>::on_read_request_data_direct(std::size_t length,
                                                                                 unsigned char const** data,
                                                                                 std::uint32_t* flags,
                                                                                 std::shared_ptr<void>& owner) noexcept
    {
        provider_deferred_ = false;
        if (finished_ || stream_error_set_ || aborted_)
        {
            *flags |= data_flag_eof;
            request_eof_delivered_ = true;
            state_event_.notify_all();
            return 0;
        }
        if (request_out_.has_pending())
        {
            bool at_eof = false;
            auto const n = request_out_.direct_view(length, data, owner, at_eof);
            if (at_eof)
            {
                *flags |= data_flag_eof;
                request_eof_delivered_ = true;
            }
            // 数据段已交给帧队列：等 on_direct_bytes_written 确认写出后再唤醒写入方。
            return static_cast<std::ptrdiff_t>(n);
        }
        if (request_out_.eof())
        {
            *flags |= data_flag_eof;
            request_eof_delivered_ = true;
            state_event_.notify_all();
            return 0;
        }
        provider_deferred_ = true;
        return data_deferred;
    }

    template <typename Derived, typename Frontend, typename Traits>
    void
    stream_exchange_base<Derived, Frontend, Traits>::on_direct_bytes_queued(std::size_t n) noexcept
    {
        request_out_.add_queued(n);
    }

    template <typename Derived, typename Frontend, typename Traits>
    void
    stream_exchange_base<Derived, Frontend, Traits>::on_direct_bytes_written(std::size_t n) noexcept
    {
        request_out_.sub_queued(n);
        state_event_.notify_all();
    }
} // namespace httplib::client
