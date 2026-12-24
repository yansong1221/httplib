#include "db/value/result_impl.hpp"
#include "httplib/dto/alias.hpp"
#include <catch2/catch_test_macros.hpp>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>

namespace db = httplib::db;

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
} // namespace alias_scope

TEST_CASE("dto(alias): db 作用域只认 dto::db 别名", "[dto][alias]")
{
    db::detail::resultset rs;
    rs.names = {"user_id", "display_name", "score"};
    rs.types = {db::column_type::int64, db::column_type::string, db::column_type::double_};
    rs.rows.push_back({db::field {int64_t {7}}, db::field {db::text {std::string("carol")}}, db::field {1.5}});
    db::result res = db::detail::make_result({std::move(rs)});

    auto u = res[0].to<alias_scope::user>();
    REQUIRE(u.id == 7);
    REQUIRE(u.name == "carol");      // 通用别名（all）在 db 作用域同样生效
    REQUIRE(u.score.has_value());    // 没有别名，回退成员名
    REQUIRE(*u.score == 1.5);
}
