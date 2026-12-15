#include "httplib/db/error.hpp"
#include "httplib/db/value/result.hpp"
#include "httplib/dto/alias.hpp"
#include "httplib/json.hpp"
#include "httplib/query.hpp"
#include <catch2/catch_test_macros.hpp>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace db = httplib::db;

/// 同一个成员按作用域各绑一个名字：数据库列 `user_id`、JSON 字段 `userId`、
/// query key `uid`。`name` 只写通用别名（三个场景共用），`score` 没有别名（用成员名）。
namespace alias_scope
{
    struct user
    {
        int64_t id = 0;
        std::string name;
        std::optional<double> score;
    };
    HTTPLIB_DTO(user, (), (id, name, score))
    HTTPLIB_DTO_ALIAS(user, id, "user_id", httplib::dto::db)
    HTTPLIB_DTO_ALIAS(user, id, "userId", httplib::dto::json)
    HTTPLIB_DTO_ALIAS(user, id, "uid", httplib::dto::query)
    HTTPLIB_DTO_ALIAS(user, name, "display_name")

    /// 只在 JSON 作用域制造重名：`a` 的 JSON 别名撞上 `b` 的成员名。
    struct clash
    {
        int64_t a = 0;
        int64_t b = 0;
    };
    HTTPLIB_DTO(clash, (), (a, b))
    HTTPLIB_DTO_ALIAS(clash, a, "b", httplib::dto::json)
} // namespace alias_scope

TEST_CASE("dto(alias): db 作用域只认 dto::db 别名", "[dto][alias]")
{
    db::result::resultset rs;
    rs.names = {"user_id", "display_name", "score"};
    rs.types = {db::column_type::int64, db::column_type::string, db::column_type::double_};
    rs.rows.push_back({db::field {int64_t {7}}, db::field {db::text {std::string("carol")}}, db::field {1.5}});
    db::result res {std::vector<db::result::resultset> {std::move(rs)}};

    auto u = res[0].to<alias_scope::user>();
    REQUIRE(u.id == 7);
    REQUIRE(u.name == "carol");      // 通用别名（all）在 db 作用域同样生效
    REQUIRE(u.score.has_value());    // 没有别名，回退成员名
    REQUIRE(*u.score == 1.5);
}

TEST_CASE("dto(alias): json 作用域只认 dto::json 别名", "[dto][alias]")
{
    alias_scope::user u {11, "dave", 2.5};

    auto jv = httplib::json::value_from(u);
    auto const& o = jv.as_object();
    REQUIRE(o.count("userId") == 1);
    REQUIRE(o.count("display_name") == 1);
    REQUIRE(o.count("score") == 1);
    REQUIRE(o.count("id") == 0);
    REQUIRE(o.count("user_id") == 0); // db 作用域的别名不会漏进 JSON
    REQUIRE(o.count("uid") == 0);

    auto back = httplib::json::value_to<alias_scope::user>(jv);
    REQUIRE(back.id == 11);
    REQUIRE(back.name == "dave");
    REQUIRE(back.score.has_value());
    REQUIRE(*back.score == 2.5);
}

TEST_CASE("dto(alias): query 作用域只认 dto::query 别名", "[dto][alias]")
{
    httplib::query::params params;
    REQUIRE(params.decode("uid=13&display_name=eve&score=3.5"));

    auto q = httplib::query::from<alias_scope::user>(params);
    REQUIRE(q.id == 13);
    REQUIRE(q.name == "eve");
    REQUIRE(q.score.has_value());
    REQUIRE(*q.score == 3.5);

    auto encoded = httplib::query::to(q);
    REQUIRE(encoded.has("uid"));
    REQUIRE(encoded.has("display_name"));
    REQUIRE_FALSE(encoded.has("id"));
    REQUIRE_FALSE(encoded.has("user_id"));
    REQUIRE_FALSE(encoded.has("userId"));
}

TEST_CASE("dto(alias): 重名检查按作用域分开", "[dto][alias]")
{
    using namespace httplib;

    // 三套别名互不冲突，各自的作用域判定都通过。
    static_assert(dto::names_unique_v<alias_scope::user, dto::alias_scope::db>);
    static_assert(dto::names_unique_v<alias_scope::user, dto::alias_scope::json>);
    static_assert(dto::names_unique_v<alias_scope::user, dto::alias_scope::query>);
    static_assert(dto::names_unique_v<alias_scope::user, dto::alias_scope::all>);

    // clash 只在 json 作用域重名：其它作用域看不到那条别名。
    static_assert(!dto::names_unique_v<alias_scope::clash, dto::alias_scope::json>);
    static_assert(dto::names_unique_v<alias_scope::clash, dto::alias_scope::db>);
    static_assert(dto::names_unique_v<alias_scope::clash, dto::alias_scope::query>);
    static_assert(dto::names_unique_v<alias_scope::clash, dto::alias_scope::all>);

    SUCCEED("编译期检查通过");
}
