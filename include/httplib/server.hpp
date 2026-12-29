#pragma once
/// \file
/// \brief 服务端模块公共入口（类型分布于 \c server/ 与 \c server/middleware/）。
/// \details 一次拿全服务端 API：路由器、服务器、请求/响应、WebSocket、流式写出器、
///          反向代理策略与全部内置中间件。按需包含更省：
///          - 只要路由与请求/响应：\c server/server.hpp + \c server/router.hpp；
///          - 只要中间件：\c server/middleware/ 下的单个头（\c jwt_auth.hpp 会连带 \c httplib/jwt.hpp）。
///
/// \code
///     #include <httplib/server.hpp>
///
///     httplib::net::io_context ioc;
///     httplib::server::http_server svr(ioc);
///     svr.router().set_http_handler<httplib::http::method::get>("/ping", handler);
/// \endcode

#include "httplib/server/controller.hpp"
#include "httplib/server/middleware/auth.hpp"
#include "httplib/server/middleware/cors.hpp"
#include "httplib/server/middleware/data.hpp"
#include "httplib/server/middleware/jwt_auth.hpp"
#include "httplib/server/middleware/rate_limit.hpp"
#include "httplib/server/middleware/session.hpp"
#include "httplib/server/mount_point_entry.hpp"
#include "httplib/server/ndjson_writer.hpp"
#include "httplib/server/proxy_interceptor.hpp"
#include "httplib/server/proxy_strategy.hpp"
#include "httplib/server/request.hpp"
#include "httplib/server/request_data.hpp"
#include "httplib/server/response.hpp"
#include "httplib/server/router.hpp"
#include "httplib/server/server.hpp"
#include "httplib/server/sse_writer.hpp"
#include "httplib/server/stream_writer.hpp"
#include "httplib/server/websocket_conn.hpp"
#include "httplib/server/ws_interceptor.hpp"
