#pragma once
/// \file
/// \brief 并发与字符串工具模块公共入口（类型分布于 \c util/ 子目录）。
/// \details 一次拿全 \ref util 命名空间：协程原语（\ref util::async_mutex、
///          \ref util::async_event、\ref util::action_queue、\ref util::when_all、
///          \ref util::ticker、\ref util::sleep）、函数特征（\c function_traits）、
///          字符串工具与 \ref util::use_awaitable。
///          本头把 12 个工具头一起拉进来，生产代码里按需包含单个头更省。
///
/// \code
///     #include <httplib/util.hpp>
///
///     httplib::util::async_mutex mtx;
///     auto guard = co_await mtx.async_lock();
/// \endcode

#include "httplib/util/action_queue.hpp"
#include "httplib/util/async_event.hpp"
#include "httplib/util/async_mutex.hpp"
#include "httplib/util/misc.hpp"
#include "httplib/util/sleep.hpp"
#include "httplib/util/string_hash.hpp"
#include "httplib/util/string_util.hpp"
#include "httplib/util/throw.hpp"
#include "httplib/util/ticker.hpp"
#include "httplib/util/type_traits.hpp"
#include "httplib/util/use_awaitable.hpp"
#include "httplib/util/when_all.hpp"
