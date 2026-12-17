#include "httplib/db/error.hpp"
#include "httplib/db/value/into.hpp"
#include "httplib/db/value/result.hpp"
#include "httplib/json.hpp"
#include <boost/describe/class.hpp>
#include <boost/json/value_to.hpp>
#include <array>
#include <catch2/catch_test_macros.hpp>
#include <cstdint>
#include <optional>
#include <stdexcept>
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
    // 故意用「描述 + 登记分开写」的形式，覆盖 HTTPLIB_DTO_REGISTER 的用法。
    HTTPLIB_DTO_REGISTER(dto_user)

    /// 普通（非 optional）成员：NULL 时保留默认值。
    struct dto_plain
    {
        int64_t id = 0;
        double score = -1.0;
    };
    HTTPLIB_DTO(dto_plain, (), (id, score))

    /// 成员名与列名不一致，用于验证显式映射仍然可用。
    struct dto_renamed
    {
        int64_t id = 0;
        std::string title;
    };
    HTTPLIB_DTO(dto_renamed, (), (id, title))

    /// 成员在结果集中没有对应列。
    struct dto_missing
    {
        int64_t id = 0;
        std::string absent;
    };
    HTTPLIB_DTO(dto_missing, (), (id, absent))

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
    HTTPLIB_DTO(dto_types, (), (i, u, d, b, s, os))

    enum class dto_role : uint8_t
    {
        guest = 0,
        admin = 1
    };
    HTTPLIB_ENUM(dto_role, guest, admin)
    HTTPLIB_ENUM_ALIAS(dto_role, guest, "G")
    HTTPLIB_ENUM_ALIAS(dto_role, admin, "A")

    enum class dto_level : int16_t
    {
        low = -2,
        high = 3
    };
    HTTPLIB_ENUM(dto_level, low, high)

    /// 枚举成员按枚举名文本读取，包含 optional 形式。
    struct dto_enum_row
    {
        dto_role role = dto_role::guest;
        dto_level level = dto_level::low;
        std::optional<dto_role> backup;
    };
    HTTPLIB_DTO(dto_enum_row, (), (role, level, backup))

    enum class dto_num_u : uint8_t
    {
        zero = 0,
        two = 2
    };
    HTTPLIB_ENUM(dto_num_u, zero, two)
    HTTPLIB_ENUM_NUMERIC(dto_num_u, httplib::dto::db)

    enum class dto_num_s : int16_t
    {
        neg = -3,
        pos = 4
    };
    HTTPLIB_ENUM(dto_num_s, neg, pos)
    HTTPLIB_ENUM_NUMERIC(dto_num_s, httplib::dto::db)

    /// 数字模式枚举按底层整数读取。
    struct dto_enum_numeric_row
    {
        dto_num_u u = dto_num_u::zero;
        dto_num_s s = dto_num_s::neg;
        std::optional<dto_num_u> opt;
    };
    HTTPLIB_DTO(dto_enum_numeric_row, (), (u, s, opt))

    /// 省略作用域的 HTTPLIB_ENUM_NUMERIC：三个适配器都按数字模式。
    enum class dto_num_all : int32_t
    {
        neg = -1,
        pos = 5
    };
    HTTPLIB_ENUM(dto_num_all, neg, pos)
    HTTPLIB_ENUM_NUMERIC(dto_num_all)

    /// 继承：dto_derived 复用 dto_base 的 id / name。
    struct dto_base
    {
        int64_t id = 0;
        std::string name;
    };
    HTTPLIB_DTO(dto_base, (), (id, name))

    struct dto_derived : dto_base
    {
        double score = 0.0;
    };
    HTTPLIB_DTO(dto_derived, (dto_base), (score))
} // namespace

// 列名别名：HTTPLIB_DTO_ALIAS 与 HTTPLIB_DTO 一样，写在类型所在命名空间里。
namespace dto_alias
{
    struct user
    {
        int64_t id = 0;
        std::string name;
        std::optional<double> score;
    };
    HTTPLIB_DTO(user, (), (id, name, score))
    HTTPLIB_DTO_ALIAS(user, id, "user_id")
    HTTPLIB_DTO_ALIAS(user, name, "nick")

    struct base
    {
        int64_t id = 0;
    };
    HTTPLIB_DTO(base, (), (id))
    HTTPLIB_DTO_ALIAS(base, id, "base_id")

    struct derived : base
    {
        std::string name;
    };
    HTTPLIB_DTO(derived, (base), (name))
} // namespace dto_alias

// 列参与标志：skip_select 的成员读入时不读取、保留默认值。
namespace dto_skip
{
    struct user
    {
        int64_t id = 0;
        std::string secret = "keep-me";
        std::string name;
    };
    HTTPLIB_DTO(user, (), (id, secret, name))
    HTTPLIB_DTO_COLUMN(user, secret, httplib::db::skip_select)

    struct hidden
    {
        int64_t id = 0;
    };
    HTTPLIB_DTO(hidden, (), (id))
    HTTPLIB_DTO_COLUMN(hidden,
                       id,
                       httplib::db::skip_insert | httplib::db::skip_update
                           | httplib::db::skip_select)
} // namespace dto_skip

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

TEST_CASE("db(dto): 显式 map_columns 映射仍可覆盖成员名", "[db][dto]")
{
    auto res = make_users();

    auto one = res[0].to<dto_renamed>(db::map_columns(db::map_column<&dto_renamed::id>("id"),
                                                     db::map_column<&dto_renamed::title>("name")));
    REQUIRE(one.id == 1);
    REQUIRE(one.title == "alice");

    std::vector<dto_renamed> all;
    db::detail::apply_extractors(res, db::into(all, db::map_columns(db::map_column<&dto_renamed::id>("id"),
                                                                   db::map_column<&dto_renamed::title>("name"))));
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

TEST_CASE("db(dto): 枚举成员按枚举名文本读取", "[db][dto]")
{
    auto text_field = [](std::string s) { return db::field {db::text {std::move(s)}}; };
    db::result::resultset rs;
    rs.names = {"role", "level", "backup"};
    rs.types = {db::column_type::string, db::column_type::string, db::column_type::string};
    rs.rows.push_back({text_field("A"), text_field("low"), db::field {std::monostate {}}});
    // 别名与原枚举名都接受（别名优先写出）。
    rs.rows.push_back({text_field("guest"), text_field("high"), text_field("A")});
    db::result res {std::vector<db::result::resultset> {std::move(rs)}};

    auto a = res[0].to<dto_enum_row>();
    REQUIRE(a.role == dto_role::admin);
    REQUIRE(a.level == dto_level::low);
    REQUIRE_FALSE(a.backup.has_value());

    auto b = res[1].to<dto_enum_row>();
    REQUIRE(b.role == dto_role::guest);
    REQUIRE(b.level == dto_level::high);
    REQUIRE(b.backup.has_value());
    REQUIRE(*b.backup == dto_role::admin);

    // 单列提取同样支持枚举（按枚举名解析）。
    std::vector<dto_role> roles;
    db::detail::apply_extractors(res, db::into(roles, 0));
    REQUIRE(roles == std::vector<dto_role> { dto_role::admin, dto_role::guest });
    REQUIRE(res[0].get<dto_role>("role") == dto_role::admin);

    db::result::resultset bad;
    bad.names = {"role", "level", "backup"};
    bad.types = {db::column_type::string, db::column_type::string, db::column_type::string};
    bad.rows.push_back({text_field("root"), text_field("low"), db::field {std::monostate {}}});
    db::result bad_res {std::vector<db::result::resultset> {std::move(bad)}};
    try
    {
        (void)bad_res[0].to<dto_enum_row>();
        FAIL("未知枚举名应抛异常");
    }
    catch (db::db_exception const& e)
    {
        REQUIRE(e.code() == db::make_error_code(db::error::type_mismatch));
    }
}

TEST_CASE("db(dto): HTTPLIB_ENUM_NUMERIC 枚举成员按底层整数读取", "[db][dto]")
{
    db::result::resultset rs;
    rs.names = {"u", "s", "opt"};
    rs.types = {db::column_type::uint64, db::column_type::int64, db::column_type::uint64};
    rs.rows.push_back({db::field {uint64_t {2}}, db::field {int64_t {-3}}, db::field {std::monostate {}}});
    rs.rows.push_back({db::field {int64_t {0}}, db::field {int64_t {4}}, db::field {uint64_t {2}}});
    db::result res {std::vector<db::result::resultset> {std::move(rs)}};

    auto a = res[0].to<dto_enum_numeric_row>();
    REQUIRE(a.u == dto_num_u::two);
    REQUIRE(a.s == dto_num_s::neg);
    REQUIRE_FALSE(a.opt.has_value());

    auto b = res[1].to<dto_enum_numeric_row>();
    REQUIRE(b.u == dto_num_u::zero);
    REQUIRE(b.s == dto_num_s::pos);
    REQUIRE(b.opt.has_value());
    REQUIRE(*b.opt == dto_num_u::two);
    REQUIRE(res[0].get<dto_num_u>("u") == dto_num_u::two);

    db::result::resultset all_rs;
    all_rs.names = {"n"};
    all_rs.types = {db::column_type::int64};
    all_rs.rows.push_back({db::field {int64_t {5}}});
    db::result all_res {std::vector<db::result::resultset> {std::move(all_rs)}};
    REQUIRE(all_res[0].get<dto_num_all>("n") == dto_num_all::pos);

    // 未描述的数值按 type_mismatch 拒绝。
    db::result::resultset bad;
    bad.names = {"u", "s", "opt"};
    bad.types = {db::column_type::uint64, db::column_type::int64, db::column_type::uint64};
    bad.rows.push_back({db::field {uint64_t {7}}, db::field {int64_t {-3}}, db::field {std::monostate {}}});
    db::result bad_res {std::vector<db::result::resultset> {std::move(bad)}};
    try
    {
        (void)bad_res[0].to<dto_enum_numeric_row>();
        FAIL("未描述的枚举数值应抛异常");
    }
    catch (db::db_exception const& e)
    {
        REQUIRE(e.code() == db::make_error_code(db::error::type_mismatch));
    }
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

TEST_CASE("db(dto): HTTPLIB_DTO_ALIAS 别名用于单行读取", "[db][dto]")
{
    db::result::resultset rs;
    rs.names = {"user_id", "nick", "score"};
    rs.types = {db::column_type::int64, db::column_type::string, db::column_type::double_};
    rs.rows.push_back({db::field {int64_t {7}}, db::field {db::text {std::string("carol")}}, db::field {1.5}});
    db::result res {std::vector<db::result::resultset> {std::move(rs)}};

    auto u = res[0].to<dto_alias::user>();
    REQUIRE(u.id == 7);
    REQUIRE(u.name == "carol");
    REQUIRE(u.score.has_value());
    REQUIRE(*u.score == 1.5);
}

TEST_CASE("db(dto): HTTPLIB_DTO_ALIAS 别名用于批量与 optional 读取", "[db][dto]")
{
    db::result::resultset rs;
    rs.names = {"user_id", "nick", "score"};
    rs.types = {db::column_type::int64, db::column_type::string, db::column_type::double_};
    rs.rows.push_back({db::field {int64_t {1}}, db::field {db::text {std::string("alice")}}, db::field {9.5}});
    rs.rows.push_back(
        {db::field {int64_t {2}}, db::field {db::text {std::string("bob")}}, db::field {std::monostate {}}});
    db::result res {std::vector<db::result::resultset> {std::move(rs)}};

    std::vector<dto_alias::user> all;
    db::detail::apply_extractors(res, db::into(all));
    REQUIRE(all.size() == 2);
    REQUIRE(all[0].id == 1);
    REQUIRE(all[0].name == "alice");
    REQUIRE(all[1].name == "bob");
    REQUIRE_FALSE(all[1].score.has_value()); // 别名路径的 NULL 语义不变

    std::optional<dto_alias::user> one;
    db::detail::apply_extractors(res, db::into(one));
    REQUIRE(one.has_value());
    REQUIRE(one->id == 1);
    REQUIRE(one->name == "alice");
}

TEST_CASE("db(dto): 显式 map_columns 优先于 HTTPLIB_DTO_ALIAS 别名", "[db][dto]")
{
    // 结果集里既没有 user_id 也没有 nick：若显式映射未生效，会去查别名列并报 column_not_found。
    db::result::resultset rs;
    rs.names = {"uid", "nickname", "score"};
    rs.types = {db::column_type::int64, db::column_type::string, db::column_type::double_};
    rs.rows.push_back({db::field {int64_t {3}}, db::field {db::text {std::string("dave")}}, db::field {2.0}});
    db::result res {std::vector<db::result::resultset> {std::move(rs)}};

    auto u = res[0].to<dto_alias::user>(db::map_columns(db::map_column<&dto_alias::user::id>("uid"),
                                                        db::map_column<&dto_alias::user::name>("nickname"),
                                                        db::map_column<&dto_alias::user::score>("score")));
    REQUIRE(u.id == 3);
    REQUIRE(u.name == "dave");
    REQUIRE(u.score.has_value());
    REQUIRE(*u.score == 2.0);
}

TEST_CASE("db(dto): 继承成员的别名", "[db][dto]")
{
    db::result::resultset rs;
    rs.names = {"base_id", "name"};
    rs.types = {db::column_type::int64, db::column_type::string};
    rs.rows.push_back({db::field {int64_t {11}}, db::field {db::text {std::string("eve")}}});
    db::result res {std::vector<db::result::resultset> {std::move(rs)}};

    auto d = res[0].to<dto_alias::derived>();
    REQUIRE(d.id == 11);      // 基类成员用 base 的别名
    REQUIRE(d.name == "eve"); // 派生成员仍用成员名

    std::vector<dto_alias::derived> all;
    db::detail::apply_extractors(res, db::into(all));
    REQUIRE(all.size() == 1);
    REQUIRE(all[0].id == 11);
    REQUIRE(all[0].name == "eve");
}

TEST_CASE("db(dto): 别名列缺失时报 column_not_found", "[db][dto]")
{
    db::result::resultset rs;
    rs.names = {"id", "name", "score"}; // 只有成员名，没有别名列
    rs.types = {db::column_type::int64, db::column_type::string, db::column_type::double_};
    rs.rows.push_back({db::field {int64_t {1}}, db::field {db::text {std::string("alice")}}, db::field {9.5}});
    db::result res {std::vector<db::result::resultset> {std::move(rs)}};

    try
    {
        std::vector<dto_alias::user> v;
        db::detail::apply_extractors(res, db::into(v));
        FAIL("别名列不存在应抛异常");
    }
    catch (db::db_exception const& e)
    {
        REQUIRE(e.code() == db::make_error_code(db::error::column_not_found));
    }
}

// 同一个类型同时配 DB 列名与 JSON 字段名，验证两个模块互不干扰。
// 描述只写一次（由 DB 的登记宏展开），JSON 侧只登记。
namespace dto_cross
{
    struct user
    {
        int64_t id = 0;
        std::string name;
    };
    HTTPLIB_DTO(user, (), (id, name))
    HTTPLIB_DTO_ALIAS(user, id, "user_id")
    HTTPLIB_DTO_ALIAS(user, name, "user_name")
} // namespace dto_cross

TEST_CASE("db(dto): 同一类型同时用于数据库读取与 JSON 序列化（共享别名）", "[db][dto]")
{
    // DB 侧：按 HTTPLIB_DTO_ALIAS 的列名读取。
    db::result::resultset rs;
    rs.names = {"user_id", "user_name"};
    rs.types = {db::column_type::int64, db::column_type::string};
    rs.rows.push_back({db::field {int64_t {42}}, db::field {db::text {std::string("gina")}}});
    db::result res {std::vector<db::result::resultset> {std::move(rs)}};

    auto obj = res[0].to<dto_cross::user>();
    REQUIRE(obj.id == 42);
    REQUIRE(obj.name == "gina");

    // JSON 侧：同一个别名既是列名也是 JSON 字段名。
    auto jv = httplib::json::value_from(obj);
    auto const& o = jv.as_object();
    REQUIRE(o.count("user_id") == 1);
    REQUIRE(o.count("user_name") == 1);
    REQUIRE(o.count("id") == 0);
    REQUIRE(o.count("name") == 0);

    auto back = httplib::json::value_to<dto_cross::user>(jv);
    REQUIRE(back.id == 42);
    REQUIRE(back.name == "gina");

    // 直接调 Boost.JSON 仍按成员名，证明别名只作用于本库的两个入口。
    auto native = boost::json::value_from(obj);
    REQUIRE(native.as_object().count("id") == 1);
    REQUIRE(native.as_object().count("user_id") == 0);
}

TEST_CASE("db(dto): skip_select 成员不读取并保留默认值，结果集无需该列", "[db][dto]")
{
    // 结果集不含 secret 列：row::to 与 db::into 都不要求该列存在。
    auto make = [](bool with_secret)
    {
        db::result::resultset rs;
        rs.names = with_secret ? std::vector<std::string> { "id", "name", "secret" }
                               : std::vector<std::string> { "id", "name" };
        rs.types = {db::column_type::int64, db::column_type::string};
        if (with_secret)
        {
            rs.types.push_back(db::column_type::string);
            rs.rows.push_back({db::field {int64_t {7}},
                               db::field {db::text {std::string("alice")}},
                               db::field {db::text {std::string("leaked")}}});
        }
        else
        {
            rs.rows.push_back({db::field {int64_t {7}}, db::field {db::text {std::string("alice")}}});
        }
        return db::result {std::vector<db::result::resultset> {std::move(rs)}};
    };

    auto missing = make(false);
    auto u = missing[0].to<dto_skip::user>();
    REQUIRE(u.id == 7);
    REQUIRE(u.name == "alice");
    REQUIRE(u.secret == "keep-me");

    std::vector<dto_skip::user> all;
    db::detail::apply_extractors(missing, db::into(all));
    REQUIRE(all.size() == 1);
    REQUIRE(all[0].name == "alice");
    REQUIRE(all[0].secret == "keep-me");

    // 结果集即使带了该列也不会读入，仍保持默认值。
    auto present = make(true);
    auto ignored = present[0].to<dto_skip::user>();
    REQUIRE(ignored.id == 7);
    REQUIRE(ignored.name == "alice");
    REQUIRE(ignored.secret == "keep-me");
}

TEST_CASE("db(dto): skip_select 全部成员时 row::to 与 db::into 抛 invalid_argument", "[db][dto]")
{
    db::result::resultset rs;
    rs.names = {"id"};
    rs.types = {db::column_type::int64};
    rs.rows.push_back({db::field {int64_t {1}}});
    db::result res {std::vector<db::result::resultset> {std::move(rs)}};

    REQUIRE_THROWS_AS((res[0].to<dto_skip::hidden>()), std::invalid_argument);

    std::optional<dto_skip::hidden> one;
    REQUIRE_THROWS_AS(db::detail::apply_extractors(res, db::into(one)), std::invalid_argument);

    std::vector<dto_skip::hidden> all;
    REQUIRE_THROWS_AS(db::detail::apply_extractors(res, db::into(all)), std::invalid_argument);
}
