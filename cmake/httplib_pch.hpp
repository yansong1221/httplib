#pragma once

// 预编译头：只放「每个编译单元都要、且几乎不变」的重头。
//
// 实测单 TU 前端时间约一半花在解析这些头的包含树上：Boost.Asio 各家头文件
// 经多数 .cpp 展开。放进 PCH 后这些头在全量构建里只解析一次。
//
// Beast 只剩 WebSocket 还在用（阶段 4 已把 HTTP 路径的 Beast 依赖剥离），因此
// PCH 里只保留 <boost/beast/websocket.hpp>，不再放 beast/core.hpp 与
// beast/http.hpp。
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

#include <boost/beast/websocket.hpp>

// 刻意**不**放 <boost/asio/ssl.hpp>：它的 ssl_category::message() 是 inline 定义，
// 引用 libcrypto 的 ERR_lib_error_string / ERR_reason_error_string。PCH 里的 inline
// 定义会落进每个 target 的 cmake_pch.obj，于是凡挂本 PCH 的 target（examples 也算）
// 都要链 OpenSSL；SHARED 构建下 OpenSSL 只是 httplib 的 PRIVATE 依赖、不向消费者
// 传播，examples 会以 LNK2019 失败。SSL 头只挂给库自身（cmake/httplib_pch_ssl.hpp，
// 见 lib/CMakeLists.txt）——examples 走的是 PIMPL 公共头，本就用不到它。
