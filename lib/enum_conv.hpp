#pragma once

// httplib::field 到线上字段名 / 线上字段名到 httplib::field 的映射入口。
// 本头是 lib 私有头（include/httplib/ 里不出现 Beast/Boost 类型），只依赖
// 公共枚举头与纯字符串 iequals。
//
// method/status 名字表同样来自公共头 httplib/http/enums.hpp 的 X-macro
// （HTTPLIB_METHOD_TABLE / HTTPLIB_STATUS_TABLE / HTTPLIB_FIELD_TABLE），
// method_name_text 在 lib/http/message.cpp、status_reason 在 lib/http/message.cpp
// 展开，不另维护第二份清单。

#include "http/field_names.hpp"
#include "httplib/http/enums.hpp"
#include "httplib/util/string_util.hpp"

#include <string_view>

namespace httplib::detail
{

    // ---- 头字段 ----

    /// ASCII 大小写不敏感比较，正是 HTTP 字段名语义。
    inline bool
    field_name_equals(std::string_view a, std::string_view b) noexcept
    {
        return util::iequals(a, b);
    }

    /// 线上字段名 -> field，按 HTTP 的大小写不敏感规则匹配；未知返回 unknown。
    inline field
    field_from_name(std::string_view name) noexcept
    {
        if (name.empty())
        {
            return field::unknown;
        }

#define HTTPLIB_FIELD_MATCH(N, V, S) \
    if (field_name_equals(name, S))  \
    {                                \
        return field::N;             \
    }
        HTTPLIB_FIELD_TABLE(HTTPLIB_FIELD_MATCH)
#undef HTTPLIB_FIELD_MATCH
        return field::unknown;
    }

} // namespace httplib::detail
