#include "enum_conv.hpp"
#include <catch2/catch_test_macros.hpp>
#include <set>
#include <string_view>

// 名字表在 httplib::enum_conv，Beast 侧类型经 httplib::http 暴露；测试用例统一写
// enum_conv:: / http::，靠这一行引入，不必逐处写全限定名。
using namespace httplib;

// 枚举值、字段名和标准状态码来自 include/httplib/http/enums.hpp 的 X-macro；
// lib/enum_conv.hpp 与本文件都从同一份清单展开，不再维护第二 / 第三份名单。
// 覆盖性仍由本文件兜：名字表漏掉一个枚举值时，该值会静默退回兜底 return。

namespace
{
#define HTTPLIB_COUNT_METHOD(N, V) +1
    constexpr unsigned kMethodCount = 0 HTTPLIB_METHOD_TABLE(HTTPLIB_COUNT_METHOD);
#undef HTTPLIB_COUNT_METHOD

#define HTTPLIB_COUNT_FIELD(N, V, S) +1
    constexpr unsigned kFieldCount = 0 HTTPLIB_FIELD_TABLE(HTTPLIB_COUNT_FIELD);
#undef HTTPLIB_COUNT_FIELD

#define HTTPLIB_STATUS_CODE(N, V) V,
    constexpr unsigned kStatusCodes[] = { HTTPLIB_STATUS_TABLE(HTTPLIB_STATUS_CODE) };
#undef HTTPLIB_STATUS_CODE

    // 逐值检查一个方向的全覆盖 + 往返一致。fwd / rev 用 lambda 传入而非函数指针：
    // to_status 是重载集，模板无法从重载集推导。
    template <typename Mine, typename Theirs, typename Fwd, typename Rev>
    void
    check_pair(unsigned count, Fwd fwd, Rev rev)
    {
        for (unsigned i = 0; i < count; ++i)
        {
            auto const mine = static_cast<Mine>(i);
            auto const theirs = fwd(mine);

            CAPTURE(i);
            // 0 是 unknown，自映射到 unknown 是对的；其余值若也落到 unknown，说明
            // 名字表漏了这一行。
            if (i != 0)
            {
                CHECK(theirs != Theirs::unknown);
            }
            CHECK(rev(theirs) == mine);
        }
    }
} // namespace

TEST_CASE("enum_conv: method 与 http::verb 双向全覆盖")
{
    check_pair<httplib::method, http::verb>(
        kMethodCount,
        [](httplib::method v) { return enum_conv::to_verb(v); },
        [](http::verb v) { return enum_conv::to_method(v); });
}

TEST_CASE("enum_conv: field 与本库字段名字面值双向一致")
{
    std::set<std::string_view> names;

    for (unsigned i = 1; i < kFieldCount; ++i)
    {
        auto const mine = static_cast<httplib::field>(i);
        auto const name = enum_conv::field_name(mine);

        CAPTURE(i);
        REQUIRE_FALSE(name.empty());
        CHECK(names.insert(name).second);
        CHECK(enum_conv::field_from_name(name) == mine);
    }

    CHECK(enum_conv::field_name(httplib::field::unknown).empty());
}

TEST_CASE("enum_conv: 字段名匹配大小写不敏感")
{
    CHECK(enum_conv::field_from_name("content-type") == httplib::field::content_type);
    CHECK(enum_conv::field_from_name("CONTENT-TYPE") == httplib::field::content_type);
    CHECK(enum_conv::field_from_name("X-No-Such-Header") == httplib::field::unknown);
    CHECK(enum_conv::field_from_name("") == httplib::field::unknown);
}

TEST_CASE("enum_conv: status 与 http::status 双向全覆盖，且数值是标准 HTTP 码")
{
    for (auto const code : kStatusCodes)
    {
        auto const mine = static_cast<httplib::status>(code);
        auto const theirs = enum_conv::to_status(mine);

        CAPTURE(code);
        if (code != 0)
        {
            CHECK(theirs != http::status::unknown);
        }
        CHECK(enum_conv::to_status(theirs) == mine);
    }
}

TEST_CASE("enum_conv: 枚举外的数值退回 unknown")
{
    // 与 enum_conv.hpp 里的 static_assert 同一件事，从调用方角度再验一次，确认
    // 兜底 return 没被改成 UB。
    CHECK(enum_conv::to_verb(static_cast<httplib::method>(9999)) == http::verb::unknown);
    CHECK(enum_conv::to_method(static_cast<http::verb>(9999)) == httplib::method::unknown);
    CHECK(enum_conv::to_status(static_cast<httplib::status>(9999)) == http::status::unknown);
    CHECK(enum_conv::to_status(static_cast<http::status>(9999)) == httplib::status::unknown);
    CHECK(enum_conv::field_name(static_cast<httplib::field>(9999)).empty());
    CHECK(enum_conv::field_from_name("X-No-Such-Header") == httplib::field::unknown);
}
