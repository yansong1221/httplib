#include "httplib/db/error.hpp"
#include "httplib/db/value/into.hpp"
#include "httplib/db/value/result.hpp"
#include <boost/describe/class.hpp>
#include <boost/json/value_to.hpp>
#include <array>
#include <catch2/catch_test_macros.hpp>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace db = httplib::db;

namespace
{
    struct dto_user
    {
        int64_t id = 0;
        std::string name;
        std::optional<double> score;
    };
    BOOST_DESCRIBE_STRUCT(dto_user, (), (id, name, score))

    /// 普通（非 optional）成员：NULL 时保留默认值。
    struct dto_plain
    {
        int64_t id = 0;
        double score = -1.0;
    };
    BOOST_DESCRIBE_STRUCT(dto_plain, (), (id, score))

    /// 成员名与列名不一致，用于验证显式映射仍然可用。
    struct dto_renamed
    {
        int64_t id = 0;
        std::string title;
    };
    BOOST_DESCRIBE_STRUCT(dto_renamed, (), (id, title))

    /// 成员在结果集中没有对应列。
    struct dto_missing
    {
        int64_t id = 0;
        std::string absent;
    };
    BOOST_DESCRIBE_STRUCT(dto_missing, (), (id, absent))

    /// 造一张 id/name/score 的结果集：第 2 行的 score 为 NULL。
    db::result
    make_users()
    {
        db::result::resultset rs;
        rs.names = {"id", "name", "score"};
        rs.types = {db::column_type::int64, db::column_type::string, db::column_type::double_};
        rs.rows.push_back({db::field {int64_t {1}}, db::field {db::text {std::string("alice")}}, db::field {9.5}});
        rs.rows.push_back({db::field {int64_t {2}}, db::field {db::text {std::string("bob")}}, db::field {std::monostate {}}});
        return db::result {std::vector<db::result::resultset> {std::move(rs)}};
    }

    /// 覆盖多种成员类型，验证 read_member 按成员类型分派 get<T>。
    struct dto_types
    {
        int64_t i = 0;
        uint64_t u = 0;
        double d = 0.0;
        bool b = false;
        std::string s;
        std::optional<std::string> os;
    };
    BOOST_DESCRIBE_STRUCT(dto_types, (), (i, u, d, b, s, os))

    /// 继承：dto_derived 复用 dto_base 的 id / name。
    struct dto_base
    {
        int64_t id = 0;
        std::string name;
    };
    BOOST_DESCRIBE_STRUCT(dto_base, (), (id, name))

    struct dto_derived : dto_base
    {
        double score = 0.0;
    };
    BOOST_DESCRIBE_STRUCT(dto_derived, (dto_base), (score))
} // namespace

TEST_CASE("db(dto): row::to<T>() 按成员名读整行", "[db][dto]")
{
    auto res = make_users();

    auto u = res[0].to<dto_user>();
    REQUIRE(u.id == 1);
    REQUIRE(u.name == "alice");
    REQUIRE(u.score.has_value());
    REQUIRE(*u.score == 9.5);

    auto u2 = res[1].to<dto_user>();
    REQUIRE(u2.id == 2);
    REQUIRE(u2.name == "bob");
    REQUIRE_FALSE(u2.score.has_value());
}

TEST_CASE("db(dto): 普通成员遇 NULL 保留默认值", "[db][dto]")
{
    auto res = make_users();
    auto p = res[1].to<dto_plain>();
    REQUIRE(p.id == 2);
    REQUIRE(p.score == -1.0);
}

TEST_CASE("db(dto): into(optional/vector/裸对象) 免映射读取", "[db][dto]")
{
    auto res = make_users();

    std::optional<dto_user> one;
    db::detail::apply_extractors(res, db::into(one));
    REQUIRE(one.has_value());
    REQUIRE(one->name == "alice");

    std::vector<dto_user> all;
    db::detail::apply_extractors(res, db::into(all));
    REQUIRE(all.size() == 2);
    REQUIRE(all[0].name == "alice");
    REQUIRE(all[1].name == "bob");

    dto_user single;
    db::detail::apply_extractors(res, db::into(single));
    REQUIRE(single.id == 1);
}

TEST_CASE("db(dto): 成员名无对应列报 column_not_found", "[db][dto]")
{
    auto res = make_users();
    try
    {
        (void)res[0].to<dto_missing>();
        FAIL("缺少列应抛异常");
    }
    catch (db::db_exception const& e)
    {
        REQUIRE(e.code() == db::make_error_code(db::error::column_not_found));
    }
}

TEST_CASE("db(dto): 显式 columns 映射仍可覆盖成员名", "[db][dto]")
{
    auto res = make_users();

    auto one = res[0].to<dto_renamed>(db::columns(db::column<&dto_renamed::id>("id"),
                                                 db::column<&dto_renamed::title>("name")));
    REQUIRE(one.id == 1);
    REQUIRE(one.title == "alice");

    std::vector<dto_renamed> all;
    db::detail::apply_extractors(res, db::into(all, db::columns(db::column<&dto_renamed::id>("id"),
                                                               db::column<&dto_renamed::title>("name"))));
    REQUIRE(all.size() == 2);
    REQUIRE(all[1].title == "bob");
}

TEST_CASE("db(dto): 多种成员类型按名读取", "[db][dto]")
{
    db::result::resultset rs;
    rs.names = {"i", "u", "d", "b", "s", "os"};
    rs.types = {db::column_type::int64,  db::column_type::uint64, db::column_type::double_,
                db::column_type::int64,  db::column_type::string, db::column_type::string};
    rs.rows.push_back({db::field {int64_t {-5}},
                       db::field {uint64_t {7}},
                       db::field {2.5},
                       db::field {int64_t {1}},
                       db::field {db::text {std::string("hi")}},
                       db::field {std::monostate {}}});
    db::result res {std::vector<db::result::resultset> {std::move(rs)}};

    auto t = res[0].to<dto_types>();
    REQUIRE(t.i == -5);
    REQUIRE(t.u == 7);
    REQUIRE(t.d == 2.5);
    REQUIRE(t.b);
    REQUIRE(t.s == "hi");
    REQUIRE_FALSE(t.os.has_value());
}

TEST_CASE("db(dto): 空结果清空 vector 已有数据", "[db][dto]")
{
    // 真实的 SELECT 空结果：列元数据在，零行。
    db::result::resultset rs;
    rs.names = {"id", "name", "score"};
    rs.types = {db::column_type::int64, db::column_type::string, db::column_type::double_};
    db::result empty {std::vector<db::result::resultset> {std::move(rs)}};

    std::vector<dto_user> all {dto_user {}};
    db::detail::apply_extractors(empty, db::into(all));
    REQUIRE(all.empty());
}

TEST_CASE("db(dto): JSON 列经 Boost.JSON 转结构体", "[db][dto]")
{
    db::result::resultset rs;
    rs.names = {"data"};
    rs.types = {db::column_type::string};
    rs.rows.push_back({db::field {db::text {std::string(R"({"id":7,"name":"carol","score":1.5})")}}});
    db::result res {std::vector<db::result::resultset> {std::move(rs)}};

    // 取成 boost::json::value 后交给 Boost.JSON 的 value_to
    auto jv = res[0].get<boost::json::value>("data");
    REQUIRE(jv.has_value());

    auto u = boost::json::value_to<dto_user>(*jv);
    REQUIRE(u.id == 7);
    REQUIRE(u.name == "carol");
    REQUIRE(u.score.has_value());
    REQUIRE(*u.score == 1.5);
}

TEST_CASE("db(dto): into(vector) 缺列抛 column_not_found", "[db][dto]")
{
    auto res = make_users();
    std::vector<dto_missing> v;
    try
    {
        db::detail::apply_extractors(res, db::into(v));
        FAIL("缺少列应抛异常");
    }
    catch (db::db_exception const& e)
    {
        REQUIRE(e.code() == db::make_error_code(db::error::column_not_found));
    }
}

TEST_CASE("db(dto): 继承的公有成员也纳入映射", "[db][dto]")
{
    db::result::resultset rs;
    rs.names = {"id", "name", "score"};
    rs.types = {db::column_type::int64, db::column_type::string, db::column_type::double_};
    rs.rows.push_back({db::field {int64_t {5}}, db::field {db::text {std::string("eve")}}, db::field {3.5}});
    db::result res {std::vector<db::result::resultset> {std::move(rs)}};

    auto d = res[0].to<dto_derived>();
    REQUIRE(d.id == 5);
    REQUIRE(d.name == "eve");
    REQUIRE(d.score == 3.5);

    std::vector<dto_derived> all;
    db::detail::apply_extractors(res, db::into(all));
    REQUIRE(all.size() == 1);
    REQUIRE(all[0].name == "eve");
}

TEST_CASE("db(dto): std::array 固定长度读取", "[db][dto]")
{
    auto res = make_users(); // 2 行

    std::array<dto_user, 3> arr {};
    db::detail::apply_extractors(res, db::into(arr));
    REQUIRE(arr[0].name == "alice");
    REQUIRE(arr[1].name == "bob");
    REQUIRE(arr[2].id == 0); // 未填充，保持默认
}

TEST_CASE("db(dto): std::array 行数超出报 too_many_rows", "[db][dto]")
{
    auto res = make_users(); // 2 行

    std::array<dto_user, 1> arr {};
    try
    {
        db::detail::apply_extractors(res, db::into(arr));
        FAIL("行数超过容量应抛异常");
    }
    catch (db::db_exception const& e)
    {
        REQUIRE(e.code() == db::make_error_code(db::error::too_many_rows));
    }
}

TEST_CASE("db(dto): C 数组固定长度读取", "[db][dto]")
{
    auto res = make_users(); // 2 行

    dto_user arr[2] {};
    db::detail::apply_extractors(res, db::into(arr));
    REQUIRE(arr[0].name == "alice");
    REQUIRE(arr[1].name == "bob");
}

TEST_CASE("db(dto): 空结果时 optional<DTO> 保持原值", "[db][dto]")
{
    db::result::resultset rs;
    rs.names = {"id", "name", "score"};
    rs.types = {db::column_type::int64, db::column_type::string, db::column_type::double_};
    db::result empty {std::vector<db::result::resultset> {std::move(rs)}};

    std::optional<dto_user> one;
    one.emplace();
    one->name = "keep";
    db::detail::apply_extractors(empty, db::into(one));
    REQUIRE(one.has_value());
    REQUIRE(one->name == "keep");
}
