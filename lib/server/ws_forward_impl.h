#pragma once
#include "beast_alias.hpp"
#include "httplib/forward.hpp"
#include "httplib/server/server.hpp"
#include "httplib/server/websocket_conn.hpp"
#include "proxy_util.hpp"
#include "upstream_lease.hpp"
#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/awaitable.hpp>
#include <boost/beast/http/fields.hpp>
#include <memory>
#include <spdlog/spdlog.h>
#include <string>
#include <string_view>

namespace httplib::client
{
    class ws_client;
}

namespace httplib::server::detail
{
    /**
     * \brief Per-connection WebSocket forward state.
     * \details Persisted on the handshake request for the whole forwarded session.
     * One object per connection; keeps the upstream client and interceptor alive and
     * lets the router-level message/close handlers and the connection abort path
     * reach them through a single request_data slot.
     */
    struct ws_forward_state
    {
        std::shared_ptr<client::ws_client> upstream;
        std::shared_ptr<ws_interceptor> interceptor;
        std::shared_ptr<upstream_lease> lease;
    };

    using ws_forward_state_ptr = std::shared_ptr<ws_forward_state>;

    /// \brief Release the upstream in-flight accounting for a forwarded session.
    /// \details Safe to call more than once; the lease is cleared after the first
    /// release, and upstream_lease's destructor performs the actual provider call.
    inline void
    release_upstream_accounting(ws_forward_state_ptr const& state)
    {
        if (state && state->lease)
        {
            state->lease.reset();
        }
    }

    /**
     * \brief Per-connection WebSocket forward execution context.
     * \details Created once per forwarded connection inside the route's open
     * handler; never shared across connections. Mirrors reverse_proxy_context so
     * each stage stays small and failures funnel through one place.
     */
    class ws_forward_context
    {
      public:
        ws_forward_context(std::string prefix,
                           std::shared_ptr<upstream_provider> provider,
                           http_server::ws_interceptor_factory factory,
                           std::shared_ptr<http_server::impl> ser);

        /// Entry point invoked from the route's open handler.
        net::awaitable<void> run(websocket_conn::weak_ptr wp);

        /// Downstream -> upstream relay (registered as the route message handler).
        static net::awaitable<void> send_to_upstream(websocket_conn::weak_ptr wp, websocket_message const& msg);

        /// Upstream teardown on client disconnect (registered as the route close handler).
        static net::awaitable<void> close_upstream(websocket_conn::weak_ptr wp);

      private:
        // ---- stages (each maps 1:1 to a block of the original open handler) ----

        /// Create the interceptor, resolve + parse the upstream URL, build the
        /// rewritten path and upstream headers. Closes the connection on failure.
        net::awaitable<bool> prepare_upstream(websocket_conn& conn);
        std::shared_ptr<spdlog::logger> get_logger() const;

      private:
        std::string prefix_;
        std::shared_ptr<upstream_provider> provider_;
        http_server::ws_interceptor_factory factory_;
        std::shared_ptr<http_server::impl> ser_;

        // ---- per-connection state (set by prepare_upstream) ----
        std::shared_ptr<ws_interceptor> interceptor_;
        parsed_upstream upstream_;
        httplib::headers upstream_headers_ {};
        std::shared_ptr<upstream_lease> lease_;
    };
} // namespace httplib::server::detail
