#pragma once

// 只挂给 httplib 库自身的 PCH，见 lib/CMakeLists.txt。
//
// <boost/asio/ssl.hpp> 里的 ssl_category::message() 是 inline 定义，引用 libcrypto 的
// ERR_lib_error_string / ERR_reason_error_string。把它放进所有 target 共用的
// httplib_pch.hpp，会让每个挂 PCH 的 target 都产生对 OpenSSL 的硬依赖——而 SHARED
// 构建下 OpenSSL 只是本库的 PRIVATE 依赖，不会传播给 examples / 外部消费者。
// 库自身 PRIVATE 链接了 OpenSSL::SSL / OpenSSL::Crypto，所以只有它该拿到这份头。

#include <boost/asio/ssl.hpp>
