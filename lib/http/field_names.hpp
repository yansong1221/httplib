#pragma once

// 「httplib::field -> 线上字段名」的纯字面值表：只依赖公共枚举头，不引入任何
// Beast/Boost 头，供服务端响应路径与消息模型使用。本头是 lib 私有头。

#include "httplib/http/enums.hpp"

#include <string_view>

namespace httplib::detail
{

    /// field -> 线上字段名；unknown 与枚举外值返回空。
    constexpr std::string_view
    field_name(field v) noexcept
    {
        switch (v)
        {
#define HTTPLIB_FIELD_CASE(N, V, S) \
    case field::N:                  \
        return S;
            HTTPLIB_FIELD_TABLE(HTTPLIB_FIELD_CASE)
#undef HTTPLIB_FIELD_CASE
        }
        return {};
    }

    static_assert(field_name(field::content_type) == "Content-Type");

} // namespace httplib::detail
