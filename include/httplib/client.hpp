#pragma once
/// \file
/// \brief 客户端模块公共入口（类型分布于 \c client/ 子目录）。
/// \details 一次拿全客户端 API：\ref client::http_client、请求/响应、连接池、缓存、
///          下载器、代理隧道与 WebSocket 客户端。只要单个客户端时包含
///          \c client/client.hpp 即可，其余能力（下载器、磁盘缓存、连接池）按需追加。
///
/// \code
///     #include <httplib/client.hpp>
///
///     httplib::client::http_client cli("http://127.0.0.1:8080");
///     auto resp = co_await cli.async_get("/ping");
/// \endcode

#include "httplib/client/cache.hpp"
#include "httplib/client/client.hpp"
#include "httplib/client/client_pool.hpp"
#include "httplib/client/disk_cache.hpp"
#include "httplib/client/downloader.hpp"
#include "httplib/client/error.hpp"
#include "httplib/client/lazy_request.hpp"
#include "httplib/client/proxy_client.hpp"
#include "httplib/client/request.hpp"
#include "httplib/client/response.hpp"
#include "httplib/client/stream_reader.hpp"
#include "httplib/client/ws_client.hpp"
