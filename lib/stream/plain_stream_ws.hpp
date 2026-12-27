#pragma once

// 为 Beast WebSocket 的定制点提供 plain_stream 重载：
//   - beast_close_socket(plain_stream&)：websocket 重置/超时时关闭底层 socket；
//   - teardown / async_teardown(role, plain_stream&, ...)：转发到其 tcp socket 的
//     Beast 实现（非阻塞读到 EOF + shutdown/close）。
// 仅 WebSocket 相关路径包含本头（阶段 5 自写 RFC6455 后一并移除）。

#include "plain_stream.hpp"
#include <boost/beast/core/role.hpp>
#include <boost/beast/websocket/teardown.hpp>
#include <boost/system/error_code.hpp>
#include <utility>

namespace httplib::detail
{
    inline void
    beast_close_socket(plain_stream& stream)
    {
        boost::system::error_code ec;
        stream.socket().close(ec);
    }

    inline void
    teardown(boost::beast::role_type role, plain_stream& stream, boost::system::error_code& ec)
    {
        using boost::beast::websocket::teardown;
        teardown(role, stream.socket(), ec);
    }

    template <class TeardownHandler>
    void
    async_teardown(boost::beast::role_type role, plain_stream& stream, TeardownHandler&& handler)
    {
        using boost::beast::websocket::async_teardown;
        async_teardown(role, stream.socket(), std::forward<TeardownHandler>(handler));
    }
} // namespace httplib::detail
