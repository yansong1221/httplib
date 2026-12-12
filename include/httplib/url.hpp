#pragma once
/// \file
/// \brief URL 模块公共入口（类型分布于 \c url/ 子目录）。
/// \details \ref url::url 负责解析与编码，\ref url::scheme 是协议前缀枚举。
///          两者很小，本头与分别包含单个子头的成本几乎一样，只是省一次记忆路径。
///
/// \code
///     #include <httplib/url.hpp>
///
///     auto u = httplib::url::url::parse("https://example.com/a?b=1");
/// \endcode

#include "httplib/url/scheme.hpp"
#include "httplib/url/url.hpp"
