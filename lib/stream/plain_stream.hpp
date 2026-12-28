#pragma once

// 自有 plain-stream socket 包装（替代 boost::beast::basic_stream + simple_rate_policy）：
//  - 读 / 写两个方向各自独立的超时定时器（expires_after / expires_at / expires_never）；
//  - 超时后关闭 socket，完成回调收到 net::error::timed_out；
//  - 读写限速（rate_policy() 的 read_limit / write_limit，按 1 秒时间片复位）；
//  - async_connect（单 endpoint 与 EndpointSequence 两种重载，使用写方向超时）；
//  - 同步 read_some / write_some（不施加超时，供需要同步读写的调用方使用）。
//
// 语义对齐原先使用的 Beast basic_stream，使上层（http_stream / ssl_stream /
// websocket::stream）无需改动调用约定。本头不依赖任何 boost/beast 头。

#include "httplib/forward.hpp"
#include <boost/asio/append.hpp>
#include <boost/asio/async_result.hpp>
#include <boost/asio/buffer.hpp>
#include <boost/asio/compose.hpp>
#include <boost/asio/connect.hpp>
#include <boost/asio/error.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/steady_timer.hpp>
#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <type_traits>
#include <utility>

namespace httplib::detail
{
    class plain_stream
    {
      public:
        using protocol_type = net::ip::tcp;
        using endpoint_type = protocol_type::endpoint;
        using socket_type = protocol_type::socket;
        using executor_type = socket_type::executor_type;
        using lowest_layer_type = socket_type;

        /// 简单读写限速策略：按 1 秒时间片补充额度（对齐 Beast simple_rate_policy）。
        class rate_policy_type
        {
          public:
            void
            read_limit(std::size_t bytes_per_second) noexcept
            {
                rd_limit_ = bytes_per_second;
                if (rd_remain_ > bytes_per_second)
                {
                    rd_remain_ = bytes_per_second;
                }
            }

            void
            write_limit(std::size_t bytes_per_second) noexcept
            {
                wr_limit_ = bytes_per_second;
                if (wr_remain_ > bytes_per_second)
                {
                    wr_remain_ = bytes_per_second;
                }
            }

          private:
            friend class plain_stream;

            static constexpr std::size_t all = (std::numeric_limits<std::size_t>::max)();

            std::size_t
            available_read_bytes() const noexcept
            {
                return rd_remain_;
            }

            std::size_t
            available_write_bytes() const noexcept
            {
                return wr_remain_;
            }

            void
            transfer_read_bytes(std::size_t n) noexcept
            {
                if (rd_remain_ != all)
                {
                    rd_remain_ = (n < rd_remain_) ? rd_remain_ - n : 0;
                }
            }

            void
            transfer_write_bytes(std::size_t n) noexcept
            {
                if (wr_remain_ != all)
                {
                    wr_remain_ = (n < wr_remain_) ? wr_remain_ - n : 0;
                }
            }

            void
            on_timer() noexcept
            {
                rd_remain_ = rd_limit_;
                wr_remain_ = wr_limit_;
            }

            std::size_t rd_remain_ = all;
            std::size_t wr_remain_ = all;
            std::size_t rd_limit_ = all;
            std::size_t wr_limit_ = all;
        };

      private:
        static constexpr net::steady_timer::time_point
        never_point() noexcept
        {
            return (net::steady_timer::time_point::max)();
        }

        static void
        timer_expires_at_quiet(net::steady_timer& timer, net::steady_timer::time_point tp) noexcept
        {
            try
            {
                (void)timer.expires_at(tp);
            }
            catch (...)
            {
            }
        }

        static void
        timer_expires_after_quiet(net::steady_timer& timer, net::steady_timer::duration d) noexcept
        {
            try
            {
                (void)timer.expires_after(d);
            }
            catch (...)
            {
            }
        }

        static std::size_t
        timer_cancel_quiet(net::steady_timer& timer) noexcept
        {
            try
            {
                return timer.cancel();
            }
            catch (...)
            {
                return 0;
            }
        }

        struct any_endpoint_condition
        {
            bool
            operator()(boost::system::error_code const&, endpoint_type const&) const noexcept
            {
                return true;
            }
        };

        struct op_state
        {
            net::steady_timer timer;
            std::uint64_t tick = 0;
            bool pending = false;
            bool timeout = false;

            explicit op_state(net::any_io_executor const& ex) : timer(ex)
            {
                timer_expires_at_quiet(timer, never_point());
            }
        };

        struct impl_type : std::enable_shared_from_this<impl_type>
        {
            socket_type socket;
            op_state read;
            op_state write;
            net::steady_timer rate_timer;
            int waiting = 0;
            rate_policy_type policy;

            explicit impl_type(net::any_io_executor const& ex)
                : socket(ex)
                , read(socket.get_executor())
                , write(socket.get_executor())
                , rate_timer(socket.get_executor())
            {
            }

            explicit impl_type(socket_type&& s)
                : socket(std::move(s))
                , read(socket.get_executor())
                , write(socket.get_executor())
                , rate_timer(socket.get_executor())
            {
            }

            void
            reset() noexcept
            {
                if (!read.pending)
                {
                    timer_expires_at_quiet(read.timer, never_point());
                }
                if (!write.pending)
                {
                    timer_expires_at_quiet(write.timer, never_point());
                }
            }

            void
            close() noexcept
            {
                {
                    boost::system::error_code ec;
                    socket.close(ec);
                }
                timer_cancel_quiet(rate_timer);
            }

            void
            on_timer(net::any_io_executor ex)
            {
                if (--waiting > 0)
                {
                    return;
                }
                timer_expires_after_quiet(rate_timer, std::chrono::seconds(1));
                policy.on_timer();

                struct handler
                {
                    std::weak_ptr<impl_type> wp;
                    net::any_io_executor ex;
                    using executor_type = net::any_io_executor;

                    executor_type
                    get_executor() const noexcept
                    {
                        return ex;
                    }

                    void
                    operator()(boost::system::error_code h_ec)
                    {
                        if (h_ec)
                        {
                            return;
                        }
                        auto sp = wp.lock();
                        if (!sp)
                        {
                            return;
                        }
                        sp->on_timer(ex);
                    }
                };

                ++waiting;
                rate_timer.async_wait(handler { weak_from_this(), ex });
            }
        };

        template <class Executor>
        struct timeout_handler
        {
            op_state* state;
            std::weak_ptr<impl_type> wp;
            std::uint64_t tick;
            Executor ex;

            using executor_type = Executor;

            executor_type
            get_executor() const noexcept
            {
                return ex;
            }

            void
            operator()(boost::system::error_code ec)
            {
                // 定时器被取消。
                if (ec == net::error::operation_aborted || ec)
                {
                    return;
                }

                auto sp = wp.lock();
                if (!sp)
                {
                    return;
                }

                // 过期定时器（操作已完成，tick 已前进）。
                if (tick < state->tick)
                {
                    return;
                }

                sp->close();
                state->timeout = true;
            }
        };

        /// 缓冲区序列的前缀视图（替代 Beast buffers_prefix）：按字节截断到 size。
        template <class BufferSequence>
        class prefix_buffers_view
        {
            using inner_iterator = decltype(net::buffer_sequence_begin(std::declval<BufferSequence const&>()));

          public:
            using value_type = std::conditional_t<
                std::is_convertible_v<decltype(*std::declval<inner_iterator>()), net::mutable_buffer>,
                net::mutable_buffer,
                net::const_buffer>;

            class const_iterator
            {
              public:
                using value_type = prefix_buffers_view::value_type;
                using pointer = value_type const*;
                using reference = value_type;
                using difference_type = std::ptrdiff_t;
                using iterator_category = std::forward_iterator_tag;

                const_iterator() = default;
                const_iterator(const_iterator const&) = default;
                const_iterator& operator=(const_iterator const&) = default;

                bool
                operator==(const_iterator const& other) const
                {
                    return it_ == other.it_;
                }

                bool
                operator!=(const_iterator const& other) const
                {
                    return !(*this == other);
                }

                reference
                operator*() const
                {
                    value_type v(*it_);
                    if (remain_ < v.size())
                    {
                        return value_type(v.data(), remain_);
                    }
                    return v;
                }

                pointer
                operator->() const = delete;

                const_iterator&
                operator++()
                {
                    value_type const v(*it_);
                    ++it_;
                    if (v.size() >= remain_)
                    {
                        remain_ = 0;
                        it_ = end_;
                    }
                    else
                    {
                        remain_ -= v.size();
                    }
                    return *this;
                }

                const_iterator
                operator++(int)
                {
                    auto temp = *this;
                    ++(*this);
                    return temp;
                }

              private:
                friend class prefix_buffers_view;

                const_iterator(inner_iterator it, inner_iterator end, std::size_t remain)
                    : it_(it)
                    , end_(end)
                    , remain_(remain)
                {
                    if (remain_ == 0)
                    {
                        it_ = end_;
                    }
                }

                inner_iterator it_ {};
                inner_iterator end_ {};
                std::size_t remain_ = 0;
            };

            prefix_buffers_view(std::size_t size, BufferSequence const& bs) : bs_(bs), size_(size) {}

            const_iterator
            begin() const
            {
                return const_iterator(net::buffer_sequence_begin(bs_), net::buffer_sequence_end(bs_), size_);
            }

            const_iterator
            end() const
            {
                auto const e = net::buffer_sequence_end(bs_);
                return const_iterator(e, e, 0);
            }

          private:
            BufferSequence bs_;
            std::size_t size_ = 0;
        };

        template <bool IsRead, class Buffers>
        struct transfer_op
        {
            std::shared_ptr<impl_type> impl;
            Buffers buffers;
            op_state* state = nullptr;
            bool pending_set = false;
            enum class stage
            {
                start,
                wait_rate,
                io,
                timeout_close,
                empty_io
            };
            stage stage_ = stage::start;

            transfer_op(std::shared_ptr<impl_type> i, Buffers const& b) : impl(std::move(i)), buffers(b) {}
            transfer_op(transfer_op const&) = delete;
            transfer_op& operator=(transfer_op const&) = delete;

            transfer_op(transfer_op&& other) noexcept
                : impl(std::move(other.impl))
                , buffers(std::move(other.buffers))
                , state(other.state)
                , pending_set(other.pending_set)
                , stage_(other.stage_)
            {
                other.state = nullptr;
                other.pending_set = false;
            }

            ~transfer_op()
            {
                if (pending_set && state)
                {
                    state->pending = false;
                }
            }

            std::size_t
            available() const noexcept
            {
                if constexpr (IsRead)
                {
                    return impl->policy.available_read_bytes();
                }
                else
                {
                    return impl->policy.available_write_bytes();
                }
            }

            void
            transfer(std::size_t n) noexcept
            {
                if constexpr (IsRead)
                {
                    impl->policy.transfer_read_bytes(n);
                }
                else
                {
                    impl->policy.transfer_write_bytes(n);
                }
            }

            template <class Self>
            void
            perform(Self& self, std::size_t amount)
            {
                std::size_t const total = net::buffer_size(buffers);
                if (amount >= total)
                {
                    if constexpr (IsRead)
                    {
                        impl->socket.async_read_some(buffers, std::move(self));
                    }
                    else
                    {
                        impl->socket.async_write_some(buffers, std::move(self));
                    }
                    return;
                }

                prefix_buffers_view<Buffers> prefix(amount, buffers);
                if constexpr (IsRead)
                {
                    impl->socket.async_read_some(prefix, std::move(self));
                }
                else
                {
                    impl->socket.async_write_some(prefix, std::move(self));
                }
            }

            template <class Self>
            void
            finish(Self& self, boost::system::error_code ec, std::size_t bytes)
            {
                if (pending_set && state)
                {
                    state->pending = false;
                    pending_set = false;
                }
                transfer(bytes);
                self.complete(ec, bytes);
            }

            template <class Self>
            void
            operator()(Self& self, boost::system::error_code ec = {}, std::size_t bytes = 0)
            {
                switch (stage_)
                {
                    case stage::start:
                    {
                        op_state& st = IsRead ? impl->read : impl->write;
                        state = &st;

                        // 同方向已有操作在途时的零长度操作（SSL 0 长度写探针）直接成功返回。
                        if (net::buffer_size(buffers) == 0 && st.pending)
                        {
                            pending_set = false;
                            self.complete(boost::system::error_code {}, std::size_t { 0 });
                            return;
                        }

                        st.pending = true;
                        pending_set = true;

                        if (st.timer.expiry() <= std::chrono::steady_clock::now())
                        {
                            stage_ = stage::timeout_close;
                            auto const ex = self.get_executor();
                            net::post(ex,
                                      net::append(std::move(self), boost::system::error_code {}, std::size_t { 0 }));
                            return;
                        }

                        if (net::buffer_size(buffers) == 0)
                        {
                            stage_ = stage::empty_io;
                            perform(self, 0);
                            return;
                        }

                        if (st.timer.expiry() != never_point())
                        {
                            using ex_t = std::decay_t<decltype(self.get_executor())>;
                            st.timer.async_wait(timeout_handler<ex_t> { state, impl, st.tick, self.get_executor() });
                        }

                        std::size_t const amount = available();
                        if (amount == 0)
                        {
                            ++impl->waiting;
                            stage_ = stage::wait_rate;
                            impl->rate_timer.async_wait(std::move(self));
                            return;
                        }

                        stage_ = stage::io;
                        perform(self, amount);
                        return;
                    }

                    case stage::wait_rate:
                    {
                        if (ec)
                        {
                            if (state->timeout)
                            {
                                ec = net::error::make_error_code(net::error::timed_out);
                                state->timeout = false;
                            }
                            finish(self, ec, 0);
                            return;
                        }

                        impl->on_timer(net::any_io_executor(self.get_executor()));

                        std::size_t const amount = (std::max)(available(), std::size_t { 1 });
                        stage_ = stage::io;
                        perform(self, amount);
                        return;
                    }

                    case stage::io:
                    {
                        if (state->timer.expiry() != never_point())
                        {
                            ++state->tick;
                            auto const n = timer_cancel_quiet(state->timer);
                            if (n == 0 && state->timeout)
                            {
                                ec = net::error::make_error_code(net::error::timed_out);
                                state->timeout = false;
                            }
                        }
                        finish(self, ec, bytes);
                        return;
                    }

                    case stage::timeout_close:
                    {
                        impl->close();
                        finish(self, net::error::make_error_code(net::error::timed_out), 0);
                        return;
                    }

                    case stage::empty_io:
                    {
                        finish(self, ec, bytes);
                        return;
                    }
                }
            }
        };

        struct connect_endpoint_op
        {
            std::shared_ptr<impl_type> impl;
            endpoint_type ep;
            bool started = false;
            bool pending_set = false;

            connect_endpoint_op(std::shared_ptr<impl_type> i, endpoint_type const& e) : impl(std::move(i)), ep(e) {}
            connect_endpoint_op(connect_endpoint_op const&) = delete;
            connect_endpoint_op& operator=(connect_endpoint_op const&) = delete;

            connect_endpoint_op(connect_endpoint_op&& other) noexcept
                : impl(std::move(other.impl))
                , ep(other.ep)
                , started(other.started)
                , pending_set(other.pending_set)
            {
                other.started = false;
                other.pending_set = false;
            }

            ~connect_endpoint_op()
            {
                reset_pending();
            }

            void
            reset_pending() noexcept
            {
                if (pending_set)
                {
                    impl->read.pending = false;
                    impl->write.pending = false;
                    pending_set = false;
                }
            }

            template <class Self>
            void
            start(Self& self)
            {
                started = true;
                impl->read.pending = true;
                impl->write.pending = true;
                pending_set = true;

                op_state& st = impl->write;
                if (st.timer.expiry() != never_point())
                {
                    using ex_t = std::decay_t<decltype(self.get_executor())>;
                    st.timer.async_wait(timeout_handler<ex_t> { &st, impl, st.tick, self.get_executor() });
                }

                impl->socket.async_connect(ep, std::move(self));
            }

            template <class Self>
            void
            operator()(Self& self)
            {
                if (!started)
                {
                    start(self);
                }
            }

            template <class Self>
            void
            operator()(Self& self, boost::system::error_code ec)
            {
                op_state& st = impl->write;
                if (st.timer.expiry() != never_point())
                {
                    ++st.tick;
                    auto const n = timer_cancel_quiet(st.timer);
                    if (n == 0 && st.timeout)
                    {
                        ec = net::error::make_error_code(net::error::timed_out);
                        st.timeout = false;
                    }
                }
                reset_pending();
                self.complete(ec);
            }
        };

        template <class Endpoints, class Condition>
        struct connect_range_op
        {
            std::shared_ptr<impl_type> impl;
            Endpoints endpoints;
            Condition condition;
            bool started = false;
            bool pending_set = false;

            connect_range_op(std::shared_ptr<impl_type> i, Endpoints const& eps, Condition cond)
                : impl(std::move(i))
                , endpoints(eps)
                , condition(std::move(cond))
            {
            }
            connect_range_op(connect_range_op const&) = delete;
            connect_range_op& operator=(connect_range_op const&) = delete;

            connect_range_op(connect_range_op&& other) noexcept
                : impl(std::move(other.impl))
                , endpoints(std::move(other.endpoints))
                , condition(std::move(other.condition))
                , started(other.started)
                , pending_set(other.pending_set)
            {
                other.started = false;
                other.pending_set = false;
            }

            ~connect_range_op()
            {
                reset_pending();
            }

            void
            reset_pending() noexcept
            {
                if (pending_set)
                {
                    impl->read.pending = false;
                    impl->write.pending = false;
                    pending_set = false;
                }
            }

            template <class Self>
            void
            start(Self& self)
            {
                started = true;
                impl->read.pending = true;
                impl->write.pending = true;
                pending_set = true;

                op_state& st = impl->write;
                if (st.timer.expiry() != never_point())
                {
                    using ex_t = std::decay_t<decltype(self.get_executor())>;
                    st.timer.async_wait(timeout_handler<ex_t> { &st, impl, st.tick, self.get_executor() });
                }

                net::async_connect(impl->socket, endpoints, condition, std::move(self));
            }

            template <class Self>
            void
            operator()(Self& self)
            {
                if (!started)
                {
                    start(self);
                }
            }

            template <class Self>
            void
            operator()(Self& self, boost::system::error_code ec, endpoint_type ep)
            {
                op_state& st = impl->write;
                if (st.timer.expiry() != never_point())
                {
                    ++st.tick;
                    auto const n = timer_cancel_quiet(st.timer);
                    if (n == 0 && st.timeout)
                    {
                        ec = net::error::make_error_code(net::error::timed_out);
                        st.timeout = false;
                    }
                }
                reset_pending();
                self.complete(ec, ep);
            }
        };

      public:
        explicit plain_stream(net::any_io_executor const& ex) : impl_(std::make_shared<impl_type>(ex)) {}

        explicit plain_stream(socket_type&& s) : impl_(std::make_shared<impl_type>(std::move(s))) {}

        plain_stream(plain_stream const&) = delete;
        plain_stream& operator=(plain_stream const&) = delete;

        plain_stream(plain_stream&& other) noexcept : impl_(std::move(other.impl_)) {}

        plain_stream&
        operator=(plain_stream&& other) noexcept
        {
            if (this != &other)
            {
                if (impl_)
                {
                    impl_->close();
                }
                impl_ = std::move(other.impl_);
            }
            return *this;
        }

        ~plain_stream()
        {
            if (impl_)
            {
                impl_->close();
            }
        }

        socket_type&
        socket() noexcept
        {
            return impl_->socket;
        }

        socket_type const&
        socket() const noexcept
        {
            return impl_->socket;
        }

        lowest_layer_type&
        lowest_layer() noexcept
        {
            return impl_->socket;
        }

        lowest_layer_type const&
        lowest_layer() const noexcept
        {
            return impl_->socket;
        }

        executor_type
        get_executor() const noexcept
        {
            return impl_->socket.get_executor();
        }

        bool
        is_open() const noexcept
        {
            return impl_->socket.is_open();
        }

        void
        cancel()
        {
            boost::system::error_code ec;
            impl_->socket.cancel(ec);
            timer_cancel_quiet(impl_->rate_timer);
        }

        void
        close() noexcept
        {
            impl_->close();
        }

        void
        expires_after(net::steady_timer::duration expiry_time)
        {
            if (!impl_->read.pending)
            {
                timer_expires_after_quiet(impl_->read.timer, expiry_time);
            }
            if (!impl_->write.pending)
            {
                timer_expires_after_quiet(impl_->write.timer, expiry_time);
            }
        }

        void
        expires_at(net::steady_timer::time_point expiry_time)
        {
            if (!impl_->read.pending)
            {
                timer_expires_at_quiet(impl_->read.timer, expiry_time);
            }
            if (!impl_->write.pending)
            {
                timer_expires_at_quiet(impl_->write.timer, expiry_time);
            }
        }

        void
        expires_never()
        {
            impl_->reset();
        }

        rate_policy_type&
        rate_policy() noexcept
        {
            return impl_->policy;
        }

        rate_policy_type const&
        rate_policy() const noexcept
        {
            return impl_->policy;
        }

        // ---- 同步操作（不施加超时） ----

        template <class MutableBufferSequence>
        std::size_t
        read_some(MutableBufferSequence const& buffers, boost::system::error_code& ec)
        {
            return impl_->socket.read_some(buffers, ec);
        }

        template <class ConstBufferSequence>
        std::size_t
        write_some(ConstBufferSequence const& buffers, boost::system::error_code& ec)
        {
            return impl_->socket.write_some(buffers, ec);
        }

        // ---- 异步读写 ----

        template <class MutableBufferSequence, class ReadHandler>
        auto
        async_read_some(MutableBufferSequence const& buffers, ReadHandler&& handler)
        {
            // 无限速且未设流级超时（服务端连接走自身的时间轮超时）：直接落到 socket，
            // 省掉 transfer_op 的 shared_ptr 引用计数与一层 async_compose 状态机。
            if (impl_->policy.available_read_bytes() == rate_policy_type::all
                && impl_->read.timer.expiry() == never_point())
            {
                return impl_->socket.async_read_some(buffers, std::forward<ReadHandler>(handler));
            }
            using buffers_t = std::decay_t<MutableBufferSequence>;
            return net::async_compose<ReadHandler, void(boost::system::error_code, std::size_t)>(
                transfer_op<true, buffers_t> { impl_, buffers }, handler, impl_->socket);
        }

        template <class ConstBufferSequence, class WriteHandler>
        auto
        async_write_some(ConstBufferSequence const& buffers, WriteHandler&& handler)
        {
            if (impl_->policy.available_write_bytes() == rate_policy_type::all
                && impl_->write.timer.expiry() == never_point())
            {
                return impl_->socket.async_write_some(buffers, std::forward<WriteHandler>(handler));
            }
            using buffers_t = std::decay_t<ConstBufferSequence>;
            return net::async_compose<WriteHandler, void(boost::system::error_code, std::size_t)>(
                transfer_op<false, buffers_t> { impl_, buffers }, handler, impl_->socket);
        }

        // ---- 异步连接（使用写方向超时） ----

        template <class ConnectHandler>
        auto
        async_connect(endpoint_type const& ep, ConnectHandler&& handler)
        {
            return net::async_compose<ConnectHandler, void(boost::system::error_code)>(
                connect_endpoint_op { impl_, ep }, handler, impl_->socket);
        }

        template <class EndpointSequence, class ConnectHandler>
        auto
        async_connect(EndpointSequence const& endpoints, ConnectHandler&& handler)
        {
            using eps_t = std::decay_t<EndpointSequence>;
            return net::async_compose<ConnectHandler, void(boost::system::error_code, endpoint_type)>(
                connect_range_op<eps_t, any_endpoint_condition> { impl_, endpoints, any_endpoint_condition {} },
                handler,
                impl_->socket);
        }

      private:
        std::shared_ptr<impl_type> impl_;
    };
} // namespace httplib::detail
