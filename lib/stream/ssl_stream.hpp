#pragma once
#include "httplib/forward.hpp"
#include <boost/asio/ssl/error.hpp>
#include <boost/asio/ssl/stream.hpp>
#include <memory>

// 仅 SSL 构建包含：带共享 context 生命周期的 ssl::stream 包装。WebSocket
// 握手现在由自有 websocket::stream 完成，不再需要 Beast 的 ssl teardown 定制点。
namespace httplib::detail
{

    template <class NextLayer>
    struct ssl_stream : public net::ssl::stream<NextLayer>
    {
        using net::ssl::stream<NextLayer>::stream;

        template <typename Arg>
        ssl_stream(Arg&& arg, std::shared_ptr<net::ssl::context> ctx)
            : net::ssl::stream<NextLayer>(std::move(arg), *ctx)
            , ssl_ctx_(ctx)
        {
        }

      private:
        std::shared_ptr<net::ssl::context> ssl_ctx_;
    };

} // namespace httplib::detail
