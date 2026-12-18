#pragma once

namespace httplib::server
{

    class request;
    class response;
    class http_server;
    class sub_router;
    class router;
    template <typename Controller>
    class controller;
    class websocket_conn;
    class mount_point_entry;

    class stream_writer;
    class sse_writer;
    class ndjson_writer;

    class proxy_interceptor;
    class ws_interceptor;
    class upstream_provider;

    enum class upstream_locator;

} // namespace httplib::server
