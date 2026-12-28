#include "enum_conv.hpp"
#include "http/message.h"
#include <catch2/catch_test_macros.hpp>
#include <set>
#include <string_view>

using namespace httplib;

// 枚举值、字段名和标准状态码来自 include/httplib/http/enums.hpp 的 X-macro；
// method_name_text / status_reason / string_to_method / field_name 都从同一份清单
// 展开，不再维护第二 / 第三份名单。覆盖性仍由本文件兜：名字表漏掉一个枚举值时，
// 该值会静默退回兜底 return。

namespace
{
#define HTTPLIB_COUNT_METHOD(N, V, S) +1
    constexpr unsigned kMethodCount = 0 HTTPLIB_METHOD_TABLE(HTTPLIB_COUNT_METHOD);
#undef HTTPLIB_COUNT_METHOD

#define HTTPLIB_COUNT_FIELD(N, V, S) +1
    constexpr unsigned kFieldCount = 0 HTTPLIB_FIELD_TABLE(HTTPLIB_COUNT_FIELD);
#undef HTTPLIB_COUNT_FIELD
} // namespace

TEST_CASE("enum_conv: method 名字表与 string_to_method 双向一致")
{
    std::set<std::string_view> names;

#define HTTPLIB_CHECK_METHOD(N, V, S)                                        \
    {                                                                        \
        auto const mine = httplib::method::N;                                \
        auto const name = httplib::http::method_name_text(mine);                    \
        CAPTURE(mine, name);                                                 \
        CHECK(name == std::string_view(S));                                  \
        CHECK(httplib::string_to_method(S) == mine);                         \
        if (mine != httplib::method::unknown)                                \
        {                                                                    \
            REQUIRE_FALSE(name.empty());                                     \
            CHECK(names.insert(name).second);                                \
        }                                                                    \
    }
    HTTPLIB_METHOD_TABLE(HTTPLIB_CHECK_METHOD)
#undef HTTPLIB_CHECK_METHOD

    CHECK(names.size() == kMethodCount - 1);
    CHECK(httplib::http::method_name_text(static_cast<httplib::method>(9999)).empty());
    CHECK(httplib::string_to_method("NO-SUCH-METHOD") == httplib::method::unknown);
}

TEST_CASE("enum_conv: field 与本库字段名字面值双向一致")
{
    std::set<std::string_view> names;

    for (unsigned i = 1; i < kFieldCount; ++i)
    {
        auto const mine = static_cast<httplib::field>(i);
        auto const name = httplib::http::field_name(mine);

        CAPTURE(i);
        REQUIRE_FALSE(name.empty());
        CHECK(names.insert(name).second);
        CHECK(detail::field_from_name(name) == mine);
    }

    CHECK(httplib::http::field_name(httplib::field::unknown).empty());
}

TEST_CASE("enum_conv: 字段名匹配大小写不敏感")
{
    CHECK(detail::field_from_name("content-type") == httplib::field::content_type);
    CHECK(detail::field_from_name("CONTENT-TYPE") == httplib::field::content_type);
    CHECK(detail::field_from_name("X-No-Such-Header") == httplib::field::unknown);
    CHECK(detail::field_from_name("") == httplib::field::unknown);
}

TEST_CASE("enum_conv: status 数值与标准原因短语一致")
{
#define HTTPLIB_CHECK_STATUS(N, V, S)                                        \
    {                                                                        \
        auto const mine = httplib::status::N;                                \
        auto const code = static_cast<unsigned>(mine);                       \
        CAPTURE(mine, code);                                                 \
        CHECK(code == static_cast<unsigned>(V));                             \
        if (code == 0)                                                       \
        {                                                                    \
            CHECK(httplib::http::status_reason(mine) == std::string_view("<unknown-status>")); \
        }                                                                    \
        else                                                                 \
        {                                                                    \
            CHECK(httplib::http::status_reason(mine) == std::string_view(S));       \
        }                                                                    \
    }
    HTTPLIB_STATUS_TABLE(HTTPLIB_CHECK_STATUS)
#undef HTTPLIB_CHECK_STATUS

    CHECK(httplib::http::status_reason(static_cast<httplib::status>(9999)) == std::string_view("<unknown-status>"));
}

TEST_CASE("enum_conv: 枚举外的数值退回 unknown")
{
    CHECK(httplib::http::field_name(static_cast<httplib::field>(9999)).empty());
    CHECK(detail::field_from_name("X-No-Such-Header") == httplib::field::unknown);
    CHECK(httplib::string_to_method("UNKNOWN") == httplib::method::unknown);
}
