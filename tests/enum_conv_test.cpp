#include "httplib/http/enums.hpp"
#include <catch2/catch_test_macros.hpp>
#include <set>
#include <string_view>

using namespace httplib;

// 枚举值、字段名和标准状态码来自 include/httplib/http/enums.hpp 的 X-macro；
// method_from_name / method_name / field_from_name / field_name / status_reason
// 都从同一份清单展开或查表，不再维护第二份名单。覆盖性仍由本文件兜：名字表漏掉一个枚举值时，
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

TEST_CASE("enum_conv: method 名字表与 method_from_name / method_name 双向一致")
{
    std::set<std::string_view> names;

#define HTTPLIB_CHECK_METHOD(N, V, S)                       \
    {                                                       \
        auto const mine = httplib::http::method::N;         \
        auto const name = httplib::http::method_name(mine); \
        CAPTURE(mine, name);                                \
        CHECK(name == std::string_view(S));                 \
        CHECK(httplib::http::method_from_name(S) == mine);  \
        if (mine != httplib::http::method::unknown)         \
        {                                                   \
            REQUIRE_FALSE(name.empty());                    \
            CHECK(names.insert(name).second);               \
        }                                                   \
    }
    HTTPLIB_METHOD_TABLE(HTTPLIB_CHECK_METHOD)
#undef HTTPLIB_CHECK_METHOD

    CHECK(names.size() == kMethodCount - 1);
    CHECK(httplib::http::method_name(static_cast<httplib::http::method>(9999)).empty());
    CHECK(httplib::http::method_from_name("NO-SUCH-METHOD") == httplib::http::method::unknown);
}

TEST_CASE("enum_conv: field 与本库字段名字面值双向一致")
{
    std::set<std::string_view> names;

    for (unsigned i = 1; i < kFieldCount; ++i)
    {
        auto const mine = static_cast<httplib::http::field>(i);
        auto const name = httplib::http::field_name(mine);

        CAPTURE(i);
        REQUIRE_FALSE(name.empty());
        CHECK(names.insert(name).second);
        CHECK(httplib::http::field_from_name(name) == mine);
    }

    CHECK(httplib::http::field_name(httplib::http::field::unknown).empty());
}

TEST_CASE("enum_conv: 字段名匹配大小写不敏感")
{
    CHECK(httplib::http::field_from_name("content-type") == httplib::http::field::content_type);
    CHECK(httplib::http::field_from_name("CONTENT-TYPE") == httplib::http::field::content_type);
    CHECK(httplib::http::field_from_name("X-No-Such-Header") == httplib::http::field::unknown);
    CHECK(httplib::http::field_from_name("") == httplib::http::field::unknown);
}

TEST_CASE("enum_conv: status 数值与标准原因短语一致")
{
#define HTTPLIB_CHECK_STATUS(N, V, S)                                                          \
    {                                                                                          \
        auto const mine = httplib::http::status::N;                                            \
        auto const code = static_cast<unsigned>(mine);                                         \
        CAPTURE(mine, code);                                                                   \
        CHECK(code == static_cast<unsigned>(V));                                               \
        if (code == 0)                                                                         \
        {                                                                                      \
            CHECK(httplib::http::status_reason(mine) == std::string_view("<unknown-status>")); \
        }                                                                                      \
        else                                                                                   \
        {                                                                                      \
            CHECK(httplib::http::status_reason(mine) == std::string_view(S));                  \
        }                                                                                      \
    }
    HTTPLIB_STATUS_TABLE(HTTPLIB_CHECK_STATUS)
#undef HTTPLIB_CHECK_STATUS

    CHECK(httplib::http::status_reason(static_cast<httplib::http::status>(9999))
          == std::string_view("<unknown-status>"));
}

TEST_CASE("enum_conv: 枚举外的数值退回 unknown")
{
    CHECK(httplib::http::field_name(static_cast<httplib::http::field>(9999)).empty());
    CHECK(httplib::http::field_from_name("X-No-Such-Header") == httplib::http::field::unknown);
    CHECK(httplib::http::method_from_name("UNKNOWN") == httplib::http::method::unknown);
}
