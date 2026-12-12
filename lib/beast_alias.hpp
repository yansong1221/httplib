// lib/ 私有头：Beast 的命名空间别名。
//
// beast / http / websocket 这三个别名只放在这里，不放在公共头里——公共面上不应该
// 出现任何指向 boost::beast 的名字，调用方想用 Beast 请自己 #include。
//
// lib/ 下所有用到 http:: / websocket:: / beast:: 的文件都需要包含本头。本头同时
// 转出 include/httplib/forward.hpp 提供的公共别名（net / ssl / tcp），因为 lib 的
// 实现文件几乎总在用这些别名，逐文件重复包含只是噪音。公共头不要包含本头。
#pragma once

#include "httplib/forward.hpp"

#include <boost/beast/core/role.hpp>
#include <boost/beast/http.hpp>
#include <boost/beast/websocket.hpp>

namespace httplib
{
    namespace beast = boost::beast;
    namespace http = beast::http;
    namespace websocket = beast::websocket;
} // namespace httplib
