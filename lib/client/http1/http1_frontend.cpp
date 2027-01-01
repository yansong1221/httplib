#include "http1_frontend.hpp"
#include "http1_exchange.hpp"
#include "httplib/client/error.hpp"
#include <boost/asio/dispatch.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/use_future.hpp>

namespace httplib::client
{
    http1_frontend::http1_frontend(std::shared_ptr<client_connection> connection)
        : client_frontend_base(std::move(connection))
    {
    }

    bool
    http1_frontend::has_active_session() const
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

    net::awaitable<std::shared_ptr<client_exchange>>
    http1_frontend::begin_exchange(std::shared_ptr<void> writer_token, boost::system::error_code& ec)
    {
        co_await net::dispatch(strand(), net::use_awaitable);
        ec.clear();

        auto exchange = std::make_shared<http1_exchange>(shared_from_this());
        {
            std::unique_lock<std::recursive_mutex> lck(stream_mutex_);
            if (!read_impl_.expired() || !write_impl_.expired())
            {
                ec = make_error_code(error::already_in_use);
                co_return nullptr;
            }
            // 清掉已过期槽位残留的身份裸指针，避免地址复用造成误匹配。
            read_impl_.reset();
            read_token_ptr_ = nullptr;
            write_impl_.reset();
            write_token_ptr_ = nullptr;

            auto token = writer_token ? std::move(writer_token) : std::static_pointer_cast<void>(exchange);
            write_impl_ = token;
            write_token_ptr_ = token.get();
            exchange->write_token_.store(token.get());
        }
        co_return exchange;
    }

    net::strand<net::any_io_executor>&
    http1_frontend::strand() noexcept
    {
        return connection_->strand();
    }

    std::shared_ptr<httplib::detail::http_stream>
    http1_frontend::stream() const noexcept
    {
        return connection_->stream();
    }

    net::awaitable<void>
    http1_frontend::co_connect(boost::system::error_code& ec)
    {
        co_await connection_->co_connect(ec);
    }

    void
    http1_frontend::begin_io()
    {
        connection_->begin_io();
    }

    void
    http1_frontend::end_io()
    {
        connection_->end_io();
    }

    void
    http1_frontend::finish_io()
    {
        connection_->finish_io();
    }

    void
    http1_frontend::release_write_slot(void const* token) noexcept
    {
        std::unique_lock<std::recursive_mutex> lck(stream_mutex_);
        if (token && token == write_token_ptr_)
        {
            write_impl_.reset();
            write_token_ptr_ = nullptr;
        }
    }

    void
    http1_frontend::release_read_slot(void const* token) noexcept
    {
        std::unique_lock<std::recursive_mutex> lck(stream_mutex_);
        if (token && token == read_token_ptr_)
        {
            read_impl_.reset();
            read_token_ptr_ = nullptr;
        }
    }

    void
    http1_frontend::attach_response_slot(void const* write_token, std::shared_ptr<void> const& response_token)
    {
        std::unique_lock<std::recursive_mutex> lck(stream_mutex_);
        if (write_token && write_token == write_token_ptr_)
        {
            write_impl_.reset();
            write_token_ptr_ = nullptr;
        }
        read_impl_ = response_token;
        read_token_ptr_ = response_token.get();
    }

    void
    http1_frontend::cancel_exchange(void const* write_token, void const* read_token) noexcept
    {
        bool matched = false;
        {
            std::unique_lock<std::recursive_mutex> lck(stream_mutex_);
            if (write_token && write_token == write_token_ptr_)
            {
                write_impl_.reset();
                write_token_ptr_ = nullptr;
                matched = true;
            }
            if (read_token && read_token == read_token_ptr_)
            {
                read_impl_.reset();
                read_token_ptr_ = nullptr;
                matched = true;
            }
            if (!matched)
            {
                return;
            }
        }

        auto s = connection_->detach_stream();
        try
        {
            auto self = shared_from_this();
            net::post(connection_->executor(), [self, s]() { self->connection_->close_detached_on_strand(s); });
        }
        catch (...)
        {
            if (s)
            {
                boost::system::error_code ec;
                s->close(ec);
            }
        }
    }
} // namespace httplib::client
