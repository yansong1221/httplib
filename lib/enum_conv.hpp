#pragma once

// 公共的 httplib::{method,status} 与 beast 的 http::{verb,status} 之间的转换入口，
// 以及 httplib::field 到线上字段名的字面值表。本头是 lib 私有头（include/httplib/
// 里不能出现 beast）。
//
// method/status 一律走全覆盖 constexpr switch，勿用 static_cast：两套枚举各自独立
// 声明，static_cast 在值失配时照样编译通过，而这两个枚举直接决定线上字节，错一位
// 就是协议破坏且只在运行时暴露。不写 default，末尾单独 return 兜底，枚举外的数值
// 退回 unknown 而不是 UB。
//
// 字段不走 Beast 的 http::field：它的集合在 1.89 / 1.90 / 1.92 之间发生过增删，
// 按枚举名映射会随 Boost 版本漂移。这里直接维护「本库 field -> 线上字段名」的
// 字面值表，头操作一律走 Beast 的 string_view 接口。
//
// ---- 名字表 ----
//
// 名字表来自公共头 httplib/enums.hpp 的 X-macro（HTTPLIB_METHOD_TABLE /
// HTTPLIB_STATUS_TABLE / HTTPLIB_FIELD_TABLE），本文件只展开 switch/case，
// 不再维护第二份清单。加枚举值只改 enums.hpp 一处。

#include "httplib/config.hpp"
#include "httplib/enums.hpp"

#include "beast_alias.hpp"

#include <boost/beast/core/string.hpp>
#include <string_view>

namespace httplib::enum_conv
{

    // ---- 方法 ----

    /// method -> http::verb
#define HTTPLIB_FWD(N, V) \
    case method::N:       \
        return http::verb::N;
    constexpr http::verb
    to_verb(method v) noexcept
    {
        switch (v)
        {
            HTTPLIB_METHOD_TABLE(HTTPLIB_FWD)
        }
        return http::verb::unknown;
    }
#undef HTTPLIB_FWD

    /// http::verb -> method
#define HTTPLIB_REV(N, V) \
    case http::verb::N:   \
        return method::N;
    constexpr method
    to_method(http::verb v) noexcept
    {
        switch (v)
        {
            HTTPLIB_METHOD_TABLE(HTTPLIB_REV)
        }
        return method::unknown;
    }
#undef HTTPLIB_REV

    // ---- 状态码 ----

    /// status -> http::status
#define HTTPLIB_FWD(N, V) \
    case status::N:       \
        return http::status::N;
    constexpr http::status
    to_status(status v) noexcept
    {
        switch (v)
        {
            HTTPLIB_STATUS_TABLE(HTTPLIB_FWD)
        }
        return http::status::unknown;
    }
#undef HTTPLIB_FWD

    /// http::status -> status
#define HTTPLIB_REV(N, V) \
    case http::status::N: \
        return status::N;
    constexpr status
    to_status(http::status v) noexcept
    {
        switch (v)
        {
            HTTPLIB_STATUS_TABLE(HTTPLIB_REV)
        }
        return status::unknown;
    }
#undef HTTPLIB_REV

    // ---- 头字段 ----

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

    namespace detail
    {
        /// Beast 的 iequals 只做低 ASCII 大小写折叠，正是 HTTP 字段名语义。
        inline bool
        field_name_equals(std::string_view a, std::string_view b) noexcept
        {
            return beast::iequals(beast::string_view(a.data(), a.size()), beast::string_view(b.data(), b.size()));
        }
    } // namespace detail

    /// 线上字段名 -> field，按 HTTP 的大小写不敏感规则匹配；未知返回 unknown。
    inline field
    field_from_name(std::string_view name) noexcept
    {
        if (name.empty())
        {
            return field::unknown;
        }

#define HTTPLIB_FIELD_MATCH(N, V, S)        \
    if (detail::field_name_equals(name, S)) \
    {                                       \
        return field::N;                    \
    }
        HTTPLIB_FIELD_TABLE(HTTPLIB_FIELD_MATCH)
#undef HTTPLIB_FIELD_MATCH
        return field::unknown;
    }

    // ---- 枚举外数值兜底 ----
    //
    // method / status 各方向的末尾 return 只能由枚举外的数值抵达（枚举内的值全部
    // 由表展开出 case），故这批断言锁的是兜底分支本身，不是逐值映射。
    static_assert(to_verb(static_cast<httplib::method>(9999)) == http::verb::unknown);
    static_assert(to_method(static_cast<http::verb>(9999)) == httplib::method::unknown);
    static_assert(to_status(static_cast<httplib::status>(9999)) == http::status::unknown);
    static_assert(to_status(static_cast<http::status>(9999)) == httplib::status::unknown);
    static_assert(field_name(field::content_type) == "Content-Type");
} // namespace httplib::enum_conv
