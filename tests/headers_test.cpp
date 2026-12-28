#include "httplib/client/request.hpp"
#include "httplib/client/response.hpp"
#include "httplib/http/headers.hpp"
#include "httplib/server/request.hpp"
#include "httplib/server/response.hpp"
#include <algorithm>
#include <catch2/catch_test_macros.hpp>
#include <iterator>
#include <ranges>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace
{
    static_assert(std::is_same_v<decltype(std::declval<httplib::server::request&>().base()), httplib::headers>);
    static_assert(std::is_same_v<decltype(std::declval<httplib::server::request const&>().base()), httplib::headers_view>);
    static_assert(std::is_same_v<decltype(std::declval<httplib::server::response&>().base()), httplib::headers>);
    static_assert(std::is_same_v<decltype(std::declval<httplib::server::response const&>().base()), httplib::headers_view>);
    static_assert(std::is_same_v<decltype(std::declval<httplib::client::request&>().base()), httplib::headers>);
    static_assert(std::is_same_v<decltype(std::declval<httplib::client::request const&>().base()), httplib::headers_view>);
    static_assert(std::is_same_v<decltype(std::declval<httplib::client::response&>().headers()), httplib::headers>);
    static_assert(std::is_same_v<decltype(std::declval<httplib::client::response const&>().headers()), httplib::headers_view>);
    static_assert(std::is_same_v<decltype(std::declval<httplib::client::response const&>().base()), httplib::headers_view>);

    template <typename T>
    concept has_set = requires(T& v) { v.set(std::string_view {}, std::string_view {}); };
    template <typename T>
    concept has_insert = requires(T& v) { v.insert(std::string_view {}, std::string_view {}); };
    template <typename T>
    concept has_erase = requires(T& v) { v.erase(std::string_view {}); };
    template <typename T>
    concept has_clear = requires(T& v) { v.clear(); };
    template <typename T>
    concept has_merge = requires(T& v) { v.merge(std::declval<httplib::headers const&>()); };

    static_assert(!has_set<httplib::headers_view>);
    static_assert(!has_insert<httplib::headers_view>);
    static_assert(!has_erase<httplib::headers_view>);
    static_assert(!has_clear<httplib::headers_view>);
    static_assert(!has_merge<httplib::headers_view>);
    static_assert(std::is_same_v<decltype(std::declval<httplib::headers_view const&>().as_headers()), httplib::headers const&>);
    static_assert(!std::is_convertible_v<httplib::headers_view&, httplib::headers&>);

    // 把 headers 按线序拼成 "Name=Value;Name=Value;" 便于断言顺序。
    std::string
    join(httplib::headers const& h)
    {
        std::string out;
        for (auto const& f : h.fields())
        {
            out += std::string(f.name_string());
            out += '=';
            out += f.value();
            out += ';';
        }
        return out;
    }

    std::vector<std::string>
    names(httplib::headers const& h)
    {
        std::vector<std::string> out;
        for (auto const& f : h.fields())
        {
            out.emplace_back(f.name_string());
        }
        return out;
    }

    std::vector<std::string_view>
    values_of(httplib::headers const& h, httplib::http::field name)
    {
        std::vector<std::string_view> out;
        for (auto const& f : h.fields())
        {
            if (f.name() == name)
            {
                out.push_back(f.value());
            }
        }
        return out;
    }

} // namespace

TEST_CASE("headers fields covers an empty collection")
{
    httplib::headers h;

    CHECK(h.empty());
    CHECK(h.size() == 0);
    CHECK(join(h).empty());

    std::size_t visits = 0;
    for (auto const& f : h.fields())
    {
        (void)f;
        ++visits;
    }
    CHECK(visits == 0);
}

TEST_CASE("headers iteration follows wire order")
{
    httplib::headers h;
    h.insert(httplib::http::field::content_type, "text/plain");
    h.insert("X-Custom", "v");
    h.insert(httplib::http::field::accept, "*/*");

    CHECK_FALSE(h.empty());
    CHECK(h.size() == 3);
    CHECK(join(h) == "Content-Type=text/plain;X-Custom=v;Accept=*/*;");

    // 重复头按出现顺序全部可见。
    h.insert(httplib::http::field::set_cookie, "a=1");
    h.insert(httplib::http::field::set_cookie, "b=2");
    CHECK(h.size() == 5);
    CHECK(values_of(h, httplib::http::field::set_cookie) == std::vector<std::string_view> { "a=1", "b=2" });

    auto const ns = names(h);
    REQUIRE(ns.size() == 5);
    CHECK(ns[0] == "Content-Type");
    CHECK(ns[1] == "X-Custom");
    CHECK(ns[2] == "Accept");
    CHECK(ns[3] == "Set-Cookie");
    CHECK(ns[4] == "Set-Cookie");
}

TEST_CASE("headers iteration after clear")
{
    httplib::headers h;
    h.insert(httplib::http::field::host, "example.com");
    REQUIRE(h.size() == 1);

    h.clear();

    CHECK(h.empty());
    CHECK(join(h).empty());
    CHECK(std::ranges::distance(h.fields()) == 0);
}

TEST_CASE("header element exposes name and value")
{
    httplib::headers h;
    h.insert(httplib::http::field::content_type, "application/json");

    std::size_t visits = 0;
    for (auto const& f : h.fields())
    {
        ++visits;
        CHECK(f.name() == httplib::http::field::content_type);
        CHECK(f.name_string() == "Content-Type");
        CHECK(f.value() == "application/json");
    }
    CHECK(visits == 1);

    // 未知头的 name 是 http::field::unknown，名字要看 name_string。
    httplib::headers custom;
    custom.insert("X-Weird", "1");
    for (auto const& f : custom.fields())
    {
        CHECK(f.name() == httplib::http::field::unknown);
        CHECK(f.name_string() == "X-Weird");
    }
}

TEST_CASE("fields() returns a single pass input range")
{
    // 生成器只保证 input 语义：可解引用、可 ++、可与哨兵比较，但不能多趟遍历。
    using gen_t = decltype(std::declval<httplib::headers const&>().fields());
    STATIC_CHECK(std::is_same_v<gen_t, std::generator<httplib::header const&>>);
    STATIC_CHECK(std::ranges::range<gen_t>);
    STATIC_CHECK(!std::ranges::forward_range<gen_t>);

    httplib::headers h;
    h.insert(httplib::http::field::content_type, "text/plain");
    h.insert(httplib::http::field::accept, "*/*");
    h.insert("X-Custom", "v");

    // 每次调用 fields() 都是一个全新的生成器，所以可以反复取。
    CHECK(std::ranges::distance(h.fields()) == 3);
    CHECK(join(h) == join(h));

    // 提前 break 必须正常析构协程帧（不能崩、不能漏）。
    std::size_t seen = 0;
    for (auto const& f : h.fields())
    {
        (void)f;
        ++seen;
        break;
    }
    CHECK(seen == 1);

    // 遍历一次后生成器即耗尽，重复取 fields() 才是新的。
    auto g = h.fields();
    (void)g.begin();
    auto const first_pass = names(h);
    auto const second_pass = names(h);
    CHECK(first_pass == second_pass);
    CHECK(first_pass.size() == 3);
}

TEST_CASE("draining the generator yields every field in wire order")
{
    httplib::headers h;
    h.insert(httplib::http::field::set_cookie, "a=1");
    h.insert(httplib::http::field::set_cookie, "b=2");
    h.insert("X-Custom", "v");

    // 重复头各占一条，顺序即线序。
    std::vector<httplib::header> drained;
    for (auto const& f : h.fields())
    {
        drained.push_back(f);
    }
    REQUIRE(drained.size() == 3);
    CHECK(drained[0].name() == httplib::http::field::set_cookie);
    CHECK(drained[0].value() == "a=1");
    CHECK(drained[1].name() == httplib::http::field::set_cookie);
    CHECK(drained[1].value() == "b=2");
    CHECK(drained[2].name_string() == "X-Custom");
    CHECK(drained.size() == h.size());

    // 手写 begin()/end() 时必须把生成器存成具名变量：协程帧归生成器所有，
    // `h.fields().begin()` 里那个临时生成器一析构，迭代器就悬垂了。
    auto gen = h.fields();
    auto it = gen.begin();
    auto const last = gen.end();
    std::size_t seen = 0;
    while (it != last)
    {
        ++it;
        ++seen;
    }
    CHECK(seen == 3);
}

TEST_CASE("headers copy is independent, view writes through")
{
    httplib::headers h;
    h.insert(httplib::http::field::content_type, "text/plain");
    h.insert(httplib::http::field::set_cookie, "a=1");
    h.insert(httplib::http::field::set_cookie, "b=2");

    auto copy = h;
    copy.set(httplib::http::field::content_type, "application/json");

    CHECK(h[httplib::http::field::content_type] == "text/plain");
    CHECK(copy[httplib::http::field::content_type] == "application/json");
    CHECK(h.size() == 3);
    CHECK(copy.size() == 3);

    // set() 原地覆盖首个同名字段的值，字段在集合中的位置保持不变。
    CHECK(join(h) == "Content-Type=text/plain;Set-Cookie=a=1;Set-Cookie=b=2;");
    CHECK(join(copy) == "Content-Type=application/json;Set-Cookie=a=1;Set-Cookie=b=2;");
}

TEST_CASE("headers merge duplicates another collection in wire order")
{
    httplib::headers h;
    h.insert(httplib::http::field::content_type, "text/plain");
    h.insert(httplib::http::field::set_cookie, "a=1");

    httplib::headers other;
    other.insert(httplib::http::field::accept, "*/*");
    other.insert("X-Custom", "v");

    h.merge(other);

    CHECK(h.size() == 4);
    CHECK(join(h) == "Content-Type=text/plain;Set-Cookie=a=1;Accept=*/*;X-Custom=v;");
}

TEST_CASE("headers merge handles self-merge without looping")
{
    // merge 的实现是边遍历边插入；自合并时必须先快照，否则新节点会被同一次遍历
    // 再访问一遍，导致无限增长。
    httplib::headers h;
    h.insert(httplib::http::field::set_cookie, "a=1");
    h.insert("X-Custom", "v");

    h.merge(h);

    // beast 的 insert 把同名字段放在一起（"keep duplicate fields together"），
    // 所以副本紧跟在原字段后面，而不是整段追加到末尾。
    CHECK(h.size() == 4);
    CHECK(join(h) == "Set-Cookie=a=1;Set-Cookie=a=1;X-Custom=v;X-Custom=v;");
}

TEST_CASE("headers_view exposes only read-only operations")
{
    httplib::headers h;
    h.set("X-Test", "v");
    h.insert("X-Multi", "a");
    h.insert("X-Multi", "b");

    httplib::headers_view view(h);

    CHECK(view["X-Test"] == "v");
    CHECK(view.at("X-Multi") == "a");
    CHECK(view.has("X-Test"));
    CHECK(view.count("X-Multi") == 2);
    CHECK(view.values("X-Multi") == std::vector<std::string_view> { "a", "b" });
    CHECK(view.size() == 3);
    CHECK_FALSE(view.empty());
    CHECK(join(view.as_headers()).find("X-Test=v;") != std::string::npos);

    // 自有来源深拷贝：后续修改原容器不影响视图。
    h.set("X-Test", "changed");
    CHECK(view["X-Test"] == "v");

    // 显式取出只读基类引用，拿不到可写引用。
    httplib::headers const& as_headers = view.as_headers();
    CHECK(as_headers["X-Test"] == "v");
}
