#pragma once

// 预编译头：只放「每个编译单元都要、且几乎不变」的重头。
//
// 实测单 TU 前端时间约一半花在解析这些头的包含树上：boost/beast/http.hpp 一家
// 就约 2s，而它经 lib/beast_alias.hpp 进了 50 多个 TU。放进 PCH 后这些头在全量
// 构建里只解析一次。
//
// 刻意**不**放：STL、boost::json、spdlog、fmt。它们只被一部分 TU 用到，塞进来
// 会让 PCH 文件变大（Debug 下带调试信息），每个 TU 读取 PCH 的成本跟着涨，反而
// 拖慢增量编译。
//
// 规则：**不要**往这里加 lib/ 或 include/httplib/ 下会经常改动的头——改了它们
// 就会触发全量重编。本文件的内容应随第三方依赖升级，而不是随业务代码改动。

#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/awaitable.hpp>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/error.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/strand.hpp>
#include <boost/asio/use_awaitable.hpp>

#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/beast/websocket.hpp>

#if defined(HTTPLIB_ENABLED_SSL)
#include <boost/asio/ssl.hpp>
#endif
