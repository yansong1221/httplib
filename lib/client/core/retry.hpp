#pragma once
#include "client/core/exchange.hpp"
#include "http/error.h"
#include <boost/asio/awaitable.hpp>
#include <boost/asio/error.hpp>
#include <boost/system/error_code.hpp>

namespace httplib::client::detail
{
    /// 可重试的传输错误：复用池化连接时，对端已关闭导致的写出失败。
    inline bool
    is_retryable(boost::system::error_code ec)
    {
        return ec == boost::asio::error::connection_aborted || ec == boost::asio::error::connection_reset
               || ec == httplib::http::error::end_of_stream;
    }

    /**
     * @brief 共享死连接重试：请求头尚未上线且遇到可重试错误时，经交换重连并重发一次。
     *
     * eager（write_message）与 lazy（begin_stream）共用同一判定；exchange 只暴露
     * reset_for_retry() 与 reset_request_writer() 原语，不包含重试策略。
     */
    template <typename Writer>
    net::awaitable<boost::system::error_code>
    write_request_with_retry(client_exchange& exchange, Writer& writer)
    {
        auto ec = co_await writer.write_message();
        if (ec && is_retryable(ec) && !writer.header_done())
        {
            co_await exchange.reset_for_retry();
            writer.reset_serializer();
            ec = co_await writer.write_message();
        }
        co_return ec;
    }

    template <typename Writer>
    net::awaitable<boost::system::error_code>
    begin_stream_with_retry(client_exchange& exchange, Writer& writer)
    {
        auto ec = co_await writer.begin_stream();
        if (ec && is_retryable(ec) && !writer.header_done())
        {
            co_await exchange.reset_for_retry();
            writer.reset_serializer();
            ec = co_await writer.begin_stream();
        }
        co_return ec;
    }
} // namespace httplib::client::detail
