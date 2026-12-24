#include "db/dialect/backend.hpp"
#include "db/backend/mysql/mysql_lex.hpp"
#include "db/dialect/registry.hpp"
#include "db/sql/render.hpp"
#include "db/sql/statement_parts.hpp"
#include "feature_flags.hpp"
#include "httplib/db/error.hpp"
#include "httplib/db/runtime/session.hpp"
#include "httplib/db/runtime/statement.hpp"
#include "httplib/db/sql/bind.hpp"
#include "httplib/db/sql/builder.hpp"
#include "httplib/db/sql/dsl.hpp"
#include "httplib/db/sql/expr.hpp"
#include "httplib/db/sql/reflect.hpp"
#include "httplib/db/value/result.hpp"
#include "httplib/forward.hpp"
#if HTTPLIB_TEST_DATABASE_MYSQL
#include "db/backend/mysql/mysql_backend.hpp"
#endif
#if HTTPLIB_TEST_DATABASE_SQLITE
#include "db/backend/sqlite/sqlite_backend.hpp"
#endif
#if HTTPLIB_TEST_DATABASE_ODBC
#include "db/backend/odbc/odbc_backend.hpp"
#endif
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/io_context.hpp>
#include <catch2/catch_test_macros.hpp>
#include <array>
#include <cstdint>
#include <exception>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace db = httplib::db;
namespace net = httplib::net;

namespace tbl_ns
{
    struct record
    {
        int64_t id = 0;
    };
    HTTPLIB_DTO(record, (), (id))
} // namespace tbl_ns

namespace
{
    // ---- 记录型假后端：不依赖任何真实数据库 ----

    struct record
    {
        std::vector<std::string> raw;                 ///< backend::execute（纯文本路径）收到的 SQL
        std::vector<std::string> prepared;            ///< backend::prepare 收到的渲染后 SQL
        std::vector<std::vector<db::param>> executed; ///< backend::execute_statement 收到的参数
    };

    struct recording_backend : db::detail::backend
    {
        std::shared_ptr<record> rec;
        db::detail::sql_lex_rules rules;
        db::dialect const* dialect_override = nullptr;

        explicit recording_backend(std::shared_ptr<record> r,
                                   db::detail::sql_lex_rules rs = {},
                                   db::dialect const* d = nullptr)
            : rec(std::move(r))
            , rules(std::move(rs))
            , dialect_override(d)
        {
        }

        net::awaitable<void>
        connect() override
        {
            co_return;
        }
        net::awaitable<bool>
        ping() override
        {
            co_return true;
        }
        net::awaitable<db::result>
        execute(std::string_view sql) override
        {
            rec->raw.emplace_back(sql);
            co_return db::result {};
        }
        net::awaitable<db::detail::statement_handle>
        prepare(std::string_view sql) override
        {
            rec->prepared.emplace_back(sql);
            co_return db::detail::statement_handle { std::make_shared<int>(0) };
        }
        net::awaitable<db::result>
        execute_statement(db::detail::statement_handle, std::vector<db::param> const& params) override
        {
            rec->executed.push_back(params);
            co_return db::result {};
        }
        net::awaitable<void>
        close_statement(db::detail::statement_handle) noexcept override
        {
            co_return;
        }
        db::detail::sql_lex_rules
        lex_rules() const override
        {
            return rules;
        }
        db::dialect const&
        sql_dialect() const override
        {
            return dialect_override ? *dialect_override : db::ansi_dialect();
        }
        net::awaitable<void>
        begin() override
        {
            co_return;
        }
        net::awaitable<void>
        commit() override
        {
            co_return;
        }
        net::awaitable<void>
        rollback() override
        {
            co_return;
        }
    };

    struct fixture
    {
        std::string name;
        std::shared_ptr<record> rec;
    };

    fixture
    make_fixture(db::detail::sql_lex_rules rules = {}, db::dialect const* dialect = nullptr)
    {
        static int seq = 0;
        auto rec = std::make_shared<record>();
        auto name = "sql_test_backend_" + std::to_string(++seq);
        bool const ok = db::detail::register_backend(
            name,
            [rec, rules, dialect](net::any_io_executor, db::options const&) -> std::unique_ptr<db::detail::backend>
            { return std::make_unique<recording_backend>(rec, rules, dialect); });
        REQUIRE(ok);
        return { std::move(name), std::move(rec) };
    }

    template <typename Fn>
    void
    run(Fn&& fn)
    {
        net::io_context ioc;
        auto ex = ioc.get_executor();
        std::exception_ptr err;
        net::co_spawn(
            ex,
            [fn = std::forward<Fn>(fn), ex]() mutable -> net::awaitable<void> { co_await fn(ex); },
            [&](std::exception_ptr e) { err = e; });
        ioc.run();
        if (err)
        {
            std::rethrow_exception(err);
        }
    }

    std::string
    fmt_param(db::param const& p)
    {
        return db::detail::format_param(p);
    }

    std::vector<std::string>
    fmt_params(std::vector<db::param> const& params)
    {
        std::vector<std::string> out;
        out.reserve(params.size());
        for (auto const& p : params)
        {
            out.push_back(fmt_param(p));
        }
        return out;
    }

    template <typename Range>
    concept render_params_range = requires(Range const& values) { db::sql::render_params(values); };

    /// 测试用方言：分页 / upsert 返回可辨识的标记，便于验证 session 在执行时把这两处交给方言。
    /// upsert 标记同时带上「冲突键数 / 更新赋值表达式数」，用于验证 target 与更新意图被完整传进方言。
    struct marker_dialect : db::dialect
    {
        db::fragment
        pagination(std::optional<std::int64_t>, std::optional<std::int64_t>, bool) const override
        {
            return db::fragment { " /*page*/" };
        }

        db::fragment
        on_conflict_update(db::insert_parts const& parts) const override
        {
            auto const& intent = *parts.upsert;
            return db::fragment { " /*upsert:" + std::to_string(intent.target.size()) + ","
                                  + std::to_string(intent.updates.size()) + "*/" };
        }
    };

    /// 测试用方言：整体覆写 compile，模拟 SQL Server 用 MERGE 取代 INSERT ... ON CONFLICT。
    /// 证明「结构化 statement + 单一编译入口」足以做整句重写，而不仅是尾部追加。
    struct merge_dialect : db::dialect
    {
        db::fragment
        pagination(std::optional<std::int64_t>, std::optional<std::int64_t>, bool) const override
        {
            return {};
        }

        db::fragment
        on_conflict_update(db::insert_parts const&) const override
        {
            throw std::invalid_argument("merge_dialect: upsert must be handled by compile()");
        }

        db::fragment
        compile(db::statement const& st) const override
        {
            auto const& impl = *get_impl(st);
            if (st.kind() == db::statement_kind::insert)
            {
                auto const& parts = std::get<db::insert_parts>(impl.parts);
                if (parts.upsert)
                {
                    db::fragment f { "MERGE INTO " };
                    f += db::sql::make_ident(parts.table.name);
                    f += " /*merge*/";
                    return f;
                }
            }
            return db::dialect::compile(st);
        }
    };
} // namespace

TEST_CASE("db(sql): compose text and named params", "[db][sql]")
{
    db::fragment q { "SELECT * FROM t" };
    q += " WHERE id = :id";
    q.bind("id", 7);

    REQUIRE(q.text() == "SELECT * FROM t WHERE id = :id");
    REQUIRE(q.binds().size() == 1);
    REQUIRE(q.binds()[0].name == "id");
    REQUIRE(fmt_param(q.binds()[0].value) == "7");

    // 同一个 sql 内重复登记同名参数：显式覆盖。
    q.bind("id", 8);
    REQUIRE(q.binds().size() == 1);
    REQUIRE(fmt_param(q.binds()[0].value) == "8");

    // 位置参数按登记顺序追加。
    db::fragment pos { "SELECT :a, :b" };
    pos.bind(9).bind(10);
    REQUIRE(pos.binds().size() == 2);
    REQUIRE(pos.binds()[0].name.empty());
    REQUIRE(fmt_param(pos.binds()[0].value) == "9");
    REQUIRE(fmt_param(pos.binds()[1].value) == "10");

    // 同一片段内命名/位置混用：bind 时立即抛错，片段保持不变。
    REQUIRE_THROWS_AS(q.bind(9), db::db_exception);
    REQUIRE(q.binds().size() == 1);
}

TEST_CASE("db(sql): render_params builds a comma-separated bind fragment", "[db][sql]")
{
    auto empty = db::sql::render_params(std::vector<int64_t> {});
    REQUIRE(empty.empty());
    REQUIRE(empty.text().empty());
    REQUIRE(empty.binds().empty());
    REQUIRE(empty.identifiers().empty());

    auto ids = db::sql::render_params(std::vector<int64_t> { 4, 8, 15 });
    REQUIRE(ids.binds().size() == 3);
    REQUIRE(ids.text().find('(') == std::string::npos);
    REQUIRE(ids.text().find(')') == std::string::npos);

    std::string expected;
    std::vector<std::string> values;
    for (auto const& b : ids.binds())
    {
        REQUIRE(b.name.rfind("v_", 0) == 0);
        if (!expected.empty())
        {
            expected += ", ";
        }
        expected += ":" + b.name;
        values.push_back(fmt_param(b.value));
    }
    REQUIRE(ids.text() == expected);
    REQUIRE(values == std::vector<std::string> { "4", "8", "15" });
    for (std::size_t i = 0; i < ids.binds().size(); ++i)
    {
        for (std::size_t j = i + 1; j < ids.binds().size(); ++j)
        {
            REQUIRE(ids.binds()[i].name != ids.binds()[j].name);
        }
    }

    // 任意值范围都可绑定，字符串元素按值绑定而不是逐字符拆分。
    std::array<std::string, 2> names { "a", "b" };
    auto quoted = db::sql::render_params(names);
    REQUIRE(quoted.binds().size() == 2);
    REQUIRE(fmt_param(quoted.binds()[0].value) == "'a'");
    REQUIRE(fmt_param(quoted.binds()[1].value) == "'b'");

    // 外层括号与关键字由调用方提供；多个片段合并时参数名不会冲突。
    auto filtered = db::fragment { "WHERE id IN (" } + ids + ")";
    REQUIRE(filtered.text().rfind("WHERE id IN (:", 0) == 0);
    REQUIRE(filtered.text().back() == ')');
    REQUIRE(filtered.binds().size() == 3);

    auto again = db::sql::render_params(std::vector<int64_t> { 1, 2 });
    auto merged = db::fragment { "a IN (" } + ids + ") AND b IN (" + again + ")";
    REQUIRE(merged.binds().size() == 5);

    STATIC_REQUIRE(render_params_range<std::vector<int64_t>>);
    STATIC_REQUIRE_FALSE(render_params_range<std::string>);
    STATIC_REQUIRE_FALSE(render_params_range<std::string_view>);
}

TEST_CASE("db(sql): operator+ and _sql literal", "[db][sql]")
{
    using namespace httplib::db::literals;

    auto base = "SELECT * FROM t WHERE a = :a"_sql;
    base.bind("a", 1);

    auto q = base + " AND b = :b";
    q.bind("b", std::string("x"));
    REQUIRE(q.text() == "SELECT * FROM t WHERE a = :a AND b = :b");
    REQUIRE(q.binds().size() == 2);

    auto prefixed = std::string_view("EXPLAIN ") + q;
    REQUIRE(prefixed.text() == "EXPLAIN SELECT * FROM t WHERE a = :a AND b = :b");
    REQUIRE(prefixed.binds().size() == 2);

    auto suffixed = q + db::fragment { " ORDER BY 1" };
    REQUIRE(suffixed.text() == "SELECT * FROM t WHERE a = :a AND b = :b ORDER BY 1");
    REQUIRE(suffixed.binds().size() == 2);
}

TEST_CASE("db(sql): combining fragments rejects conflicts", "[db][sql]")
{
    SECTION("duplicate named parameter")
    {
        auto a = db::fragment { " a = :x" };
        a.bind("x", 1);
        auto b = db::fragment { " b = :x" };
        b.bind("x", 2);

        try
        {
            a += b;
            FAIL("expected db_exception");
        }
        catch (db::db_exception const& e)
        {
            REQUIRE(e.code() == db::make_error_code(db::error::duplicate_parameter));
        }
        // 抛错发生在改写之前，左侧保持不变。
        REQUIRE(a.text() == " a = :x");
        REQUIRE(a.binds().size() == 1);
    }

    SECTION("mixed named and positional")
    {
        auto named = db::fragment { " a = :x" };
        named.bind("x", 1);
        auto positional = db::fragment { " b = :y" };
        positional.bind(2);

        try
        {
            named += positional;
            FAIL("expected db_exception");
        }
        catch (db::db_exception const& e)
        {
            REQUIRE(e.code() == db::make_error_code(db::error::mixed_parameters));
        }
        REQUIRE(named.text() == " a = :x");
    }

    SECTION("duplicate named identifier")
    {
        auto a = db::fragment { "SELECT {c} FROM t" };
        a.bind_ident("c", db::identifier_parts{"v1"});
        auto b = db::fragment { " JOIN {c} ON 1" };
        b.bind_ident("c", db::identifier_parts{"v2"});

        try
        {
            a += b;
            FAIL("expected db_exception");
        }
        catch (db::db_exception const& e)
        {
            REQUIRE(e.code() == db::make_error_code(db::error::duplicate_identifier));
        }
        // 抛错发生在改写之前，左侧保持不变。
        REQUIRE(a.text() == "SELECT {c} FROM t");
        REQUIRE(a.identifiers().size() == 1);
    }

    SECTION("identifier-only fragment is not dropped")
    {
        auto a = db::fragment { "SELECT {c} FROM t" };
        auto b = db::fragment {}; // 无文本、无值参数，只有标识符
        b.bind_ident("c", db::identifier_parts{"v"});
        a += b;
        REQUIRE(a.text() == "SELECT {c} FROM t");
        REQUIRE(a.identifiers().size() == 1);
    }
}

TEST_CASE("db(sql): join fragments", "[db][sql]")
{
    db::fragment a { "a = :a" };
    a.bind("a", 1);
    db::fragment b { "b = :b" };
    b.bind("b", 2);

    auto all = db::sql::join(" AND ", { a, b });
    REQUIRE(all.text() == "a = :a AND b = :b");
    REQUIRE(all.binds().size() == 2);

    std::vector<db::fragment> parts { a, b };
    auto same = db::sql::join(" OR ", parts);
    REQUIRE(same.text() == "a = :a OR b = :b");

    REQUIRE(db::sql::join(", ", std::vector<db::fragment> {}).text().empty());

    // 命名片段与位置片段混合：合并时立即抛错。
    db::fragment pos { "c = :c" };
    pos.bind(3);
    REQUIRE_THROWS_AS(db::sql::join(" AND ", { a, pos }), db::db_exception);

    // 不同名的命名标识符可以一起合并。
    db::fragment ida { "SELECT {c} FROM {ta}" };
    ida.bind_ident("c", db::identifier_parts{"x"}).bind_ident("ta", db::identifier_parts{"t1"});
    db::fragment idb { " WHERE {d} = 1" };
    idb.bind_ident("d", db::identifier_parts{"y"});
    auto joined = db::sql::join(" AND ", { ida, idb });
    REQUIRE(joined.identifiers().size() == 3);

    // 同名命名标识符在 join 合并时抛 duplicate_identifier。
    db::fragment id1 { "SELECT {c} FROM t1" };
    id1.bind_ident("c", db::identifier_parts{"a"});
    db::fragment id2 { "SELECT {c} FROM t2" };
    id2.bind_ident("c", db::identifier_parts{"b"});
    try
    {
        (void)db::sql::join(" UNION ", { id1, id2 });
        FAIL("expected db_exception");
    }
    catch (db::db_exception const& e)
    {
        REQUIRE(e.code() == db::make_error_code(db::error::duplicate_identifier));
    }
}

TEST_CASE("db(sql): missing binds throw, unused named binds are ignored", "[db][sql]")
{
    auto fx = make_fixture();
    run(
        [&](net::any_io_executor ex) -> net::awaitable<void>
        {
            auto sess = co_await db::session::connect(ex, fx.name, "");

            // SQL 里没有出现的命名参数被忽略（方便共用一份参数字典）。
            auto extra = db::fragment { "SELECT :a AS x" };
            extra.bind("a", 1).bind("b", 2);
            co_await sess.query(extra);
            REQUIRE(fx.rec->prepared.size() == 1);
            REQUIRE(fx.rec->prepared[0] == "SELECT ? AS x");
            REQUIRE(fmt_params(fx.rec->executed[0]) == std::vector<std::string> { "1" });

            // SQL 里的占位符没有绑定值 → 执行前抛错，不 prepare。
            auto missing = db::fragment { "SELECT :a AS x, :b AS y" };
            missing.bind("a", 1);
            try
            {
                co_await sess.query(missing);
                FAIL("expected db_exception");
            }
            catch (db::db_exception const& e)
            {
                REQUIRE(e.code() == db::make_error_code(db::error::unbound_parameter));
                REQUIRE(std::string(e.what()).find("':b'") != std::string::npos);
            }

            // 位置参数少于占位符 → 同样抛错。
            auto too_few = db::fragment { "SELECT :a AS x, :b AS y" };
            too_few.bind(1);
            try
            {
                co_await sess.query(too_few);
                FAIL("expected db_exception");
            }
            catch (db::db_exception const& e)
            {
                REQUIRE(e.code() == db::make_error_code(db::error::parameter_count_mismatch));
            }

            // 位置参数多于占位符 → 同样抛错。
            auto too_many = db::fragment { "SELECT :a AS x" };
            too_many.bind(1).bind(2);
            try
            {
                co_await sess.query(too_many);
                FAIL("expected db_exception");
            }
            catch (db::db_exception const& e)
            {
                REQUIRE(e.code() == db::make_error_code(db::error::parameter_count_mismatch));
            }

            // 失败发生在访问数据库之前：后端只收到第一条成功的语句。
            REQUIRE(fx.rec->prepared.size() == 1);

            // 引号里的 `:name` 不是占位符。
            auto quoted = db::fragment { "SELECT ':b' AS s, :a AS x" };
            quoted.bind("a", 1);
            co_await sess.query(quoted);
            REQUIRE(fx.rec->prepared.size() == 2);
        });
}

TEST_CASE("db(sql): placeholder parsing follows the backend's comment rules", "[db][sql]")
{
    // MySQL 的 `#` 行注释：注释里的 `:tmp` 不是占位符。
    auto const mysql = db::detail::mysql_lex_rules();

    auto q = db::fragment { "SELECT :a AS x # :tmp\n" };
    q.bind("a", 1);

    auto fx = make_fixture(mysql);
    run(
        [&](net::any_io_executor ex) -> net::awaitable<void>
        {
            auto sess = co_await db::session::connect(ex, fx.name, "");
            co_await sess.query(q);
            REQUIRE(fx.rec->prepared.size() == 1);
            REQUIRE(fx.rec->prepared[0] == "SELECT ? AS x # :tmp\n");
        });

    // 标准规则下 `#` 不是注释，`:tmp` 是未绑定的占位符 → 执行前抛错。
    auto std_fx = make_fixture();
    run(
        [&](net::any_io_executor ex) -> net::awaitable<void>
        {
            auto sess = co_await db::session::connect(ex, std_fx.name, "");
            REQUIRE_THROWS_AS(co_await sess.query(q), db::db_exception);
            REQUIRE(std_fx.rec->prepared.empty());
        });
}

TEST_CASE("db(sql): self-merge is safe", "[db][sql]")
{
    auto p = db::fragment { "SELECT :a" };
    p.bind(1);
    p += p;
    REQUIRE(p.text() == "SELECT :aSELECT :a");
    REQUIRE(p.binds().size() == 2);

    auto named = db::fragment { " a = :x" };
    named.bind("x", 1);
    REQUIRE_THROWS_AS(named += named, db::db_exception);
    REQUIRE(named.text() == " a = :x");
    REQUIRE(named.binds().size() == 1);
}

TEST_CASE("db(sql): fragment keeps value semantics across copy and move", "[db][sql]")
{
    db::fragment original { "SELECT :a" };
    original.bind(1);

    db::fragment copy = original;
    copy += " OR :a = 2";
    REQUIRE(original.text() == "SELECT :a");
    REQUIRE(original.binds().size() == 1);
    REQUIRE(copy.text() == "SELECT :a OR :a = 2");
    REQUIRE(copy.binds().size() == 1);

    db::fragment moved = std::move(copy);
    REQUIRE(copy.empty());
    REQUIRE(copy.text().empty());
    REQUIRE(copy.binds().empty());
    REQUIRE(copy.identifiers().empty());
    REQUIRE(moved.text() == "SELECT :a OR :a = 2");
    REQUIRE(moved.binds().size() == 1);

    // 移动后的片段仍可重新绑定使用。
    copy += "SELECT :b";
    copy.bind(3);
    REQUIRE(copy.text() == "SELECT :b");
    REQUIRE(copy.binds().size() == 1);
}

TEST_CASE("db(sql): query(sql) binds params without caching", "[db][sql]")
{
    auto fx = make_fixture();
    run(
        [&](net::any_io_executor ex) -> net::awaitable<void>
        {
            auto sess = co_await db::session::connect(ex, fx.name, "");

            db::fragment q { "SELECT * FROM t WHERE id = :id AND name = :name" };
            q.bind("id", 1).bind("name", "alice");

            co_await sess.query(q);
            REQUIRE(fx.rec->prepared.size() == 1);
            REQUIRE(fx.rec->prepared[0] == "SELECT * FROM t WHERE id = ? AND name = ?");
            REQUIRE(fx.rec->executed.size() == 1);
            REQUIRE(fmt_params(fx.rec->executed[0]) == std::vector<std::string> { "1", "'alice'" });

            // query 不缓存：渲染后文本相同也会重新 prepare。
            co_await sess.query(q);
            REQUIRE(fx.rec->prepared.size() == 2);
            REQUIRE(fx.rec->executed.size() == 2);

            // 末尾的 db::bind 可覆盖 sql 里的同名参数。
            co_await sess.query(q, db::bind("id", 9));
            REQUIRE(fx.rec->prepared.size() == 3);
            REQUIRE(fmt_params(fx.rec->executed.back()) == std::vector<std::string> { "9", "'alice'" });
        });
}

TEST_CASE("db(sql): stmt(sql) presets are defaults for per-call binds", "[db][sql]")
{
    auto fx = make_fixture();
    run(
        [&](net::any_io_executor ex) -> net::awaitable<void>
        {
            auto sess = co_await db::session::connect(ex, fx.name, "");

            db::fragment q { "SELECT :a, :b, :c" };
            q.bind(1).bind(2); // 两个位置参数，第三个留给调用方
            auto st = sess.stmt(std::move(q));

            co_await st.execute(db::bind(3)); // 预置 [1,2] + 本次 3
            co_await st.execute(db::bind(4)); // 预置保留，本次参数不累积 → [1,2,4]

            st.bind(3);
            co_await st.execute(); // bind() 的默认参数拼在预置后 → [1,2,3]

            st.reset();
            st.bind(5);
            co_await st.execute(); // reset() 只清 bind() 默认参数，预置仍在 → [1,2,5]

            REQUIRE(fx.rec->prepared.size() == 1);
            REQUIRE(fx.rec->prepared[0] == "SELECT ?, ?, ?");
            REQUIRE(fx.rec->executed.size() == 4);
            REQUIRE(fmt_params(fx.rec->executed[0]) == std::vector<std::string> { "1", "2", "3" });
            REQUIRE(fmt_params(fx.rec->executed[1]) == std::vector<std::string> { "1", "2", "4" });
            REQUIRE(fmt_params(fx.rec->executed[2]) == std::vector<std::string> { "1", "2", "3" });
            REQUIRE(fmt_params(fx.rec->executed[3]) == std::vector<std::string> { "1", "2", "5" });
        });
}

TEST_CASE("db(sql): execute(bind) is per-call, bind() is a reusable default", "[db][sql]")
{
    auto fx = make_fixture();
    run(
        [&](net::any_io_executor ex) -> net::awaitable<void>
        {
            auto sess = co_await db::session::connect(ex, fx.name, "");

            // 本次位置参数不写回语句：第二次执行只看到自己的参数。
            auto st = sess.stmt("SELECT :v");
            co_await st.execute(db::bind(1));
            co_await st.execute(db::bind(2));

            // 默认参数可复用；本次命名参数覆盖默认值，执行后恢复默认。
            auto named = sess.stmt("SELECT :v AS x");
            named.bind("v", 7);
            co_await named.execute();
            co_await named.execute(db::bind("v", 8));
            co_await named.execute();

            REQUIRE(fx.rec->executed.size() == 5);
            REQUIRE(fmt_params(fx.rec->executed[0]) == std::vector<std::string> { "1" });
            REQUIRE(fmt_params(fx.rec->executed[1]) == std::vector<std::string> { "2" });
            REQUIRE(fmt_params(fx.rec->executed[2]) == std::vector<std::string> { "7" });
            REQUIRE(fmt_params(fx.rec->executed[3]) == std::vector<std::string> { "8" });
            REQUIRE(fmt_params(fx.rec->executed[4]) == std::vector<std::string> { "7" });

            // 混用命名/位置：bind() 时立即抛错；execute 传入另一种绑定也会在渲染前被拒。
            auto mix = sess.stmt("SELECT :a");
            mix.bind(1);
            REQUIRE_THROWS_AS(mix.bind("a", 2), db::db_exception);
            REQUIRE_THROWS_AS(co_await mix.execute(db::bind("a", 3)), db::db_exception);
        });
}

TEST_CASE("db(sql): all query overloads validate the same way and never cache", "[db][sql]")
{
    auto fx = make_fixture();
    run(
        [&](net::any_io_executor ex) -> net::awaitable<void>
        {
            auto sess = co_await db::session::connect(ex, fx.name, "");

            co_await sess.query("SELECT :a AS x", db::bind("a", 1));
            co_await sess.query("SELECT :a AS x", db::bind("a", 2));
            REQUIRE(fx.rec->prepared.size() == 2);
            REQUIRE(fx.rec->prepared[0] == "SELECT ? AS x");
            REQUIRE(fx.rec->prepared[1] == "SELECT ? AS x");
            REQUIRE(fmt_params(fx.rec->executed[0]) == std::vector<std::string> { "1" });
            REQUIRE(fmt_params(fx.rec->executed[1]) == std::vector<std::string> { "2" });

            // 单参数重载也走渲染校验：残留 :name 在访问数据库前抛错。
            try
            {
                co_await sess.query("SELECT :missing");
                FAIL("expected db_exception");
            }
            catch (db::db_exception const& e)
            {
                REQUIRE(e.code() == db::make_error_code(db::error::unbound_parameter));
            }
            REQUIRE(fx.rec->raw.empty());
            REQUIRE(fx.rec->prepared.size() == 2);
        });
}

TEST_CASE("db(sql): named overrides are merged without duplicates", "[db][sql]")
{
    auto fx = make_fixture();
    run(
        [&](net::any_io_executor ex) -> net::awaitable<void>
        {
            auto sess = co_await db::session::connect(ex, fx.name, "");

            // query(fragment) + 本次 bind：同名参数替换，不留下两个值。
            db::fragment q { "SELECT :id AS x, :n AS y" };
            q.bind("id", 1).bind("n", 2);
            co_await sess.query(q, db::bind("id", 9));
            REQUIRE(fx.rec->executed[0].size() == 2);
            REQUIRE(fmt_params(fx.rec->executed[0]) == std::vector<std::string> { "9", "2" });

            // 同一个变参里的同名 bind 也按后者覆盖。
            co_await sess.query("SELECT :id AS x", db::bind("id", 7), db::bind("id", 8));
            REQUIRE(fmt_params(fx.rec->executed[1]) == std::vector<std::string> { "8" });

            // stmt 的三层参数：preset → bind() 默认 → 本次 bind，最终只留一个值。
            db::fragment frag { "SELECT :a AS x" };
            frag.bind("a", 1);
            auto st = sess.stmt(std::move(frag));
            st.bind("a", 2);
            co_await st.execute();
            REQUIRE(fmt_params(fx.rec->executed[2]) == std::vector<std::string> { "2" });
            co_await st.execute(db::bind("a", 3));
            REQUIRE(fmt_params(fx.rec->executed[3]) == std::vector<std::string> { "3" });
            co_await st.execute();
            REQUIRE(fmt_params(fx.rec->executed[4]) == std::vector<std::string> { "2" });

            // reset() 清掉默认覆盖，回到 stmt 创建时的 preset。
            st.reset();
            co_await st.execute();
            REQUIRE(fmt_params(fx.rec->executed[5]) == std::vector<std::string> { "1" });
        });
}

TEST_CASE("db(sql): string_view still takes the plain query/stmt path", "[db][sql]")
{
    auto fx = make_fixture();
    run(
        [&](net::any_io_executor ex) -> net::awaitable<void>
        {
            auto sess = co_await db::session::connect(ex, fx.name, "");

            // 若 sql 构造引入了重载二义性，下面这些调用编译不过（本用例即回归守卫）。
            std::string_view raw = "SELECT 1";
            co_await sess.query(raw);
            co_await sess.query("SELECT 2");

            auto plain = sess.stmt("SELECT :x");
            plain.bind(5);
            co_await plain.execute();

            REQUIRE(fx.rec->raw == std::vector<std::string> { "SELECT 1", "SELECT 2" });
            REQUIRE(fx.rec->prepared.size() == 1);
            REQUIRE(fx.rec->prepared[0] == "SELECT ?");
            REQUIRE(fx.rec->executed.size() == 1);
            REQUIRE(fmt_params(fx.rec->executed[0]) == std::vector<std::string> { "5" });
        });
}

TEST_CASE("db(sql): eq builds a structured condition with deferred placeholders", "[db][sql]")
{
    auto c1 = db::sql::eq(std::string("NG"), db::identifier_parts{"state"});
    auto c2 = db::sql::eq(std::string("OK"), db::identifier_parts{"state"});
    REQUIRE_FALSE(c1.empty());

    // 占位名在渲染期生成：同一个表达式每次渲染都会得到新的名字。
    auto c1f = c1.to_fragment();
    REQUIRE(c1f.binds().size() == 1);
    REQUIRE(c1f.identifiers().size() == 1);
    REQUIRE(c1f.text().find("{col_") != std::string::npos);
    REQUIRE(c1f.binds()[0].name.rfind("v_", 0) == 0);
    REQUIRE(c1f.text() == "{" + c1f.identifiers()[0].name + "} = :" + c1f.binds()[0].name);

    auto both = db::sql::and_({ c1, c2 }).to_fragment();
    REQUIRE(both.binds().size() == 2);
    REQUIRE(both.identifiers().size() == 2);
    REQUIRE(both.text().find(" AND ") != std::string::npos);
    REQUIRE(both.binds()[0].name != both.binds()[1].name);

    // 手写 SQL 仍可把表达式渲染成片段后拼接。
    auto q = db::fragment { "WHERE 1 = 1 AND " }
             + db::sql::eq(1, db::identifier_parts{"t", "state"}).to_fragment();
    REQUIRE(q.identifiers()[0].parts == db::identifier_parts{"t", "state"});
}

TEST_CASE("db(sql): make_ident/make_param build bound fragments", "[db][sql]")
{
    auto f1 = db::sql::make_ident("t.c");
    auto f2 = db::sql::make_ident(db::identifier_parts{"t", "d"});
    REQUIRE(f1.identifiers().size() == 1);
    REQUIRE(f2.identifiers().size() == 1);
    REQUIRE(f1.identifiers()[0].name != f2.identifiers()[0].name);
    REQUIRE(f1.identifiers()[0].parts == db::identifier_parts{"t", "c"});
    REQUIRE(f2.identifiers()[0].parts == db::identifier_parts{"t", "d"});
    REQUIRE(f1.text() == "{" + f1.identifiers()[0].name + "}");
    REQUIRE(f2.text() == "{" + f2.identifiers()[0].name + "}");

    auto p1 = db::sql::make_param(1);
    auto p2 = db::sql::make_param(std::string("x"));
    REQUIRE(p1.binds().size() == 1);
    REQUIRE(p2.binds().size() == 1);
    REQUIRE(p1.binds()[0].name != p2.binds()[0].name);
    REQUIRE(p1.binds()[0].name.rfind("v_", 0) == 0);
    REQUIRE(p1.text() == ":" + p1.binds()[0].name);
    REQUIRE(p2.text() == ":" + p2.binds()[0].name);
    REQUIRE(fmt_param(p1.binds()[0].value) == "1");
    REQUIRE(fmt_param(p2.binds()[0].value) == "'x'");

    // 生成的片段可直接拼接并复用占位名绑定
    db::fragment f = db::sql::make_param(1);
    f += " IS NOT NULL";
    REQUIRE(f.text() == ":" + f.binds()[0].name + " IS NOT NULL");
    REQUIRE(f.binds().size() == 1);
}

TEST_CASE("db(sql): in_ handles empty range and qualified names", "[db][sql]")
{
    auto empty = db::sql::in_(std::vector<int> {}, db::identifier_parts{"id"}).to_fragment();
    REQUIRE(empty.text() == "1 = 0");
    REQUIRE(empty.binds().empty());
    REQUIRE(empty.identifiers().empty());

    auto ids = db::sql::in_(std::vector<int64_t> { 1, 2, 3 }, db::identifier_parts{"id"}).to_fragment();
    REQUIRE(ids.binds().size() == 3);
    REQUIRE(ids.text().find("{col_") != std::string::npos);
    REQUIRE(ids.text().find(" IN (") != std::string::npos);
    for (auto const& b : ids.binds())
    {
        REQUIRE(ids.text().find(":" + b.name) != std::string::npos);
    }
    REQUIRE(ids.identifiers().size() == 1);

    auto names = db::sql::in_(std::vector<int64_t> { 4 }, db::identifier_parts{"t", "id"}).to_fragment();
    REQUIRE(names.identifiers().size() == 1);
    REQUIRE(names.identifiers()[0].parts == db::identifier_parts{"t", "id"});
    REQUIRE(names.binds().size() == 1);
}

TEST_CASE("db(sql): is_null/is_not_null build null checks", "[db][sql]")
{
    auto null_f = db::sql::is_null(db::identifier_parts{"state"}).to_fragment();
    REQUIRE(null_f.identifiers().size() == 1);
    REQUIRE(null_f.binds().empty());
    REQUIRE(null_f.text() == "{" + null_f.identifiers()[0].name + "} IS NULL");

    auto not_null = db::sql::is_not_null(db::identifier_parts{"t", "state"}).to_fragment();
    REQUIRE(not_null.identifiers().size() == 1);
    REQUIRE(not_null.identifiers()[0].parts == db::identifier_parts{"t", "state"});
    REQUIRE(not_null.text() == "{" + not_null.identifiers()[0].name + "} IS NOT NULL");

    // 两个条件占位名互不冲突，可直接 and_ 合并
    auto both = db::sql::and_({ db::sql::is_null(db::identifier_parts{"state"}),
                                db::sql::is_not_null(db::identifier_parts{"t", "state"}) })
                    .to_fragment();
    REQUIRE(both.identifiers().size() == 2);
    REQUIRE(both.identifiers()[0].name != both.identifiers()[1].name);
    REQUIRE(both.text().find(" IS NULL") != std::string::npos);
    REQUIRE(both.text().find(" IS NOT NULL") != std::string::npos);
}

TEST_CASE("db(sql): escape_like escapes wildcards and escape char", "[db][sql]")
{
    REQUIRE(db::sql::escape_like("") == "");
    REQUIRE(db::sql::escape_like("abc") == "abc");
    REQUIRE(db::sql::escape_like("a%b_c") == "a~%b~_c");
    REQUIRE(db::sql::escape_like("a~b") == "a~~b");
    REQUIRE(db::sql::escape_like("a%b", '|') == "a|%b");
    REQUIRE(db::sql::escape_like("a|b", '|') == "a||b");
    REQUIRE(db::sql::escape_like("a_b", '|') == "a|_b");
}

TEST_CASE("db(sql): like binds pattern and emits ESCAPE", "[db][sql]")
{
    auto f = db::sql::like(db::sql::escape_like("k_w%"), db::identifier_parts{"name"}).to_fragment();
    REQUIRE(f.binds().size() == 1);
    REQUIRE(f.identifiers().size() == 1);
    REQUIRE(f.binds()[0].name.rfind("v_", 0) == 0);
    REQUIRE(f.identifiers()[0].parts == db::identifier_parts{"name"});
    REQUIRE(f.text() == "{" + f.identifiers()[0].name + "} LIKE :" + f.binds()[0].name + " ESCAPE '~'");

    auto qualified = db::sql::like("kw%", db::identifier_parts{"t", "name"}).to_fragment();
    REQUIRE(qualified.identifiers()[0].parts == db::identifier_parts{"t", "name"});
    REQUIRE(qualified.binds().size() == 1);

    // 自定义转义符：ESCAPE 子句与 pattern 转义必须一致
    auto pipe = db::sql::like(db::sql::escape_like("k_w", '|') + "%",
                              db::identifier_parts{"name"}, '|')
                    .to_fragment();
    REQUIRE(pipe.text() == "{" + pipe.identifiers()[0].name + "} LIKE :" + pipe.binds()[0].name
                               + " ESCAPE '|'");
    REQUIRE(pipe.binds().size() == 1);

    // 非法转义符：破坏 SQL 字面量的 ' 与 \，以及不可见字符
    REQUIRE_THROWS_AS(db::sql::like("a", db::identifier_parts{"c"}, '\''),
                      std::invalid_argument);
    REQUIRE_THROWS_AS(db::sql::like("a", db::identifier_parts{"c"}, '\\'),
                      std::invalid_argument);
    REQUIRE_THROWS_AS(db::sql::like("a", db::identifier_parts{"c"}, '\n'),
                      std::invalid_argument);
    REQUIRE_THROWS_AS(db::sql::like("a", db::identifier_parts{"c"}, '\0'),
                      std::invalid_argument);
}

TEST_CASE("db(sql): literal LIKE modes escape values and add wildcards", "[db][sql]")
{
    auto c = db::sql::like("50% off", db::identifier_parts{"title"}, db::sql::like_mode::contains)
                 .to_fragment();
    REQUIRE(c.text() == "{" + c.identifiers()[0].name + "} LIKE :" + c.binds()[0].name + " ESCAPE '~'");
    REQUIRE(fmt_param(c.binds()[0].value) == "'%50~% off%'");

    auto p = db::sql::like("k_w", db::identifier_parts{"title"}, db::sql::like_mode::prefix)
                 .to_fragment();
    REQUIRE(fmt_param(p.binds()[0].value) == "'k~_w%'");

    auto s = db::sql::like("k_w", db::identifier_parts{"title"}, db::sql::like_mode::suffix)
                 .to_fragment();
    REQUIRE(fmt_param(s.binds()[0].value) == "'%k~_w'");

    // not_like 与 expr 目标形式同样覆盖。
    auto n = db::sql::not_like("k_w", db::sql::col(db::identifier_parts{"title"}), db::sql::like_mode::prefix)
                 .to_fragment();
    REQUIRE(n.text().find(" NOT LIKE ") != std::string::npos);
    REQUIRE(fmt_param(n.binds()[0].value) == "'k~_w%'");

    // 转义符固定为 like_escape；需要自定义时走 raw pattern 重载。
    REQUIRE(c.text().find(" ESCAPE '~'") != std::string::npos);
}

TEST_CASE("db(sql): bind_ident accepts dotted strings via implicit conversion", "[db][sql]")
{
    db::fragment f { "{a}.{b}" };
    f.bind_ident("t.state");
    REQUIRE(f.identifiers().size() == 1);
    REQUIRE(f.identifiers()[0].name.empty());
    REQUIRE(f.identifiers()[0].parts == db::identifier_parts{"t", "state"});

    db::fragment g { "{c} LIKE :v" };
    g.bind_ident("c", "t.name");
    g.bind("v", std::string("kw"));
    REQUIRE(g.identifiers().size() == 1);
    REQUIRE(g.identifiers()[0].name == "c");
    REQUIRE(g.identifiers()[0].parts == db::identifier_parts{"t", "name"});
    REQUIRE(g.binds().size() == 1);

    // 无点号时与单段等价
    db::fragment h { "{a}" };
    h.bind_ident("state");
    REQUIRE(h.identifiers()[0].parts == db::identifier_parts{"state"});

    // 畸形输入：空段 / 空串 / 空白，一律 invalid_identifier
    REQUIRE_THROWS_AS(db::fragment { "{}" }.bind_ident("bad name"), db::db_exception);
    REQUIRE_THROWS_AS(db::fragment { "{}" }.bind_ident("t."), db::db_exception);
    REQUIRE_THROWS_AS(db::fragment { "{}" }.bind_ident(".t"), db::db_exception);
    REQUIRE_THROWS_AS(db::fragment { "{}" }.bind_ident("t..u"), db::db_exception);
    REQUIRE_THROWS_AS(db::fragment { "{}" }.bind_ident(""), db::db_exception);
    REQUIRE_THROWS_AS((void)db::bind_ident("t."), db::db_exception);
    REQUIRE_THROWS_AS((void)db::bind_ident("c", ".t"), db::db_exception);

    auto positional = db::bind_ident("t.col");
    REQUIRE(positional.name.empty());
    REQUIRE(positional.parts == db::identifier_parts{"t", "col"});
    auto named = db::bind_ident("c", "t.col");
    REQUIRE(named.name == "c");
    REQUIRE(named.parts == db::identifier_parts{"t", "col"});
}

TEST_CASE("db(sql): identifier_parts dotted and list construction", "[db][sql]")
{
    auto dotted = db::identifier_parts("t.user");
    REQUIRE(dotted == db::identifier_parts{"t", "user"});
    REQUIRE(dotted.size() == 2);
    REQUIRE(!dotted.empty());
    REQUIRE(dotted[0] == "t");
    REQUIRE(dotted[1] == "user");

    auto list = db::identifier_parts { "t", "user" };
    REQUIRE(list == dotted);
    REQUIRE(!(list != dotted));

    // 单段点分与列表形式等价
    REQUIRE(db::identifier_parts("col") == db::identifier_parts{"col"});

    // 段列表不拆点号：点号在段里非法，绑定时报错
    auto literal = db::identifier_parts { "t.user" };
    REQUIRE(literal.size() == 1);
    REQUIRE_THROWS_AS((void)db::bind_ident(literal), db::db_exception);

    // 点分构造的畸形输入：构造时即抛
    REQUIRE_THROWS_AS((void)db::identifier_parts("t."), db::db_exception);
    REQUIRE_THROWS_AS((void)db::identifier_parts(".t"), db::db_exception);
    REQUIRE_THROWS_AS((void)db::identifier_parts("t..u"), db::db_exception);
    REQUIRE_THROWS_AS((void)db::identifier_parts(""), db::db_exception);

    // 空对象与只读访问
    db::identifier_parts none;
    REQUIRE(none.empty());
    for (auto const& part : dotted)
    {
        REQUIRE(!part.empty());
    }
}

TEST_CASE("db(sql): order_clause builds single-key order fragments", "[db][sql]")
{
    auto asc = db::sql::order_clause(db::identifier_parts{"t", "create_time"});
    REQUIRE(asc.identifiers().size() == 1);
    REQUIRE(asc.binds().empty());
    REQUIRE(asc.text() == "{" + asc.identifiers()[0].name + "}");
    REQUIRE(asc.identifiers()[0].parts == db::identifier_parts{"t", "create_time"});

    auto desc = db::sql::order_clause(db::identifier_parts{"id"}, true);
    REQUIRE(desc.text() == "{" + desc.identifiers()[0].name + "} DESC");

    // 多列排序：前缀与分隔由调用方组合
    auto multi = db::fragment { " ORDER BY " }
                 + db::sql::join(", ", std::vector<db::fragment> { asc, desc });
    REQUIRE(multi.text() == " ORDER BY {" + asc.identifiers()[0].name + "}, {"
                                + desc.identifiers()[0].name + "} DESC");
    REQUIRE(multi.identifiers().size() == 2);
}

TEST_CASE("db(sql): order_by builds full order clause", "[db][sql]")
{
    REQUIRE(db::sql::order_by({}).empty());

    // 排序键可直接传点分字符串（identifier_parts 隐式转换），也可显式分段
    auto clause = db::sql::order_by({
        { db::identifier_parts{"t", "a"} },
        { "t.b", true },
    });
    REQUIRE(clause.identifiers().size() == 2);
    REQUIRE(clause.binds().empty());
    REQUIRE(clause.text() == " ORDER BY {" + clause.identifiers()[0].name + "}, {"
                                 + clause.identifiers()[1].name + "} DESC");
    REQUIRE(clause.identifiers()[0].parts == db::identifier_parts{"t", "a"});
    REQUIRE(clause.identifiers()[1].parts == db::identifier_parts{"t", "b"});

    // 链式追加与聚合初始化产出同构片段（占位名各自唯一，不能比较全文）
    auto chained = db::sql::order_by(
        db::sql::order_keys {}.add("t.a").add("t.b", true));
    REQUIRE(chained.identifiers().size() == 2);
    REQUIRE(chained.identifiers()[0].parts == db::identifier_parts{"t", "a"});
    REQUIRE(chained.identifiers()[1].parts == db::identifier_parts{"t", "b"});
    REQUIRE(chained.text() == " ORDER BY {" + chained.identifiers()[0].name + "}, {"
                                 + chained.identifiers()[1].name + "} DESC");
}

TEST_CASE("db(sql): and_/or_ combine expressions and skip empties", "[db][sql]")
{
    auto a = db::sql::eq(1, db::identifier_parts{"a"});
    auto b = db::sql::eq(2, db::identifier_parts{"b"});
    db::sql::expr nil;

    // 空条件被跳过；只剩一个时原样返回（不加括号）。
    auto one = db::sql::and_({ nil, a, nil });
    REQUIRE(one.node() == a.node());
    REQUIRE(one.to_fragment().binds().size() == 1);

    auto both = db::sql::and_({ a, nil, b }).to_fragment();
    REQUIRE(both.text().rfind("(", 0) == 0);
    REQUIRE(both.text().back() == ')');
    REQUIRE(both.text().find(" AND ") != std::string::npos);
    REQUIRE(both.binds().size() == 2);
    REQUIRE(both.identifiers().size() == 2);

    auto either = db::sql::or_({ a, b }).to_fragment();
    REQUIRE(either.text().find(" OR ") != std::string::npos);
    REQUIRE(either.binds().size() == 2);

    REQUIRE(db::sql::and_({ nil, nil }).empty());
    REQUIRE(db::sql::or_({ nil, nil }).empty());

    // 同一表达式复用两次是安全的：占位名在渲染期分别生成。
    auto dup = db::sql::and_({ a, a }).to_fragment();
    REQUIRE(dup.binds().size() == 2);
    REQUIRE(dup.binds()[0].name != dup.binds()[1].name);
}

TEST_CASE("db(sql): && and || operators combine conditions", "[db][sql]")
{
    auto a = db::sql::eq(1, db::identifier_parts{"a"});
    auto b = db::sql::eq(2, db::identifier_parts{"b"});
    auto c = db::sql::eq(3, db::identifier_parts{"c"});
    db::sql::expr nil;

    // 空条件 && 条件 → 只有该条件（逻辑组合会跳过空项）。
    REQUIRE((nil && a).node() == a.node());

    auto and_text = (a && b).to_fragment();
    REQUIRE(and_text.text().find(" AND ") != std::string::npos);
    REQUIRE(and_text.binds().size() == 2);

    auto or_text = (a || b).to_fragment();
    REQUIRE(or_text.text().find(" OR ") != std::string::npos);
    REQUIRE(or_text.binds().size() == 2);

    // && 优先级高于 ||：a && b || c 等价于 (a && b) || c。
    auto nested = (a && b || c).to_fragment();
    REQUIRE(nested.text().find(" OR ") != std::string::npos);
    REQUIRE(nested.text().find(" AND ") != std::string::npos);
    REQUIRE(nested.text().rfind("((", 0) == 0);
    REQUIRE(nested.binds().size() == 3);

    // 两侧都求值，与 and_/or_ 一样只做结构化组合。
    REQUIRE_FALSE((a && a).empty());
}

TEST_CASE("db(sql): values_clause builds a bulk insert fragment", "[db][sql]")
{
    using row = std::tuple<int64_t, int64_t, std::string>;

    auto empty = db::sql::values_clause(
        std::vector<row> {}, db::identifier_parts{"point_id"}, db::identifier_parts{"image_id"},
        db::identifier_parts{"reason"});
    REQUIRE(empty.empty());
    REQUIRE(empty.text().empty());
    REQUIRE(empty.binds().empty());
    REQUIRE(empty.identifiers().empty());

    std::vector<row> rows { { 1, 100, "src" }, { 2, 200, "dst" } };
    auto frag = db::sql::values_clause(
        rows, db::identifier_parts{"point_id"}, db::identifier_parts{"image_id"}, db::identifier_parts{"reason"});

    REQUIRE(frag.text().rfind("({col_", 0) == 0);
    REQUIRE(frag.text().find(") VALUES (") != std::string::npos);
    REQUIRE(frag.text().find("), (") != std::string::npos);
    REQUIRE(frag.identifiers().size() == 3);
    REQUIRE(frag.identifiers()[0].parts == db::identifier_parts{"point_id"});
    REQUIRE(frag.identifiers()[1].parts == db::identifier_parts{"image_id"});
    REQUIRE(frag.identifiers()[2].parts == db::identifier_parts{"reason"});
    REQUIRE(frag.binds().size() == 6); // 2 行 × 3 列

    std::vector<std::string> values;
    for (auto const& b : frag.binds())
    {
        REQUIRE(b.name.rfind("v_", 0) == 0);
        values.push_back(fmt_param(b.value));
    }
    REQUIRE(values == std::vector<std::string> { "1", "100", "'src'", "2", "200", "'dst'" });

    for (std::size_t i = 0; i < frag.binds().size(); ++i)
    {
        for (std::size_t j = i + 1; j < frag.binds().size(); ++j)
        {
            REQUIRE(frag.binds()[i].name != frag.binds()[j].name);
        }
    }
    for (std::size_t i = 0; i < frag.identifiers().size(); ++i)
    {
        for (std::size_t j = i + 1; j < frag.identifiers().size(); ++j)
        {
            REQUIRE(frag.identifiers()[i].name != frag.identifiers()[j].name);
        }
    }

    // 文本里的值占位符按行优先顺序出现，与 binds() 顺序一致。
    std::size_t pos = 0;
    for (auto const& b : frag.binds())
    {
        auto const token = ":" + b.name;
        pos = frag.text().find(token, pos);
        REQUIRE(pos != std::string::npos);
        pos += token.size();
    }
    // 标识符占位符按列顺序出现。
    pos = 0;
    for (auto const& ident : frag.identifiers())
    {
        auto const token = "{" + ident.name + "}";
        pos = frag.text().find(token, pos);
        REQUIRE(pos != std::string::npos);
        pos += token.size();
    }

    // 与 INSERT 前缀合并后，文本和参数一起保留。
    auto ins = db::fragment { "INSERT INTO t" } + frag;
    REQUIRE(ins.text().rfind("INSERT INTO t(", 0) == 0);
    REQUIRE(ins.binds().size() == frag.binds().size());
    REQUIRE(ins.identifiers().size() == frag.identifiers().size());

    // 跨调用也不会复用名字，便于多个片段合并。
    auto again = db::sql::values_clause(
        rows, db::identifier_parts{"point_id"}, db::identifier_parts{"image_id"}, db::identifier_parts{"reason"});
    REQUIRE(again.binds()[0].name != frag.binds()[0].name);
    REQUIRE(again.identifiers()[0].name != frag.identifiers()[0].name);
}

TEST_CASE("db(sql): values_clause handles qualified names and generic row ranges", "[db][sql]")
{
    using db::fragment;

    auto single = db::sql::values_clause(
        std::vector<std::tuple<int64_t>> { { 7 } }, db::identifier_parts{"id"});
    REQUIRE(single.text().find("(") == 0);
    REQUIRE(single.text().find(") VALUES (") != std::string::npos);
    REQUIRE(single.identifiers().size() == 1);
    REQUIRE(single.identifiers()[0].parts == db::identifier_parts{"id"});
    REQUIRE(single.binds().size() == 1);
    REQUIRE(fmt_param(single.binds()[0].value) == "7");

    // 每列的标识符由 identifier_parts 显式给出，可以是多段限定名。
    auto qual = db::sql::values_clause(
        std::vector<std::tuple<int, int>> { { 1, 2 } },
        db::identifier_parts{"t", "a"}, db::identifier_parts{"t", "b"});
    REQUIRE(qual.identifiers().size() == 2);
    REQUIRE(qual.identifiers()[0].parts == db::identifier_parts{"t", "a"});
    REQUIRE(qual.identifiers()[1].parts == db::identifier_parts{"t", "b"});
    REQUIRE(qual.binds().size() == 2);
    REQUIRE(fmt_param(qual.binds()[0].value) == "1");
    REQUIRE(fmt_param(qual.binds()[1].value) == "2");

    // Rows 不限于 std::vector。
    std::array<std::tuple<int64_t>, 2> arr { std::tuple<int64_t> { 3 }, std::tuple<int64_t> { 4 } };
    auto from_array = db::sql::values_clause(arr, db::identifier_parts{"id"});
    REQUIRE(from_array.binds().size() == 2);
    REQUIRE(fmt_param(from_array.binds()[0].value) == "3");
    REQUIRE(fmt_param(from_array.binds()[1].value) == "4");
}

TEST_CASE("db(sql): values_clause binds NULL and validates identifiers", "[db][sql]")
{
    using nullable = std::tuple<std::optional<int64_t>, std::string_view>;
    std::vector<nullable> rows { { std::nullopt, "a" }, { int64_t { 3 }, "b" } };
    auto frag = db::sql::values_clause(
        rows, db::identifier_parts{"v"}, db::identifier_parts{"s"});
    REQUIRE(fmt_param(frag.binds()[0].value) == "NULL");
    REQUIRE(fmt_param(frag.binds()[1].value) == "'a'");
    REQUIRE(fmt_param(frag.binds()[2].value) == "3");
    REQUIRE(fmt_param(frag.binds()[3].value) == "'b'");

    try
    {
        (void)db::sql::values_clause(
            std::vector<std::tuple<int>> { { 1 } }, db::identifier_parts{"bad name"});
        FAIL("values_clause must reject invalid identifiers");
    }
    catch (db::db_exception const& e)
    {
        REQUIRE(e.code() == db::make_error_code(db::error::invalid_identifier));
    }
}

TEST_CASE("db(sql): bind_ident validates through the shared identifier type", "[db][sql]")
{
    using db::fragment;

    // identifier_parts 已升级为自定义类：支持点分字符串与段列表两种构造，
    // 不再是 std::vector<std::string> 的别名，但绑定侧 API 形态不变。
    STATIC_REQUIRE(!std::is_same_v<db::identifier_parts, std::vector<std::string>>);
    STATIC_REQUIRE(std::is_default_constructible_v<db::identifier_parts>);
    STATIC_REQUIRE(std::is_same_v<decltype(db::identifier_arg::parts), db::identifier_parts>);

    auto parts = db::identifier_parts{"t", "user"};
    REQUIRE(parts == db::identifier_parts{ "t", "user" });

    auto free = db::bind_ident(db::identifier_parts{"t", "user"});
    REQUIRE(free.name.empty());
    REQUIRE(free.parts == db::identifier_parts{"t", "user"});

    auto free_named = db::bind_ident("c", db::identifier_parts{"t", "user"});
    REQUIRE(free_named.name == "c");
    REQUIRE(free_named.parts == db::identifier_parts{"t", "user"});

    // braced-init 可直接喂给 identifier_parts 参数（省略类型名）
    auto shorthand = db::bind_ident("c", { "t", "user" });
    REQUIRE(shorthand.parts == free.parts);
    auto shorthand_pos = db::bind_ident({ "t", "user" });
    REQUIRE(shorthand_pos.parts == free.parts);

    auto made = db::identifier_arg("c", { "t", "user" });
    REQUIRE(made.name == "c");
    REQUIRE(made.is_named());
    REQUIRE(made.parts == db::identifier_parts{"t", "user"});
    REQUIRE(!free.is_named());

    // 构造即校验：段非法在 identifier_arg 构造时即抛，不再有独立工厂。
    try
    {
        (void)db::identifier_arg("c", { "bad name" });
        FAIL("identifier_arg must validate at construction");
    }
    catch (db::db_exception const& e)
    {
        REQUIRE(e.code() == db::make_error_code(db::error::invalid_identifier));
    }

    fragment member;
    member.bind_ident(db::identifier_parts{"t", "user"});
    REQUIRE(member.identifiers()[0].parts == free.parts);

    auto cond = db::sql::eq(1, db::identifier_parts{"t", "user"}).to_fragment();
    REQUIRE(cond.identifiers()[0].parts == free.parts);

    try
    {
        (void)db::bind_ident(db::identifier_parts{"bad name"});
        FAIL("bind_ident must reject invalid identifiers at construction");
    }
    catch (db::db_exception const& e)
    {
        REQUIRE(e.code() == db::make_error_code(db::error::invalid_identifier));
    }

    try
    {
        (void)db::bind_ident("c", db::identifier_parts{"1bad"});
        FAIL("bind_ident must reject invalid identifiers at construction");
    }
    catch (db::db_exception const& e)
    {
        REQUIRE(e.code() == db::make_error_code(db::error::invalid_identifier));
    }
}

TEST_CASE("db(sql): cmp builds comparison conditions", "[db][sql]")
{
    auto eq = db::sql::cmp(db::sql::cmp_op::eq, 1, db::identifier_parts{"a"}).to_fragment();
    auto ne = db::sql::cmp(db::sql::cmp_op::ne, 2, db::identifier_parts{"a"}).to_fragment();
    auto lt = db::sql::cmp(db::sql::cmp_op::lt, 3, db::identifier_parts{"a"}).to_fragment();
    auto le = db::sql::cmp(db::sql::cmp_op::le, 4, db::identifier_parts{"a"}).to_fragment();
    auto gt = db::sql::cmp(db::sql::cmp_op::gt, 5, db::identifier_parts{"a"}).to_fragment();
    auto ge = db::sql::cmp(db::sql::cmp_op::ge, 6, db::identifier_parts{"a"}).to_fragment();

    REQUIRE(eq.text().find(" = :") != std::string::npos);
    REQUIRE(ne.text().find(" <> :") != std::string::npos);
    REQUIRE(lt.text().find(" < :") != std::string::npos);
    REQUIRE(le.text().find(" <= :") != std::string::npos);
    REQUIRE(gt.text().find(" > :") != std::string::npos);
    REQUIRE(ge.text().find(" >= :") != std::string::npos);

    std::vector<db::fragment> all { eq, ne, lt, le, gt, ge };
    for (auto const& q : all)
    {
        REQUIRE(q.binds().size() == 1);
        REQUIRE(q.identifiers().size() == 1);
        REQUIRE(q.identifiers()[0].parts == db::identifier_parts{"a"});
    }
    REQUIRE(eq.binds()[0].name != ne.binds()[0].name);
    REQUIRE(eq.identifiers()[0].name != ne.identifiers()[0].name);

    // 非法标识符在渲染期（生成 `{col}` 绑定时）报错，不在构造期。
    REQUIRE_THROWS_AS(
        db::sql::cmp(db::sql::cmp_op::gt, 1, db::identifier_parts{"bad name"}).to_fragment(),
        db::db_exception);
}

TEST_CASE("db(sql): named comparison operators mirror cmp", "[db][sql]")
{
    auto a = db::sql::col(db::identifier_parts{"a"});
    auto b = db::sql::col(db::identifier_parts{"b"});

    REQUIRE(db::sql::eq(a, b).to_fragment().text().find(" = ") != std::string::npos);
    REQUIRE(db::sql::ne(a, b).to_fragment().text().find(" <> ") != std::string::npos);
    REQUIRE(db::sql::lt(a, b).to_fragment().text().find(" < ") != std::string::npos);
    REQUIRE(db::sql::le(a, b).to_fragment().text().find(" <= ") != std::string::npos);
    REQUIRE(db::sql::gt(a, b).to_fragment().text().find(" > ") != std::string::npos);
    REQUIRE(db::sql::ge(a, b).to_fragment().text().find(" >= ") != std::string::npos);

    // 值 + 列：值走绑定，列按方言引用。
    auto bound = db::sql::ge(5, db::identifier_parts{"age"}).to_fragment();
    REQUIRE(bound.text().find(" >= :") != std::string::npos);
    REQUIRE(bound.binds().size() == 1);
    REQUIRE(bound.identifiers().size() == 1);
    REQUIRE(bound.identifiers()[0].parts == db::identifier_parts{"age"});
}

TEST_CASE("db(sql): and_/or_ accept runtime expression sequences", "[db][sql]")
{
    std::vector<db::sql::expr> conds;
    conds.push_back(db::sql::eq(1, db::identifier_parts{"a"}));
    conds.push_back(db::sql::expr {}); // 空条件跳过
    conds.push_back(db::sql::eq(2, db::identifier_parts{"b"}));

    auto both = db::sql::and_(conds).to_fragment();
    REQUIRE(both.text().find(" AND ") != std::string::npos);
    REQUIRE(both.binds().size() == 2);
    REQUIRE(both.identifiers().size() == 2);

    auto any = db::sql::or_(conds).to_fragment();
    REQUIRE(any.text().find(" OR ") != std::string::npos);

    // 空序列 → 空表达式（不产生悬空的 AND / OR）。
    REQUIRE(db::sql::and_(std::vector<db::sql::expr> {}).empty());
    REQUIRE(db::sql::or_(std::vector<db::sql::expr> {}).empty());

    // 单个非空条件原样返回，不加括号。
    auto one = db::sql::and_(std::vector<db::sql::expr> { conds[0] });
    REQUIRE(one.node() == conds[0].node());
}

TEST_CASE("db(sql): list-shaped builders accept variadic expressions", "[db][sql]")
{
    auto a = db::sql::col(db::identifier_parts{"a"});
    auto b = db::sql::col(db::identifier_parts{"b"});

    // 函数参数直接列出，不必套 `{ }`。
    REQUIRE(db::sql::func("LOWER", a).to_fragment().text().rfind("LOWER(", 0) == 0);
    // 无参函数仍走 initializer_list 版本。
    REQUIRE(db::sql::func("NOW", {}).to_fragment().text() == "NOW()");

    // coalesce / concat 同形。
    REQUIRE(db::sql::coalesce(a, b).to_fragment().text().rfind("COALESCE(", 0) == 0);
    REQUIRE(db::sql::concat(a, b).to_fragment().text().rfind("CONCAT(", 0) == 0);

    // and_ / or_ 直接列条件；单项原样返回，不加括号。
    REQUIRE(db::sql::and_(a, b).to_fragment().text().find(" AND ") != std::string::npos);
    REQUIRE(db::sql::or_(a, b).to_fragment().text().find(" OR ") != std::string::npos);
    REQUIRE(db::sql::and_(a).node() == a.node());

    // in_ / not_in 直接列元素；每个元素单独绑定（占位名渲染期生成，两次渲染文本不可逐字比较）。
    auto in_direct = db::sql::in_(a, db::sql::val(1), db::sql::val(2)).to_fragment();
    REQUIRE(in_direct.text().find(" IN (") != std::string::npos);
    REQUIRE(in_direct.binds().size() == 2);
    REQUIRE(db::sql::not_in(a, db::sql::val(1)).to_fragment().binds().size() == 1);
}

TEST_CASE("db(sql): expr builds columns, literals, functions and aggregates", "[db][sql]")
{
    auto col = db::sql::col(db::identifier_parts{"a"});
    REQUIRE_FALSE(col.empty());
    REQUIRE(col.to_fragment().identifiers().size() == 1);

    auto val = db::sql::val(5);
    auto cond = db::sql::eq(col, val);
    auto cond_frag = cond.to_fragment();
    REQUIRE(cond_frag.text().find(" = :") != std::string::npos);
    REQUIRE(cond_frag.binds().size() == 1);
    REQUIRE(cond_frag.identifiers().size() == 1);

    REQUIRE(db::sql::count().to_fragment().text() == "COUNT(*)");
    REQUIRE(db::sql::count(col).to_fragment().text().rfind("COUNT(", 0) == 0);
    REQUIRE(db::sql::sum(col).to_fragment().text().rfind("SUM(", 0) == 0);
    REQUIRE(db::sql::avg(col).to_fragment().text().rfind("AVG(", 0) == 0);
    REQUIRE(db::sql::min(col).to_fragment().text().rfind("MIN(", 0) == 0);
    REQUIRE(db::sql::max(col).to_fragment().text().rfind("MAX(", 0) == 0);

    REQUIRE(db::sql::raw("NOW()").to_fragment().text() == "NOW()");

    auto co = db::sql::coalesce({ col, db::sql::val(0) });
    REQUIRE(co.to_fragment().text().rfind("COALESCE(", 0) == 0);
    REQUIRE(co.to_fragment().binds().size() == 1);

    auto casted = db::sql::cast(col, "DECIMAL(10,2)");
    REQUIRE(casted.to_fragment().text().find(" AS DECIMAL(10,2)") != std::string::npos);

    // 非标识符形态的函数名 / 类型名被拒绝。
    REQUIRE_THROWS_AS(db::sql::func("bad name", {}), std::invalid_argument);
    REQUIRE_THROWS_AS(db::sql::cast(col, "DECIMAL(10,2); DROP"), std::invalid_argument);
}

TEST_CASE("db(sql): arithmetic, CASE and scalar subqueries stay structured", "[db][sql]")
{
    auto fx = make_fixture();
    run(
        [&](net::any_io_executor ex) -> net::awaitable<void>
        {
            auto sess = co_await db::session::connect(ex, fx.name, "");

            auto qty = db::sql::col(db::identifier_parts{"qty"});
            auto price = db::sql::col(db::identifier_parts{"price"});

            auto total = db::sql::add(qty, db::sql::mul(price, db::sql::val(2)));
            auto size = db::sql::case_when(
                { { db::sql::cmp(db::sql::cmp_op::gt, qty, db::sql::val(10)), db::sql::val(std::string("big")) } },
                db::sql::val(std::string("small")));
            auto n = db::sql::subquery(
                db::sql::select().column(db::sql::count()).from(db::identifier_parts{"t"}).build());

            co_await sess.query(db::sql::select()
                                    .column(total, "total")
                                    .column(size, "size")
                                    .column(n, "n")
                                    .from(db::identifier_parts{"items"})
                                    .build());

            auto const& sql = fx.rec->prepared[0];
            REQUIRE(sql.find("(\"qty\" + (\"price\" * ?)) AS \"total\"") != std::string::npos);
            REQUIRE(sql.find("(CASE WHEN (\"qty\" > ?) THEN ? ELSE ? END) AS \"size\"") != std::string::npos);
            REQUIRE(sql.find("(SELECT COUNT(*) FROM \"t\") AS \"n\"") != std::string::npos);
            REQUIRE(fmt_params(fx.rec->executed[0])
                    == std::vector<std::string> { "2", "10", "'big'", "'small'" });
        });
}

TEST_CASE("db(sql): bitwise expressions render, bind and compose", "[db][sql]")
{
    auto fx = make_fixture();
    run(
        [&](net::any_io_executor ex) -> net::awaitable<void>
        {
            auto sess = co_await db::session::connect(ex, fx.name, "");

            auto a = db::sql::col(db::identifier_parts{"a"});
            auto all = db::sql::select()
                           .column(db::sql::bit_and(a, 6), "band")
                           .column(db::sql::bit_or(a, 6), "bor")
                           .column(db::sql::bit_xor(a, 6), "bxor")
                           .column(db::sql::bit_not(a), "bnot")
                           .column(db::sql::shift_left(a, 2), "shl")
                           .column(db::sql::shift_right(a, 2), "shr")
                           .from(db::identifier_parts{"t"})
                           .build();
            co_await sess.query(all);
            REQUIRE(fx.rec->prepared[0]
                    == "SELECT (\"a\" & ?) AS \"band\", (\"a\" | ?) AS \"bor\", (\"a\" ^ ?) AS \"bxor\", "
                       "(~ \"a\") AS \"bnot\", (\"a\" << ?) AS \"shl\", (\"a\" >> ?) AS \"shr\" FROM \"t\"");
            REQUIRE(fmt_params(fx.rec->executed[0])
                    == std::vector<std::string> { "6", "6", "6", "2", "2" });

            // 运算符 / 操作数便捷重载（expr 与值混写），以及按位测试条件。
            auto perms = db::sql::col(db::identifier_parts{"m", "perms"});
            bool with_annotate = true;
            bool with_review = false;
            auto mask = with_annotate && with_review ? 3 : (with_annotate ? 1 : 2);
            auto combined = (perms & mask) | (db::sql::col(db::identifier_parts{"m", "flags"}) << 1);
            auto cond = db::sql::bit_test(perms, mask);
            co_await sess.query(db::sql::select()
                                    .column(combined, "bits")
                                    .from(db::identifier_parts{"m"})
                                    .where(db::sql::and_(cond, db::sql::eq(1, db::identifier_parts{"m", "id"})))
                                    .build());
            REQUIRE(fx.rec->prepared[1]
                    == "SELECT ((\"m\".\"perms\" & ?) | (\"m\".\"flags\" << ?)) AS \"bits\" FROM \"m\" "
                       "WHERE ((\"m\".\"perms\" & ?) <> ? AND \"m\".\"id\" = ?)");
            REQUIRE(fmt_params(fx.rec->executed[1])
                    == std::vector<std::string> { "1", "1", "1", "0", "1" });

            // 反向操作数：值与列（expr）都可放在运算符两侧。
            auto reversed = db::sql::select()
                                .column(5 ^ a, "r")
                                .from(db::identifier_parts{"t"})
                                .build();
            REQUIRE(sess.render(reversed) == "SELECT (? ^ \"a\") AS \"r\" FROM \"t\"");

            // 运算符写法的其余形态：~ / >> / 值在左侧的 |。
            auto ops = db::sql::select()
                           .column((~a) >> 1, "r")
                           .column(1 | a, "l")
                           .from(db::identifier_parts{"t"})
                           .build();
            REQUIRE(sess.render(ops) == "SELECT ((~ \"a\") >> ?) AS \"r\", (? | \"a\") AS \"l\" FROM \"t\"");
        });
}

TEST_CASE("db(sql): bitwise expressions follow dialect syntax", "[db][sql]")
{
#if HTTPLIB_TEST_DATABASE_SQLITE
    {
        auto fx = make_fixture({}, &db::detail::sqlite_sql_dialect());
        run(
            [&](net::any_io_executor ex) -> net::awaitable<void>
            {
                auto sess = co_await db::session::connect(ex, fx.name, "");
                auto a = db::sql::col(db::identifier_parts{"a"});
                auto st = db::sql::select()
                              .column(db::sql::bit_xor(a, 6), "x")
                              .from(db::identifier_parts{"t"})
                              .build();
                co_await sess.query(st);
                // SQLite 没有 `^`：展开成 (a | b) - (a & b)，两个占位各出现两次。
                REQUIRE(fx.rec->prepared[0] == "SELECT ((\"a\" | ?) - (\"a\" & ?)) AS \"x\" FROM \"t\"");
                REQUIRE(fmt_params(fx.rec->executed[0]) == std::vector<std::string> { "6", "6" });

                // 嵌套 XOR 仍保持正确括号与参数顺序。
                auto nested = db::sql::select()
                                  .column(db::sql::bit_xor(db::sql::bit_xor(a, 1), 2), "y")
                                  .from(db::identifier_parts{"t"})
                                  .build();
                co_await sess.query(nested);
                REQUIRE(fx.rec->prepared[1]
                        == "SELECT ((((\"a\" | ?) - (\"a\" & ?)) | ?) - (((\"a\" | ?) - (\"a\" & ?)) & ?)) AS \"y\" "
                           "FROM \"t\"");
                REQUIRE(fmt_params(fx.rec->executed[1])
                        == std::vector<std::string> { "1", "1", "2", "1", "1", "2" });

                // wrap() 进来的位置绑定片段也会随 XOR 展开按出现次数补齐参数。
                db::fragment left_pos { ":p" };
                left_pos.bind(6);
                db::fragment right_pos { ":q" };
                right_pos.bind(3);
                auto wrapped = db::sql::select()
                                   .column(db::sql::bit_xor(db::sql::wrap(left_pos), db::sql::wrap(right_pos)), "w")
                                   .from(db::identifier_parts{"t"})
                                   .build();
                co_await sess.query(wrapped);
                REQUIRE(fx.rec->prepared[2] == "SELECT ((? | ?) - (? & ?)) AS \"w\" FROM \"t\"");
                REQUIRE(fmt_params(fx.rec->executed[2]) == std::vector<std::string> { "6", "3", "6", "3" });
            });
    }
#else
    SKIP("requires HTTPLIB_ENABLED_DATABASE_SQLITE");
#endif

#if HTTPLIB_TEST_DATABASE_ODBC
    {
        auto fx = make_fixture({}, &db::detail::odbc_sql_dialect());
        run(
            [&](net::any_io_executor ex) -> net::awaitable<void>
            {
                auto sess = co_await db::session::connect(ex, fx.name, "");
                auto a = db::sql::col(db::identifier_parts{"a"});
                auto st = db::sql::select()
                              .column(db::sql::shift_left(a, 2), "shl")
                              .column(db::sql::shift_right(a, 2), "shr")
                              .column(db::sql::bit_and(a, 3), "band")
                              .from(db::identifier_parts{"t"})
                              .build();
                co_await sess.query(st);
                // SQL Server 没有 `<<` / `>>`：使用 SQL Server 2022+ 的 LEFT_SHIFT / RIGHT_SHIFT。
                REQUIRE(fx.rec->prepared[0]
                        == "SELECT (LEFT_SHIFT(\"a\", ?)) AS \"shl\", (RIGHT_SHIFT(\"a\", ?)) AS \"shr\", "
                           "(\"a\" & ?) AS \"band\" FROM \"t\"");
                REQUIRE(fmt_params(fx.rec->executed[0]) == std::vector<std::string> { "2", "2", "3" });
            });
    }
#else
    SKIP("requires HTTPLIB_ENABLED_DATABASE_ODBC");
#endif
}

#if HTTPLIB_TEST_DATABASE_ODBC
TEST_CASE("db(sql): odbc dialect renders SQL Server MERGE / OUTPUT / hints / aliased DML", "[db][sql]")
{
    auto const& d = db::detail::odbc_sql_dialect();
    auto fx = make_fixture({}, &d);
    run(
        [&](net::any_io_executor ex) -> net::awaitable<void>
        {
            auto sess = co_await db::session::connect(ex, fx.name, "");

            using row = std::tuple<int, std::string>;
            std::vector<row> rows { { 1, "a" }, { 2, "b" } };

            // 结构化 INSERT + 显式冲突键 → T-SQL MERGE；VALUES 放进 USING (VALUES ...) AS source，
            // 冲突更新引用 source.<col>，OUTPUT 位于 MERGE 末尾。
            auto merge = db::sql::insert_into(db::identifier_parts{"t"})
                             .values(rows, db::identifier_parts{"id"}, db::identifier_parts{"name"})
                             .on_conflict_update({ db::identifier_parts{"id"} }, { db::identifier_parts{"name"} })
                             .returning({ db::identifier_parts{"id"} })
                             .build();
            REQUIRE(sess.render(merge)
                    == "MERGE INTO \"t\" AS \"target\" USING (VALUES (?, ?), (?, ?)) AS \"source\" "
                       "(\"id\", \"name\") ON \"target\".\"id\" = \"source\".\"id\" "
                       "WHEN MATCHED THEN UPDATE SET \"name\" = \"source\".\"name\" "
                       "WHEN NOT MATCHED THEN INSERT (\"id\", \"name\") VALUES (\"source\".\"id\", \"source\".\"name\") "
                       "OUTPUT inserted.\"id\";");

            // DO NOTHING：只保留 WHEN NOT MATCHED THEN INSERT。
            auto merge_nothing = db::sql::insert_into(db::identifier_parts{"t"})
                                     .values(rows, db::identifier_parts{"id"}, db::identifier_parts{"name"})
                                     .on_conflict_do_nothing({ db::identifier_parts{"id"} })
                                     .build();
            REQUIRE(sess.render(merge_nothing)
                    == "MERGE INTO \"t\" AS \"target\" USING (VALUES (?, ?), (?, ?)) AS \"source\" "
                       "(\"id\", \"name\") ON \"target\".\"id\" = \"source\".\"id\" "
                       "WHEN NOT MATCHED THEN INSERT (\"id\", \"name\") VALUES (\"source\".\"id\", \"source\".\"name\");");

            // 多列冲突键用 AND 组合。
            using row3 = std::tuple<int, int, std::string>;
            std::vector<row3> rows3 { { 1, 10, "a" }, { 2, 20, "b" } };
            auto merge_multi_target = db::sql::insert_into(db::identifier_parts{"t"})
                                           .values(rows3,
                                                   db::identifier_parts{"tenant"},
                                                   db::identifier_parts{"id"},
                                                   db::identifier_parts{"name"})
                                           .on_conflict_update({ db::identifier_parts{"tenant"},
                                                                 db::identifier_parts{"id"} },
                                                               { db::identifier_parts{"name"} })
                                           .build();
            REQUIRE(sess.render(merge_multi_target)
                    == "MERGE INTO \"t\" AS \"target\" USING (VALUES (?, ?, ?), (?, ?, ?)) AS \"source\" "
                       "(\"tenant\", \"id\", \"name\") "
                       "ON \"target\".\"tenant\" = \"source\".\"tenant\" AND \"target\".\"id\" = \"source\".\"id\" "
                       "WHEN MATCHED THEN UPDATE SET \"name\" = \"source\".\"name\" "
                       "WHEN NOT MATCHED THEN INSERT (\"tenant\", \"id\", \"name\") "
                       "VALUES (\"source\".\"tenant\", \"source\".\"id\", \"source\".\"name\");");

            // 带 CTE 的 MERGE：WITH 前缀保留在 MERGE 之前。
            auto cte_query = db::sql::select()
                                 .column(db::identifier_parts{"id"})
                                 .from(db::identifier_parts{"t"})
                                 .build();
            auto merge_with_cte = db::sql::insert_into(db::identifier_parts{"t"})
                                      .with(db::sql::cte(db::identifier_parts{"c"}, std::move(cte_query)))
                                      .values(rows, db::identifier_parts{"id"}, db::identifier_parts{"name"})
                                      .on_conflict_update({ db::identifier_parts{"id"} },
                                                          { db::identifier_parts{"name"} })
                                      .build();
            REQUIRE(sess.render(merge_with_cte)
                    == "WITH \"c\" AS (SELECT \"id\" FROM \"t\") "
                       "MERGE INTO \"t\" AS \"target\" USING (VALUES (?, ?), (?, ?)) AS \"source\" "
                       "(\"id\", \"name\") ON \"target\".\"id\" = \"source\".\"id\" "
                       "WHEN MATCHED THEN UPDATE SET \"name\" = \"source\".\"name\" "
                       "WHEN NOT MATCHED THEN INSERT (\"id\", \"name\") VALUES (\"source\".\"id\", \"source\".\"name\");");

            // 计算赋值里的 incoming 同样渲染成 source.<col>。
            auto merge_expr = db::sql::insert_into(db::identifier_parts{"t"})
                                  .values(rows, db::identifier_parts{"id"}, db::identifier_parts{"n"})
                                  .on_conflict_set({ db::sql::assign(
                                      db::identifier_parts{"n"},
                                      db::sql::add(db::sql::incoming(db::identifier_parts{"n"}),
                                                   db::sql::val(1))) })
                                  .build();
            REQUIRE_THROWS_AS(sess.render(merge_expr), std::invalid_argument); // 缺显式冲突键

            auto merge_expr_with_target = db::sql::insert_into(db::identifier_parts{"t"})
                                              .values(rows, db::identifier_parts{"id"}, db::identifier_parts{"n"})
                                              .on_conflict_update({ db::identifier_parts{"id"} }, {})
                                              .on_conflict_set({ db::sql::assign(
                                                  db::identifier_parts{"n"},
                                                  db::sql::add(db::sql::incoming(db::identifier_parts{"n"}),
                                                               db::sql::val(1))) })
                                              .build();
            REQUIRE(sess.render(merge_expr_with_target)
                    == "MERGE INTO \"t\" AS \"target\" USING (VALUES (?, ?), (?, ?)) AS \"source\" "
                       "(\"id\", \"n\") ON \"target\".\"id\" = \"source\".\"id\" "
                       "WHEN MATCHED THEN UPDATE SET \"n\" = (\"source\".\"n\" + ?) "
                       "WHEN NOT MATCHED THEN INSERT (\"id\", \"n\") VALUES (\"source\".\"id\", \"source\".\"n\");");

            // MERGE 的已有行列引用自动限定为 target.<col>，与 incoming 的 source.<col> 不冲突。
            auto merge_expr_existing
                = db::sql::insert_into(db::identifier_parts { "t" })
                      .values(rows, db::identifier_parts { "id" }, db::identifier_parts { "n" })
                      .on_conflict_update({ db::identifier_parts { "id" } }, {})
                      .on_conflict_set({ db::sql::assign(db::identifier_parts { "n" },
                                                         db::sql::add(db::sql::incoming(db::identifier_parts { "n" }),
                                                                      db::sql::col(db::identifier_parts { "n" }))) })
                      .build();
            REQUIRE(sess.render(merge_expr_existing)
                    == "MERGE INTO \"t\" AS \"target\" USING (VALUES (?, ?), (?, ?)) AS \"source\" "
                       "(\"id\", \"n\") ON \"target\".\"id\" = \"source\".\"id\" "
                       "WHEN MATCHED THEN UPDATE SET \"n\" = (\"source\".\"n\" + \"target\".\"n\") "
                       "WHEN NOT MATCHED THEN INSERT (\"id\", \"n\") VALUES (\"source\".\"id\", \"source\".\"n\");");

            // 原始 VALUES 或缺少显式冲突键都不能生成 MERGE。
            auto raw_upsert = db::sql::insert_into(db::identifier_parts{"t"})
                                  .columns("id", "name")
                                  .values(db::fragment { "VALUES (1, 'a')" })
                                  .on_conflict_update({ db::identifier_parts{"id"} }, { db::identifier_parts{"name"} })
                                  .build();
            REQUIRE_THROWS_AS(sess.render(raw_upsert), std::invalid_argument);

            auto no_target = db::sql::insert_into(db::identifier_parts{"t"})
                                 .values(rows, db::identifier_parts{"id"}, db::identifier_parts{"name"})
                                 .on_conflict_update({ db::identifier_parts{"name"} })
                                 .build();
            REQUIRE_THROWS_AS(sess.render(no_target), std::invalid_argument);

            // MERGE 的其他拒绝分支：raw tail、缺显式列清单、空更新表达式、行宽不匹配。
            auto raw_tail = db::sql::insert_into(db::identifier_parts{"t"})
                                .values(rows, db::identifier_parts{"id"}, db::identifier_parts{"name"})
                                .on_conflict_update({ db::identifier_parts{"id"} },
                                                    { db::identifier_parts{"name"} })
                                .tail(db::fragment { " /* tail */" })
                                .build();
            REQUIRE_THROWS_AS(sess.render(raw_tail), std::invalid_argument);

            auto no_columns = db::sql::insert_into(db::identifier_parts{"t"})
                                  .values(db::sql::make_values(rows,
                                                               db::identifier_parts{"id"},
                                                               db::identifier_parts{"name"}))
                                  .on_conflict_update({ db::identifier_parts{"id"} },
                                                      { db::identifier_parts{"name"} })
                                  .build();
            REQUIRE_THROWS_AS(sess.render(no_columns), std::invalid_argument);

            auto empty_updates = db::sql::insert_into(db::identifier_parts{"t"})
                                     .values(rows, db::identifier_parts{"id"}, db::identifier_parts{"name"})
                                     .on_conflict_update({ db::identifier_parts{"id"} }, {})
                                     .build();
            REQUIRE_THROWS_AS(sess.render(empty_updates), std::invalid_argument);

            auto mismatch_values
                = db::sql::make_values(std::vector<std::tuple<int>> { { 1 } }, db::identifier_parts{"id"});
            auto width_mismatch = db::sql::insert_into(db::identifier_parts{"t"})
                                      .columns("id", "name")
                                      .values(std::move(mismatch_values))
                                      .on_conflict_update({ db::identifier_parts{"id"} },
                                                          { db::identifier_parts{"name"} })
                                      .build();
            REQUIRE_THROWS_AS(sess.render(width_mismatch), std::invalid_argument);

            // OUTPUT 位置：INSERT 放在列清单之后、VALUES 之前；UPDATE 在 SET 之后、FROM 之前；
            // DELETE 在目标之后、FROM/WHERE 之前。
            auto returning_insert = db::sql::insert_into(db::identifier_parts{"t"})
                                        .values(rows, db::identifier_parts{"id"}, db::identifier_parts{"name"})
                                        .returning({ db::identifier_parts{"id"}, db::identifier_parts{"name"} })
                                        .build();
            REQUIRE(sess.render(returning_insert)
                    == "INSERT INTO \"t\" (\"id\", \"name\") OUTPUT inserted.\"id\", inserted.\"name\" "
                       "VALUES (?, ?), (?, ?)");

            auto returning_update = db::sql::update(db::identifier_parts{"t"}, "x")
                                        .set(db::sql::assign(db::identifier_parts{"n"}, db::sql::val(1)))
                                        .from(db::identifier_parts{"u"}, "u")
                                        .where(db::sql::eq(db::sql::col(db::identifier_parts{"x", "id"}),
                                                           db::sql::col(db::identifier_parts{"u", "id"})))
                                        .returning({ db::identifier_parts{"n"} })
                                        .build();
            REQUIRE(sess.render(returning_update)
                    == "UPDATE \"x\" SET \"n\" = ? OUTPUT inserted.\"n\" FROM \"t\" AS \"x\", \"u\" AS \"u\" "
                       "WHERE \"x\".\"id\" = \"u\".\"id\"");

            auto returning_delete = db::sql::delete_from(db::identifier_parts{"t"}, "x")
                                        .where(db::sql::eq(db::sql::col(db::identifier_parts{"x", "id"}),
                                                           db::sql::val(7)))
                                        .returning({ db::identifier_parts{"id"} })
                                        .build();
            REQUIRE(sess.render(returning_delete)
                    == "DELETE \"x\" OUTPUT deleted.\"id\" FROM \"t\" AS \"x\" WHERE \"x\".\"id\" = ?");

            // 行锁映射为 FROM/JOIN 表来源上的表提示。
            auto lock_update = db::sql::select()
                                   .column(db::identifier_parts{"id"})
                                   .from(db::identifier_parts{"t"})
                                   .for_update()
                                   .build();
            REQUIRE(sess.render(lock_update) == "SELECT \"id\" FROM \"t\" WITH (UPDLOCK, ROWLOCK)");

            auto lock_update_skip = db::sql::select()
                                        .column(db::identifier_parts{"id"})
                                        .from(db::identifier_parts{"t"}, "x")
                                        .join(db::join_type::inner,
                                              db::identifier_parts{"u"},
                                              "y",
                                              db::sql::eq(db::sql::col(db::identifier_parts{"x", "id"}),
                                                          db::sql::col(db::identifier_parts{"y", "id"})))
                                        .for_update(false, true)
                                        .build();
            REQUIRE(sess.render(lock_update_skip)
                    == "SELECT \"id\" FROM \"t\" AS \"x\" WITH (UPDLOCK, ROWLOCK, READPAST) "
                       "INNER JOIN \"u\" AS \"y\" WITH (UPDLOCK, ROWLOCK, READPAST) ON (\"x\".\"id\" = \"y\".\"id\")");

            auto lock_share = db::sql::select()
                                  .column(db::identifier_parts{"id"})
                                  .from(db::identifier_parts{"t"}, "x")
                                  .for_share()
                                  .build();
            REQUIRE(sess.render(lock_share) == "SELECT \"id\" FROM \"t\" AS \"x\" WITH (HOLDLOCK, ROWLOCK)");

            // HOLDLOCK 等价于 SERIALIZABLE，SQL Server 不允许在其上叠加 READPAST。
            auto lock_share_skip = db::sql::select()
                                       .column(db::identifier_parts{"id"})
                                       .from(db::identifier_parts{"t"})
                                       .for_share(false, true)
                                       .build();
            REQUIRE_THROWS_AS(sess.render(lock_share_skip), std::invalid_argument);

            auto lock_nowait = db::sql::select()
                                   .column(db::identifier_parts{"id"})
                                   .from(db::identifier_parts{"t"})
                                   .for_update(true)
                                   .build();
            REQUIRE_THROWS_AS(sess.render(lock_nowait), std::invalid_argument);

            auto lock_nowait_skip = db::sql::select()
                                        .column(db::identifier_parts{"id"})
                                        .from(db::identifier_parts{"t"})
                                        .for_update(true, true)
                                        .build();
            REQUIRE_THROWS_AS(sess.render(lock_nowait_skip), std::invalid_argument);

            // 别名 / 多表 UPDATE 与 DELETE 使用 T-SQL 的 `UPDATE x ... FROM t AS x` / `DELETE x FROM ...`。
            auto alias_update = db::sql::update(db::identifier_parts{"t"}, "x")
                                    .set(db::sql::assign(db::identifier_parts{"n"}, db::sql::val(1)))
                                    .where(db::sql::eq(db::sql::col(db::identifier_parts{"x", "id"}),
                                                       db::sql::val(7)))
                                    .build();
            REQUIRE(sess.render(alias_update)
                    == "UPDATE \"x\" SET \"n\" = ? FROM \"t\" AS \"x\" WHERE \"x\".\"id\" = ?");

            auto multi_update = db::sql::update(db::identifier_parts{"t"})
                                    .set(db::sql::assign(db::identifier_parts{"n"},
                                                         db::sql::col(db::identifier_parts{"u", "n"})))
                                    .from(db::identifier_parts{"u"}, "u")
                                    .where(db::sql::eq(db::sql::col(db::identifier_parts{"t", "id"}),
                                                       db::sql::col(db::identifier_parts{"u", "id"})))
                                    .build();
            REQUIRE(sess.render(multi_update)
                    == "UPDATE \"t\" SET \"n\" = \"u\".\"n\" FROM \"t\", \"u\" AS \"u\" "
                       "WHERE \"t\".\"id\" = \"u\".\"id\"");

            auto alias_delete = db::sql::delete_from(db::identifier_parts{"t"}, "x")
                                    .where(db::sql::eq(db::sql::col(db::identifier_parts{"x", "id"}),
                                                       db::sql::val(7)))
                                    .build();
            REQUIRE(sess.render(alias_delete) == "DELETE \"x\" FROM \"t\" AS \"x\" WHERE \"x\".\"id\" = ?");

            auto multi_delete = db::sql::delete_from(db::identifier_parts{"t"})
                                    .using_(db::identifier_parts{"u"}, "u")
                                    .where(db::sql::eq(db::sql::col(db::identifier_parts{"t", "id"}),
                                                       db::sql::col(db::identifier_parts{"u", "id"})))
                                    .build();
            REQUIRE(sess.render(multi_delete)
                    == "DELETE \"t\" FROM \"t\", \"u\" AS \"u\" WHERE \"t\".\"id\" = \"u\".\"id\"");

            // 普通单表 UPDATE / DELETE 保持原形态。
            REQUIRE(sess.render(db::sql::delete_from(db::identifier_parts{"t"}).build()) == "DELETE FROM \"t\"");
            REQUIRE(sess.render(db::sql::update(db::identifier_parts{"t"})
                                    .set(db::sql::assign(db::identifier_parts{"n"}, db::sql::val(1)))
                                    .build())
                    == "UPDATE \"t\" SET \"n\" = ?");
        });
}
#else
TEST_CASE("db(sql): odbc dialect renders SQL Server MERGE / OUTPUT / hints / aliased DML", "[db][sql]")
{
    SKIP("requires HTTPLIB_ENABLED_DATABASE_ODBC");
}
#endif

TEST_CASE("db(sql): expressions work in where, having and update set", "[db][sql]")
{
    auto fx = make_fixture();
    run(
        [&](net::any_io_executor ex) -> net::awaitable<void>
        {
            auto sess = co_await db::session::connect(ex, fx.name, "");

            co_await sess.query(db::sql::select()
                                    .column(db::identifier_parts{"id"})
                                    .from(db::identifier_parts{"t"})
                                    .where(db::sql::eq(db::sql::col(db::identifier_parts{"qty"}),
                                                       db::sql::add(db::sql::val(1), db::sql::val(2))))
                                    .build());
            REQUIRE(fx.rec->prepared[0]
                    == "SELECT \"id\" FROM \"t\" WHERE \"qty\" = (? + ?)");

            co_await sess.query(db::sql::update(db::identifier_parts{"t"})
                                    .set(db::sql::assign(db::identifier_parts{"qty"},
                                                         db::sql::add(db::sql::col(db::identifier_parts{"qty"}),
                                                                       db::sql::val(1))))
                                    .where(db::sql::eq(db::sql::col(db::identifier_parts{"id"}), db::sql::val(7)))
                                    .build());
            REQUIRE(fx.rec->prepared[1]
                    == "UPDATE \"t\" SET \"qty\" = (\"qty\" + ?) WHERE \"id\" = ?");
        });
}

TEST_CASE("db(sql): expression IN and BETWEEN cover column lists", "[db][sql]")
{
    auto fx = make_fixture();
    run(
        [&](net::any_io_executor ex) -> net::awaitable<void>
        {
            auto sess = co_await db::session::connect(ex, fx.name, "");

            // IN 收表达式：既可以是一组绑定值，也可以是列/函数。
            auto in_expr = db::sql::select()
                               .column(db::identifier_parts{"id"})
                               .from(db::identifier_parts{"t"})
                               .where(db::sql::in_(db::sql::func("LOWER", { db::sql::col(db::identifier_parts{"name"}) }),
                                                   { db::sql::val("a"), db::sql::val("b") }))
                               .build();
            REQUIRE(sess.render(in_expr)
                    == "SELECT \"id\" FROM \"t\" WHERE LOWER(\"name\") IN (?, ?)");

            // NOT IN 空列表退化成恒真，调用方不必判空。
            auto empty = db::sql::delete_from(db::identifier_parts{"t"})
                             .where(db::sql::not_in(db::sql::col(db::identifier_parts{"id"}),
                                                    std::initializer_list<db::sql::expr> {}))
                             .build();
            REQUIRE(sess.render(empty) == "DELETE FROM \"t\" WHERE 1 = 1");

            // BETWEEN 是独立的节点，渲染成 `value BETWEEN low AND high`。
            auto range = db::sql::select()
                             .column(db::identifier_parts{"id"})
                             .from(db::identifier_parts{"t"})
                             .where(db::sql::between(db::sql::col(db::identifier_parts{"n"}),
                                                     db::sql::val(1),
                                                     db::sql::add(db::sql::val(2), db::sql::val(3))))
                             .build();
            REQUIRE(sess.render(range)
                    == "SELECT \"id\" FROM \"t\" WHERE \"n\" BETWEEN ? AND (? + ?)");

            auto outside = db::sql::delete_from(db::identifier_parts{"t"})
                               .where(db::sql::not_between(db::sql::col(db::identifier_parts{"n"}),
                                                           db::sql::val(1),
                                                           db::sql::val(9)))
                               .build();
            REQUIRE(sess.render(outside)
                    == "DELETE FROM \"t\" WHERE \"n\" NOT BETWEEN ? AND ?");
        });
}

TEST_CASE("db(sql): conditions are one expr model", "[db][sql]")
{
    // 条件只有 expr 一种类型：列/值入口与 identifier_parts 便捷入口构造出同样的节点。
    auto expr_null = db::sql::is_null(db::sql::col(db::identifier_parts{"a"}));
    auto expr_like = db::sql::like(db::sql::col(db::identifier_parts{"name"}),
                                   db::sql::val(std::string("kw%")),
                                   '|');
    auto expr_not_like = db::sql::not_like(db::sql::col(db::identifier_parts{"name"}),
                                           db::sql::val(std::string("x%")));

    REQUIRE(expr_null.to_fragment().text().find(" IS NULL") != std::string::npos);
    REQUIRE(expr_like.to_fragment().text().find(" LIKE :") != std::string::npos);
    REQUIRE(expr_like.to_fragment().text().find(" ESCAPE '|'") != std::string::npos);
    REQUIRE(expr_not_like.to_fragment().text().find(" NOT LIKE :") != std::string::npos);

    // identifier_parts 便捷入口产出同样的结构（各 1 个标识符 / 1 个绑定）。
    REQUIRE(db::sql::is_null(db::identifier_parts{"a"}).to_fragment().identifiers().size()
            == expr_null.to_fragment().identifiers().size());
    REQUIRE(db::sql::like("kw%", db::identifier_parts{"name"}, '|').to_fragment().binds().size()
            == expr_like.to_fragment().binds().size());

    // 非法转义符在 expr 入口同样被拒绝。
    REQUIRE_THROWS_AS(db::sql::like(db::sql::col(db::identifier_parts{"c"}),
                                     db::sql::val(std::string("a")), '\''),
                      std::invalid_argument);

    auto fx = make_fixture();
    run(
        [&](net::any_io_executor ex) -> net::awaitable<void>
        {
            auto sess = co_await db::session::connect(ex, fx.name, "");

            auto via_expr = db::sql::select()
                                .column(db::identifier_parts{"id"})
                                .from(db::identifier_parts{"t"})
                                .where(expr_like)
                                .build();
            REQUIRE(sess.render(via_expr)
                    == "SELECT \"id\" FROM \"t\" WHERE \"name\" LIKE ? ESCAPE '|'");

            // identifier_parts 便捷入口与 expr 入口渲染出同一段 SQL。
            auto via_parts = db::sql::select()
                                 .column(db::identifier_parts{"id"})
                                 .from(db::identifier_parts{"t"})
                                 .where(db::sql::like("kw%", db::identifier_parts{"name"}, '|'))
                                 .build();
            REQUIRE(sess.render(via_parts)
                    == "SELECT \"id\" FROM \"t\" WHERE \"name\" LIKE ? ESCAPE '|'");
        });
}

TEST_CASE("db(sql): session render returns dialect text without executing", "[db][sql]")
{
    auto fx = make_fixture();
    run(
        [&](net::any_io_executor ex) -> net::awaitable<void>
        {
            auto sess = co_await db::session::connect(ex, fx.name, "");

            auto sql = sess.render(db::sql::select()
                                       .column(db::identifier_parts{"id"})
                                       .from(db::identifier_parts{"t"})
                                       .where(db::sql::eq(1, db::identifier_parts{"id"}))
                                       .limit(5)
                                       .build());
            REQUIRE(sql == "SELECT \"id\" FROM \"t\" WHERE \"id\" = ? LIMIT ?");
            REQUIRE(fx.rec->raw.empty());
            REQUIRE(fx.rec->prepared.empty());
            REQUIRE(fx.rec->executed.empty());
        });
}

TEST_CASE("db(sql): compound statements render set operations", "[db][sql]")
{
    auto fx = make_fixture();
    run(
        [&](net::any_io_executor ex) -> net::awaitable<void>
        {
            auto sess = co_await db::session::connect(ex, fx.name, "");

            auto a = db::sql::select()
                         .column(db::identifier_parts{"id"})
                         .from(db::identifier_parts{"t1"})
                         .build();
            auto b = db::sql::select()
                         .column(db::identifier_parts{"id"})
                         .from(db::identifier_parts{"t2"})
                         .build();

            co_await sess.query(db::sql::compound(a)
                                    .union_all(b)
                                    .order_by(db::identifier_parts{"id"})
                                    .limit(5)
                                    .build());
            REQUIRE(fx.rec->prepared[0]
                    == "SELECT \"id\" FROM \"t1\" UNION ALL SELECT \"id\" FROM \"t2\" "
                       "ORDER BY \"id\" LIMIT ?");

            // 嵌套集合运算加括号，普通 SELECT 不加。
            auto inner = db::sql::compound(a).except_(b).build();
            co_await sess.query(db::sql::compound(inner).union_(b).build());
            REQUIRE(fx.rec->raw[0]
                    == "(SELECT \"id\" FROM \"t1\" EXCEPT SELECT \"id\" FROM \"t2\") "
                       "UNION SELECT \"id\" FROM \"t2\"");

            // 没有右操作数视为非法。
            REQUIRE_THROWS_AS(db::sql::compound(a).build(), std::invalid_argument);
        });
}

TEST_CASE("db(sql): sqlite renders CONCAT with the || operator", "[db][sql]")
{
#if HTTPLIB_TEST_DATABASE_SQLITE
    auto st = db::sql::select()
                  .column(db::sql::concat({ db::sql::col(db::identifier_parts{"a"}),
                                            db::sql::val(std::string("-")),
                                            db::sql::col(db::identifier_parts{"b"}) }))
                  .from(db::identifier_parts{"t"})
                  .build();
    auto text = db::detail::sqlite_sql_dialect().compile(st).text();
    REQUIRE(text.find(" || ") != std::string::npos);
    REQUIRE(text.find("CONCAT") == std::string::npos);
#else
    SKIP("requires HTTPLIB_ENABLED_DATABASE_SQLITE");
#endif
}

TEST_CASE("db(sql): select_builder assembles dynamic where", "[db][sql]")
{
    auto fx = make_fixture();
    run(
        [&](net::any_io_executor ex) -> net::awaitable<void>
        {
            auto sess = co_await db::session::connect(ex, fx.name, "");

            std::string name = "alice";
            std::optional<int> min_age = 18;
            std::optional<int> max_age = std::nullopt;
            std::vector<int> ids; // 空 → 跳过该条件
            bool active = true;

            auto q = db::sql::select()
                         .column(db::identifier_parts{"id"})
                         .column(db::identifier_parts{"name"})
                         .from(db::identifier_parts{"users"})
                         .where_if(!name.empty(), db::sql::eq(name, db::identifier_parts{"name"}))
                         .where_if(min_age.has_value(),
                                   db::sql::cmp(db::sql::cmp_op::ge, *min_age, db::identifier_parts{"age"}))
                         .where_if(max_age.has_value(),
                                   [&]
                                   {
                                       return db::sql::cmp(
                                           db::sql::cmp_op::le, *max_age, db::identifier_parts{"age"});
                                   })
                         .where_if(!ids.empty(), db::sql::in_(ids, db::identifier_parts{"id"}))
                         .where_if(true, db::sql::eq(active, db::identifier_parts{"active"}))
                         .order_by(db::identifier_parts{"id"}, true)
                         .build();

            co_await sess.query(q);
            REQUIRE(fx.rec->prepared.size() == 1);
            REQUIRE(fx.rec->prepared[0]
                    == "SELECT \"id\", \"name\" FROM \"users\" WHERE (\"name\" = ? AND \"age\" >= ? AND "
                       "\"active\" = ?) ORDER BY \"id\" DESC");
            REQUIRE(fmt_params(fx.rec->executed[0])
                    == std::vector<std::string> { "'alice'", "18", "1" });

            // 所有条件都关闭时，WHERE 连同关键字一起消隐。
            auto empty = db::sql::select()
                             .column(db::identifier_parts{"id"})
                             .from(db::identifier_parts{"users"})
                             .where_if(false, db::sql::eq(1, db::identifier_parts{"id"}))
                             .build();
            co_await sess.query(empty);
            REQUIRE(fx.rec->raw[0] == "SELECT \"id\" FROM \"users\"");
        });
}

TEST_CASE("db(sql): select_builder supports join, group, having, order and paging", "[db][sql]")
{
    auto fx = make_fixture();
    run(
        [&](net::any_io_executor ex) -> net::awaitable<void>
        {
            auto sess = co_await db::session::connect(ex, fx.name, "");

            auto q = db::sql::select()
                         .column(db::sql::col(db::identifier_parts{"u", "id"}))
                         .column(db::sql::count(), "n")
                         .from(db::identifier_parts{"users"}, "u")
                         .join(db::select_builder::join_type::left,
                               db::identifier_parts{"orders"},
                               "o",
                               db::sql::eq(db::sql::col(db::identifier_parts{"o", "user_id"}),
                                           db::sql::col(db::identifier_parts{"u", "id"})))
                         .group_by(db::identifier_parts{"u", "id"})
                         .having(db::sql::cmp(db::sql::cmp_op::gt, db::sql::count(), db::sql::val(1)))
                         .order_by(db::sql::order_keys{}.add(db::identifier_parts{"u", "id"}, true))
                         .limit(10)
                         .offset(20)
                         .build();

            co_await sess.query(q);
            REQUIRE(fx.rec->prepared.size() == 1);
            REQUIRE(fx.rec->prepared[0]
                    == "SELECT \"u\".\"id\", COUNT(*) AS \"n\" FROM \"users\" AS \"u\" LEFT JOIN \"orders\" AS "
                       "\"o\" ON (\"o\".\"user_id\" = \"u\".\"id\") GROUP BY \"u\".\"id\" HAVING COUNT(*) > ? "
                       "ORDER BY \"u\".\"id\" DESC LIMIT ? OFFSET ?");
            REQUIRE(fmt_params(fx.rec->executed[0]) == std::vector<std::string> { "1", "10", "20" });
        });
}

TEST_CASE("db(sql): insert builder", "[db][sql]")
{
    auto fx = make_fixture();
    run(
        [&](net::any_io_executor ex) -> net::awaitable<void>
        {
            auto sess = co_await db::session::connect(ex, fx.name, "");

            std::vector<std::tuple<int, std::string>> rows { { 1, "a" }, { 2, "b" } };
            auto ins = db::sql::insert_into(db::identifier_parts{"t"})
                           .values(db::sql::values_clause(rows,
                                                          db::identifier_parts{"id"},
                                                          db::identifier_parts{"name"}))
                           .build();
            co_await sess.query(ins);
            REQUIRE(fx.rec->prepared[0] == "INSERT INTO \"t\" (\"id\", \"name\") VALUES (?, ?), (?, ?)");
            REQUIRE(fmt_params(fx.rec->executed[0])
                    == std::vector<std::string> { "1", "'a'", "2", "'b'" });
        });
}

namespace
{
    // 反射插入的测试行：成员名即列名，别名列改名，optional 空值落 NULL。
    struct insert_dto
    {
        int64_t id = 0;
        std::string name;
        std::optional<int64_t> parent;
    };
    HTTPLIB_DTO(insert_dto, (), (id, name, parent))
    HTTPLIB_DTO_ALIAS(insert_dto, name, "display_name")

    struct insert_dto_renamed
    {
        int64_t id = 0;
        int64_t fk = 0;
    };
    HTTPLIB_DTO(insert_dto_renamed, (), (id, fk))
    HTTPLIB_DTO_ALIAS(insert_dto_renamed, fk, "parent_id")

    // 过滤式匹配：可选成员为 nullopt 时跳过，非 optional 成员始终参与。
    struct match_dto
    {
        std::optional<int64_t> id;
        std::optional<std::string> name;
        std::optional<int64_t> parent;
        int64_t tenant_id = 0;
    };
    HTTPLIB_DTO(match_dto, (), (id, name, parent, tenant_id))
    HTTPLIB_DTO_ALIAS(match_dto, name, "display_name")

    // PATCH 式更新：可选成员为空时跳过；updated_at 固定跳过 UPDATE。
    struct patch_dto
    {
        std::optional<int64_t> id;
        std::optional<std::string> name;
        std::optional<int64_t> updated_at;
    };
    HTTPLIB_DTO(patch_dto, (), (id, name, updated_at))
    HTTPLIB_DTO_ALIAS(patch_dto, name, "display_name")
    HTTPLIB_DTO_COLUMN(patch_dto, updated_at, httplib::db::skip_update)

    enum class bind_state : uint8_t
    {
        off = 0,
        on = 1
    };
    HTTPLIB_ENUM(bind_state, off, on)
    HTTPLIB_ENUM_ALIAS(bind_state, off, "OFF")
    HTTPLIB_ENUM_ALIAS(bind_state, on, "ON")
    HTTPLIB_ENUM_ALIAS(bind_state, on, "DB_ON", httplib::dto::db)

    enum class bind_score : int16_t
    {
        neg = -3,
        pos = 2
    };
    HTTPLIB_ENUM(bind_score, neg, pos)
    HTTPLIB_ENUM_ALIAS(bind_score, neg, "NEG")

    // 枚举成员写回：按枚举名文本绑定。
    struct enum_io_dto
    {
        int64_t id = 0;
        bind_state state = bind_state::off;
        std::optional<bind_score> score;
    };
    HTTPLIB_DTO(enum_io_dto, (), (id, state, score))

    enum class bind_num_state : uint8_t
    {
        off = 0,
        on = 1
    };
    HTTPLIB_ENUM(bind_num_state, off, on)
    HTTPLIB_ENUM_NUMERIC(bind_num_state, httplib::dto::db)

    enum class bind_num_rank : int16_t
    {
        neg = -2,
        pos = 3
    };
    HTTPLIB_ENUM(bind_num_rank, neg, pos)
    HTTPLIB_ENUM_NUMERIC(bind_num_rank, httplib::dto::db)

    struct enum_numeric_io_dto
    {
        int64_t id = 0;
        bind_num_state state = bind_num_state::off;
        std::optional<bind_num_rank> rank;
    };
    HTTPLIB_DTO(enum_numeric_io_dto, (), (id, state, rank))

    // 列参与标志：secret 只跳过 SELECT（但可显式用于 where_eq），
    // created_at 跳过 INSERT/UPDATE，rev 跳过 UPDATE。
    struct skip_dto
    {
        int64_t id = 0;
        std::string secret;
        std::string created_at;
        std::optional<int64_t> rev;
    };
    HTTPLIB_DTO(skip_dto, (), (id, secret, created_at, rev))
    HTTPLIB_DTO_ALIAS(skip_dto, secret, "api_secret")
    HTTPLIB_DTO_COLUMN(skip_dto, secret, httplib::db::skip_select)
    HTTPLIB_DTO_COLUMN(skip_dto, created_at, httplib::db::skip_insert | httplib::db::skip_update)
    HTTPLIB_DTO_COLUMN(skip_dto, rev, httplib::db::skip_update)

    // 基类成员的列参与声明对派生类型同样生效。
    struct skip_base_dto
    {
        int64_t id = 0;
        std::string created_at;
    };
    HTTPLIB_DTO(skip_base_dto, (), (id, created_at))
    HTTPLIB_DTO_COLUMN(skip_base_dto, created_at, httplib::db::skip_insert | httplib::db::skip_update)

    struct skip_derived_dto : skip_base_dto
    {
        std::string name;
    };
    HTTPLIB_DTO(skip_derived_dto, (skip_base_dto), (name))

    // 三项操作全部跳过：任何按 DTO 推导该操作的入口都必须抛 invalid_argument。
    struct all_skipped_dto
    {
        int64_t id = 0;
    };
    HTTPLIB_DTO(all_skipped_dto, (), (id))
    HTTPLIB_DTO_COLUMN(all_skipped_dto,
                       id,
                       httplib::db::skip_insert | httplib::db::skip_update
                           | httplib::db::skip_select)

    // 单成员列名与 order_by/group_by 成员指针：db 作用域别名 > 通用别名 > 成员名。
    struct order_dto
    {
        int64_t id = 0;
        std::string name;
        int64_t created_at = 0;
    };
    HTTPLIB_DTO(order_dto, (), (id, name, created_at))
    HTTPLIB_DTO_ALIAS(order_dto, id, "generic_id")
    HTTPLIB_DTO_ALIAS(order_dto, id, "doc_id", httplib::dto::db)
    HTTPLIB_DTO_ALIAS(order_dto, name, "display_name")

    // 复合键：id（带 db 作用域别名）+ tenant_id；name 非键。
    struct key_dto
    {
        int64_t id = 0;
        int64_t tenant_id = 0;
        std::string name;
    };
    HTTPLIB_DTO(key_dto, (), (id, tenant_id, name))
    HTTPLIB_DTO_ALIAS(key_dto, id, "doc_id", httplib::dto::db)
    HTTPLIB_DTO_KEY(key_dto, id)
    HTTPLIB_DTO_KEY(key_dto, tenant_id)

    // 可空键：有值按等值匹配，nullopt 时 where_key / dto_key_eq 必须报错。
    struct nullable_key_dto
    {
        std::optional<int64_t> id;
        std::string name;
    };
    HTTPLIB_DTO(nullable_key_dto, (), (id, name))
    HTTPLIB_DTO_KEY(nullable_key_dto, id)

    // 表名映射：schema 限定名按点号拆段；成员别名照常生效。
    struct table_dto
    {
        int64_t id = 0;
        std::string name;
    };
    HTTPLIB_DTO(table_dto, (), (id, name))
    HTTPLIB_DTO_ALIAS(table_dto, name, "display_name", httplib::dto::db)
    HTTPLIB_DTO_TABLE(table_dto, "app.users")

    // 未写 HTTPLIB_DTO_TABLE：表名直接取类名。
    struct plain_table_dto
    {
        int64_t id = 0;
    };
    HTTPLIB_DTO(plain_table_dto, (), (id))
} // namespace

TEST_CASE("db(sql): dto_columns 由成员名/别名推导列清单并按操作跳过", "[db][sql][dto]")
{
    auto const cols = db::sql::dto_columns<insert_dto>(httplib::db::column_operation::insert);
    REQUIRE(cols.size() == 3);
    REQUIRE(cols[0] == db::identifier_parts { "id" });
    REQUIRE(cols[1] == db::identifier_parts { "display_name" }); // 别名覆盖成员名
    REQUIRE(cols[2] == db::identifier_parts { "parent" });

    auto const renamed = db::sql::dto_columns<insert_dto_renamed>(httplib::db::column_operation::select);
    REQUIRE(renamed.size() == 2);
    REQUIRE(renamed[0] == db::identifier_parts { "id" });
    REQUIRE(renamed[1] == db::identifier_parts { "parent_id" });

    auto const ins = db::sql::dto_columns<skip_dto>(httplib::db::column_operation::insert);
    REQUIRE(ins == std::vector<db::identifier_parts> { "id", "api_secret", "rev" });
    auto const upd = db::sql::dto_columns<skip_dto>(httplib::db::column_operation::update);
    REQUIRE(upd == std::vector<db::identifier_parts> { "id", "api_secret" });
    auto const sel = db::sql::dto_columns<skip_dto>(httplib::db::column_operation::select);
    REQUIRE(sel == std::vector<db::identifier_parts> { "id", "created_at", "rev" });

    auto const derived_ins = db::sql::dto_columns<skip_derived_dto>(httplib::db::column_operation::insert);
    REQUIRE(derived_ins == std::vector<db::identifier_parts> { "id", "name" });
    auto const derived_sel = db::sql::dto_columns<skip_derived_dto>(httplib::db::column_operation::select);
    REQUIRE(derived_sel == std::vector<db::identifier_parts> { "id", "created_at", "name" });
}

TEST_CASE("db(sql): HTTPLIB_DTO_TABLE 映射表名并驱动各 builder 类型入口", "[db][sql][dto]")
{
    static_assert(db::sql::table_name<table_dto>() == "app.users");         // 显式别名优先
    static_assert(db::sql::table_name<plain_table_dto>() == "plain_table_dto"); // 默认取类名
    static_assert(db::sql::table_name<tbl_ns::record>() == "record");       // 去掉命名空间前缀

    auto fx = make_fixture();
    run(
        [&](net::any_io_executor ex) -> net::awaitable<void>
        {
            auto sess = co_await db::session::connect(ex, fx.name, "");
            table_dto row { 1, "alice" };

            // 无绑定参数走 backend::execute（raw）；有参数走 prepare（prepared）。
            co_await sess.query(db::sql::select().columns<table_dto>().from<table_dto>());
            REQUIRE(fx.rec->raw[0] == "SELECT \"id\", \"display_name\" FROM \"app\".\"users\"");

            co_await sess.query(db::sql::select().columns<table_dto>().from<table_dto>("u"));
            REQUIRE(fx.rec->raw[1]
                    == "SELECT \"id\", \"display_name\" FROM \"app\".\"users\" AS \"u\"");

            co_await sess.query(db::sql::insert_into<table_dto>().values(row));
            REQUIRE(fx.rec->prepared[0]
                    == "INSERT INTO \"app\".\"users\" (\"id\", \"display_name\") VALUES (?, ?)");
            REQUIRE(fmt_params(fx.rec->executed[0]) == std::vector<std::string> { "1", "'alice'" });

            co_await sess.query(db::sql::update<table_dto>().set("display_name", "bob"));
            REQUIRE(fx.rec->prepared[1]
                    == "UPDATE \"app\".\"users\" SET \"display_name\" = ?");
            REQUIRE(fmt_params(fx.rec->executed[1]) == std::vector<std::string> { "'bob'" });

            co_await sess.query(db::sql::update<table_dto>("u").set("display_name", "bob").where(
                db::sql::eq(7, "id")));
            REQUIRE(fx.rec->prepared[2]
                    == "UPDATE \"app\".\"users\" AS \"u\" SET \"display_name\" = ? WHERE \"id\" = ?");

            co_await sess.query(db::sql::delete_from<table_dto>().where(db::sql::eq(7, "id")));
            REQUIRE(fx.rec->prepared[3] == "DELETE FROM \"app\".\"users\" WHERE \"id\" = ?");
            REQUIRE(fmt_params(fx.rec->executed[3]) == std::vector<std::string> { "7" });

            co_await sess.query(db::sql::delete_from<table_dto>("u").where(db::sql::eq(7, "id")));
            REQUIRE(fx.rec->prepared[4]
                    == "DELETE FROM \"app\".\"users\" AS \"u\" WHERE \"id\" = ?");
            REQUIRE(fmt_params(fx.rec->executed[4]) == std::vector<std::string> { "7" });
        });
}

TEST_CASE("db(sql): 默认表名取类名并驱动 from<T>", "[db][sql][dto]")
{
    auto fx = make_fixture();
    run(
        [&](net::any_io_executor ex) -> net::awaitable<void>
        {
            auto sess = co_await db::session::connect(ex, fx.name, "");
            co_await sess.query(db::sql::select().column("id").from<plain_table_dto>());
            REQUIRE(fx.rec->raw[0] == "SELECT \"id\" FROM \"plain_table_dto\"");

            co_await sess.query(db::sql::select().column("id").from<tbl_ns::record>("r"));
            REQUIRE(fx.rec->raw[1] == "SELECT \"id\" FROM \"record\" AS \"r\"");
        });
}

TEST_CASE("db(sql): DTO 表名驱动 join / join_using / delete using_", "[db][sql][dto]")
{
    auto fx = make_fixture();
    run(
        [&](net::any_io_executor ex) -> net::awaitable<void>
        {
            auto sess = co_await db::session::connect(ex, fx.name, "");

            co_await sess.query(
                db::sql::select()
                    .column("id")
                    .from("t")
                    .join<table_dto>(db::join_type::inner,
                                     "u",
                                     db::sql::eq(db::sql::col("t.id"), db::sql::col("u.id")))
                    .join<plain_table_dto>(db::join_type::left, "p", db::fragment { "1 = 1" })
                    .join_using<table_dto>(db::join_type::inner, "v", { "id" }));
            REQUIRE(fx.rec->raw[0]
                    == "SELECT \"id\" FROM \"t\" INNER JOIN \"app\".\"users\" AS \"u\" "
                       "ON (\"t\".\"id\" = \"u\".\"id\") LEFT JOIN \"plain_table_dto\" AS \"p\" "
                       "ON 1 = 1 INNER JOIN \"app\".\"users\" AS \"v\" USING (\"id\")");

            co_await sess.query(db::sql::delete_from("t")
                                    .using_<table_dto>("u")
                                    .where(db::sql::eq(db::sql::col("t.id"), db::sql::col("u.id"))));
            REQUIRE(fx.rec->raw[1]
                    == "DELETE FROM \"t\" USING \"app\".\"users\" AS \"u\" WHERE \"t\".\"id\" = \"u\".\"id\"");
        });
}

TEST_CASE("db(sql): col_name / col 成员指针重载按别名解析并可用于各列入口", "[db][sql][dto]")
{
    static_assert(db::sql::col_name<&order_dto::id>() == "doc_id"); // db 作用域别名优先
    static_assert(db::sql::col_name<&order_dto::name>() == "display_name"); // 通用别名回退
    static_assert(db::sql::col_name<&order_dto::created_at>() == "created_at"); // 成员名回退
    static_assert(std::is_same_v<decltype(db::sql::col_name<&order_dto::id>()), std::string_view>);
    static_assert(std::is_same_v<decltype(db::sql::table_name<table_dto>()), std::string_view>);
    static_assert(noexcept(db::sql::col_name<&order_dto::id>()));
    static_assert(noexcept(db::sql::table_name<table_dto>()));
    REQUIRE(db::sql::col_name<&order_dto::name>() == std::string_view("display_name"));

    auto fx = make_fixture();
    run(
        [&](net::any_io_executor ex) -> net::awaitable<void>
        {
            auto sess = co_await db::session::connect(ex, fx.name, "");

            // 不带限定符：col 返回 expr，column / group_by / order_by 通吃。
            co_await sess.query(db::sql::select()
                                    .column(db::sql::col<&order_dto::id>())
                                    .column(db::sql::col<&order_dto::name>())
                                    .column(db::sql::col<&order_dto::created_at>())
                                    .from("t")
                                    .group_by(db::sql::col<&order_dto::name>())
                                    .order_by(db::sql::col<&order_dto::id>())
                                    .order_by(db::sql::col<&order_dto::created_at>(), true));
            REQUIRE(fx.rec->raw[0]
                    == "SELECT \"doc_id\", \"display_name\", \"created_at\" FROM \"t\" GROUP BY "
                       "\"display_name\" ORDER BY \"doc_id\", \"created_at\" DESC");

            // 带限定符：作为前导标识符段，成员别名保持不变。
            co_await sess.query(db::sql::select()
                                    .column(db::sql::col<&order_dto::id>("u"))
                                    .column(db::sql::col<&order_dto::name>("u"))
                                    .column(db::sql::col<&order_dto::created_at>("u"))
                                    .from("t", "u")
                                    .where(db::sql::eq(db::sql::col<&order_dto::id>("u"), db::sql::val(1)))
                                    .group_by(db::sql::col<&order_dto::name>("u"))
                                    .order_by(db::sql::col<&order_dto::id>("u"), true));
            REQUIRE(fx.rec->prepared[0]
                    == "SELECT \"u\".\"doc_id\", \"u\".\"display_name\", \"u\".\"created_at\" FROM \"t\" AS "
                       "\"u\" WHERE \"u\".\"doc_id\" = ? GROUP BY \"u\".\"display_name\" ORDER BY \"u\".\"doc_id\" DESC");

            // 集合运算整体结果排序同样使用 col。
            auto first = db::sql::select().column("id").from("t1").build();
            auto second = db::sql::select().column("id").from("t2").build();
            co_await sess.query(
                db::sql::compound(first).union_all(second).order_by(db::sql::col<&order_dto::id>(), true));
            REQUIRE(fx.rec->raw[1]
                    == "SELECT \"id\" FROM \"t1\" UNION ALL SELECT \"id\" FROM \"t2\" ORDER BY \"doc_id\" DESC");
        });

    // UPDATE / DELETE 同样复用 col / col_name；标准方言不支持 DML 排序，
    // 这里始终构造语句以覆盖模板实例化，实际渲染断言只在 MySQL 方言下进行。
    auto upd = db::sql::update("t", "u")
                   .set(db::sql::col_name<&order_dto::name>(), 1)
                   .order_by(db::sql::col<&order_dto::name>("u"), true)
                   .build();
    auto del = db::sql::delete_from("t").order_by(db::sql::col<&order_dto::created_at>()).build();
#if HTTPLIB_TEST_DATABASE_MYSQL
    auto dml_fx = make_fixture({}, &db::detail::mysql_sql_dialect());
    run(
        [&](net::any_io_executor ex) -> net::awaitable<void>
        {
            auto sess = co_await db::session::connect(ex, dml_fx.name, "");

            co_await sess.query(upd);
            REQUIRE(dml_fx.rec->prepared[0]
                    == "UPDATE \"t\" AS \"u\" SET \"display_name\" = ? ORDER BY "
                       "\"u\".\"display_name\" DESC");

            co_await sess.query(del);
            REQUIRE(dml_fx.rec->raw[0] == "DELETE FROM \"t\" ORDER BY \"created_at\"");
        });
#else
    (void)upd;
    (void)del;
#endif
}

TEST_CASE("db(sql): make_values 反射绑定 DTO 行，optional 空值落 NULL", "[db][sql][dto]")
{
    std::vector<insert_dto> rows {
        { 1, "a", std::nullopt },
        { 2, "b", int64_t { 9 } },
    };
    auto vals = db::sql::make_values(rows);
    REQUIRE(get_impl(vals)->rows.size() == 2);
    REQUIRE(get_impl(vals)->rows[0].size() == 3);
    auto row_params = [](std::vector<db::fragment> const& cells)
    {
        std::vector<db::param> out;
        for (auto const& cell : cells)
        {
            for (auto const& b : cell.binds())
            {
                out.push_back(b.value);
            }
        }
        return out;
    };
    REQUIRE(fmt_params(row_params(get_impl(vals)->rows[0])) == std::vector<std::string> { "1", "'a'", "NULL" });
    REQUIRE(fmt_params(row_params(get_impl(vals)->rows[1])) == std::vector<std::string> { "2", "'b'", "9" });

    // 单条 DTO 与只含一行的集合等价。
    insert_dto const single { 3, "c", int64_t { 4 } };
    auto one = db::sql::make_values(single);
    REQUIRE(get_impl(one)->rows.size() == 1);
    REQUIRE(get_impl(one)->rows[0].size() == 3);
    REQUIRE(fmt_params(row_params(get_impl(one)->rows[0])) == std::vector<std::string> { "3", "'c'", "4" });
}

TEST_CASE("db(sql): values_clause DTO 重载推导列清单与绑定值", "[db][sql][dto]")
{
    std::vector<insert_dto> rows {
        { 1, "a", std::nullopt },
        { 2, "b", int64_t { 9 } },
    };
    auto frag = db::sql::values_clause(rows);
    REQUIRE(frag.text().rfind("({col_", 0) == 0);
    REQUIRE(frag.identifiers().size() == 3);
    REQUIRE(frag.identifiers()[0].parts == db::identifier_parts { "id" });
    REQUIRE(frag.identifiers()[1].parts == db::identifier_parts { "display_name" });
    REQUIRE(frag.identifiers()[2].parts == db::identifier_parts { "parent" });
    REQUIRE(frag.binds().size() == 6);
    std::vector<std::string> values;
    for (auto const& b : frag.binds())
    {
        values.push_back(fmt_param(b.value));
    }
    REQUIRE(values == std::vector<std::string> { "1", "'a'", "NULL", "2", "'b'", "9" });

    // 单条 DTO 重载生成同样带列清单的单行片段。
    insert_dto const single { 3, "c", int64_t { 4 } };
    auto one = db::sql::values_clause(single);
    REQUIRE(one.identifiers().size() == 3);
    REQUIRE(one.identifiers()[0].parts == db::identifier_parts { "id" });
    REQUIRE(one.binds().size() == 3);
    std::vector<std::string> one_values;
    for (auto const& b : one.binds())
    {
        one_values.push_back(fmt_param(b.value));
    }
    REQUIRE(one_values == std::vector<std::string> { "3", "'c'", "4" });

    // 空集合返回空片段。
    auto empty = db::sql::values_clause(std::vector<insert_dto> {});
    REQUIRE(empty.empty());
    REQUIRE(empty.text().empty());
    REQUIRE(empty.binds().empty());
    REQUIRE(empty.identifiers().empty());

    // 可直接接 insert_builder::values(fragment)（列清单已在片段内）。
    auto fx = make_fixture();
    run(
        [&](net::any_io_executor ex) -> net::awaitable<void>
        {
            auto sess = co_await db::session::connect(ex, fx.name, "");
            co_await sess.query(db::sql::insert_into("t").values(db::sql::values_clause(rows)));
            REQUIRE(fx.rec->prepared[0]
                    == "INSERT INTO \"t\" (\"id\", \"display_name\", \"parent\") VALUES (?, ?, ?), (?, ?, ?)");
            REQUIRE(fmt_params(fx.rec->executed[0])
                    == std::vector<std::string> { "1", "'a'", "NULL", "2", "'b'", "9" });
        });
}

TEST_CASE("db(sql): 枚举成员按文本名绑定（插入/条件，支持别名与作用域）", "[db][sql][dto]")
{
    std::vector<enum_io_dto> rows {
        { 1, bind_state::on, bind_score::neg },
        { 2, bind_state::off, std::nullopt },
    };
    auto vals = db::sql::make_values(rows);
    REQUIRE(get_impl(vals)->rows.size() == 2);
    auto row_params = [](std::vector<db::fragment> const& cells)
    {
        std::vector<db::param> out;
        for (auto const& cell : cells)
        {
            for (auto const& b : cell.binds())
            {
                out.push_back(b.value);
            }
        }
        return out;
    };
    REQUIRE(fmt_params(row_params(get_impl(vals)->rows[0])) == std::vector<std::string> { "1", "'DB_ON'", "'NEG'" });
    REQUIRE(fmt_params(row_params(get_impl(vals)->rows[1])) == std::vector<std::string> { "2", "'OFF'", "NULL" });

    // 未匹配的枚举值退回底层整数文本。
    auto unmatched = db::sql::make_values(std::vector<enum_io_dto> { { 3, static_cast<bind_state>(9), std::nullopt } });
    REQUIRE(fmt_params(row_params(get_impl(unmatched)->rows[0])) == std::vector<std::string> { "3", "'9'", "NULL" });

    auto fx = make_fixture();
    run(
        [&](net::any_io_executor ex) -> net::awaitable<void>
        {
            auto sess = co_await db::session::connect(ex, fx.name, "");
            enum_io_dto u { 7, bind_state::on, bind_score::pos };
            auto sel = db::sql::select()
                           .columns<enum_io_dto>()
                           .from("t")
                           .where_eq(u, db::sql::dto_null_mode::compare, "id", "state", "score")
                           .build();
            co_await sess.query(std::move(sel));
            REQUIRE(fmt_params(fx.rec->executed[0])
                    == std::vector<std::string> { "7", "'DB_ON'", "'pos'" });
        });
}

TEST_CASE("db(sql): HTTPLIB_ENUM_NUMERIC 枚举按底层整数绑定", "[db][sql][dto]")
{
    std::vector<enum_numeric_io_dto> rows {
        { 1, bind_num_state::on, bind_num_rank::neg },
        { 2, bind_num_state::off, std::nullopt },
    };
    auto vals = db::sql::make_values(rows);
    auto row_params = [](std::vector<db::fragment> const& cells)
    {
        std::vector<db::param> out;
        for (auto const& cell : cells)
        {
            for (auto const& b : cell.binds())
            {
                out.push_back(b.value);
            }
        }
        return out;
    };
    REQUIRE(fmt_params(row_params(get_impl(vals)->rows[0])) == std::vector<std::string> { "1", "1", "-2" });
    REQUIRE(fmt_params(row_params(get_impl(vals)->rows[1])) == std::vector<std::string> { "2", "0", "NULL" });

    // 未匹配的枚举值仍写底层整数。
    auto unmatched = db::sql::make_values(
        std::vector<enum_numeric_io_dto> { { 3, static_cast<bind_num_state>(9), std::nullopt } });
    REQUIRE(fmt_params(row_params(get_impl(unmatched)->rows[0])) == std::vector<std::string> { "3", "9", "NULL" });

    auto fx = make_fixture();
    run(
        [&](net::any_io_executor ex) -> net::awaitable<void>
        {
            auto sess = co_await db::session::connect(ex, fx.name, "");
            enum_numeric_io_dto u { 7, bind_num_state::on, bind_num_rank::pos };
            auto sel = db::sql::select()
                           .columns<enum_numeric_io_dto>()
                           .from("t")
                           .where_eq(u, db::sql::dto_null_mode::compare, "id", "state", "rank")
                           .build();
            co_await sess.query(std::move(sel));
            REQUIRE(fmt_params(fx.rec->executed[0]) == std::vector<std::string> { "7", "1", "3" });
        });
}

TEST_CASE("db(sql): insert_builder.values(rows) 走反射并按别名渲染", "[db][sql][dto]")
{
    auto fx = make_fixture();
    run(
        [&](net::any_io_executor ex) -> net::awaitable<void>
        {
            auto sess = co_await db::session::connect(ex, fx.name, "");

            std::vector<insert_dto_renamed> rows { { 1, 7 }, { 2, 8 } };
            auto ins = db::sql::insert_into(db::identifier_parts { "t" }).values(rows).build();
            co_await sess.query(ins);
            REQUIRE(fx.rec->prepared[0]
                    == "INSERT INTO \"t\" (\"id\", \"parent_id\") VALUES (?, ?), (?, ?)");
            REQUIRE(fmt_params(fx.rec->executed[0])
                    == std::vector<std::string> { "1", "7", "2", "8" });
        });
}

TEST_CASE("db(sql): update_builder.set(dto, compare) 走反射并按别名绑定，跳过 skip_update 成员",
          "[db][sql][dto]")
{
    auto fx = make_fixture();
    run(
        [&](net::any_io_executor ex) -> net::awaitable<void>
        {
            auto sess = co_await db::session::connect(ex, fx.name, "");

            auto const compare = db::sql::dto_null_mode::compare;
            insert_dto u { 7, "alice", std::nullopt };
            co_await sess.query(db::sql::update("t").set(u, compare).where(db::sql::eq(7, "id")));
            REQUIRE(fx.rec->prepared[0]
                    == "UPDATE \"t\" SET \"id\" = ?, \"display_name\" = ?, \"parent\" = ? WHERE \"id\" = ?");
            REQUIRE(fmt_params(fx.rec->executed[0]) == std::vector<std::string> { "7", "'alice'", "NULL", "7" });

            // skip_update 成员不进 SET；与手写 set 混用时按调用顺序追加。
            skip_dto s { 7, "s3cret", "2026-01-01", int64_t { 3 } };
            co_await sess.query(db::sql::update("t").set(s, compare).set("updated", 1));
            REQUIRE(fx.rec->prepared[1] == "UPDATE \"t\" SET \"id\" = ?, \"api_secret\" = ?, \"updated\" = ?");
            REQUIRE(fmt_params(fx.rec->executed[1]) == std::vector<std::string> { "7", "'s3cret'", "1" });

            // 继承来的成员同样遵守其 skip_update 声明。
            skip_derived_dto d;
            d.id = 9;
            d.created_at = "ignored";
            d.name = "bob";
            co_await sess.query(db::sql::update("t").set(d, compare));
            REQUIRE(fx.rec->prepared[2] == "UPDATE \"t\" SET \"id\" = ?, \"name\" = ?");
            REQUIRE(fmt_params(fx.rec->executed[2]) == std::vector<std::string> { "9", "'bob'" });
        });
}

TEST_CASE("db(sql): update_builder.set(dto, mode) 用 skip 跳过空 optional，用 compare 整行写回",
          "[db][sql][dto]")
{
    auto fx = make_fixture();
    run(
        [&](net::any_io_executor ex) -> net::awaitable<void>
        {
            auto sess = co_await db::session::connect(ex, fx.name, "");
            auto const skip = db::sql::dto_null_mode::skip;
            auto const compare = db::sql::dto_null_mode::compare;

            // 非 optional 成员始终参与；optional 为 nullopt 时 skip 跳过（不写 NULL）。
            insert_dto full { 7, "alice", std::nullopt };
            co_await sess.query(db::sql::update("t").set(full, skip).where(db::sql::eq(7, "id")));
            REQUIRE(fx.rec->prepared[0]
                    == "UPDATE \"t\" SET \"id\" = ?, \"display_name\" = ? WHERE \"id\" = ?");
            REQUIRE(fmt_params(fx.rec->executed[0]) == std::vector<std::string> { "7", "'alice'", "7" });

            // optional 有值则参与，并叠加 skip_update 标志；可与其它 set 混用。
            patch_dto patch { int64_t { 7 }, std::string("alice"), int64_t { 99 } };
            co_await sess.query(db::sql::update("t").set("n", 1).set(patch, skip));
            REQUIRE(fx.rec->prepared[1] == "UPDATE \"t\" SET \"n\" = ?, \"id\" = ?, \"display_name\" = ?");
            REQUIRE(fmt_params(fx.rec->executed[1]) == std::vector<std::string> { "1", "7", "'alice'" });

            // 只有部分 optional 有值时其余跳过。
            patch_dto partial { std::nullopt, std::string("bob"), std::nullopt };
            co_await sess.query(db::sql::update("t").set(partial, skip));
            REQUIRE(fx.rec->prepared[2] == "UPDATE \"t\" SET \"display_name\" = ?");
            REQUIRE(fmt_params(fx.rec->executed[2]) == std::vector<std::string> { "'bob'" });

            // 所有可赋值的 optional 都为空（skip_update 的 updated_at 即使有值也不参与）时抛错。
            patch_dto empty { std::nullopt, std::nullopt, int64_t { 99 } };
            REQUIRE_THROWS_AS(db::sql::update("t").set(empty, skip), std::invalid_argument);

            // 同样输入改用 compare 仍是整行写回语义：nullopt 生成 NULL。
            patch_dto full_write { std::nullopt, std::string("alice"), int64_t { 99 } };
            co_await sess.query(db::sql::update("t").set(full_write, compare));
            REQUIRE(fx.rec->prepared[3] == "UPDATE \"t\" SET \"id\" = ?, \"display_name\" = ?");
            REQUIRE(fmt_params(fx.rec->executed[3]) == std::vector<std::string> { "NULL", "'alice'" });
        });
}

TEST_CASE("db(sql): sql::dto_assign 推导 SET 赋值表达式并可交给 on_conflict_set", "[db][sql][dto]")
{
    auto const skip = db::sql::dto_null_mode::skip;
    auto const compare = db::sql::dto_null_mode::compare;

    insert_dto u { 7, "alice", std::nullopt };
    auto assignments = db::sql::dto_assign(u, compare);
    REQUIRE(assignments.size() == 3);
    REQUIRE(db::sql::dto_assign(u, skip).size() == 2);

    patch_dto partial { std::nullopt, std::string("bob"), std::nullopt };
    REQUIRE(db::sql::dto_assign(partial, skip).size() == 1);
    patch_dto empty { std::nullopt, std::nullopt, int64_t { 99 } };
    REQUIRE_THROWS_AS(db::sql::dto_assign(empty, skip), std::invalid_argument);

    static marker_dialect const d;
    auto fx = make_fixture({}, &d);
    run(
        [&](net::any_io_executor ex) -> net::awaitable<void>
        {
            auto sess = co_await db::session::connect(ex, fx.name, "");

            auto upd = db::sql::update("t");
            for (auto& assignment : assignments)
            {
                upd.set(std::move(assignment));
            }
            upd.where(db::sql::eq(7, "id"));
            co_await sess.query(std::move(upd));
            REQUIRE(fx.rec->prepared[0]
                    == "UPDATE \"t\" SET \"id\" = ?, \"display_name\" = ?, \"parent\" = ? WHERE \"id\" = ?");
            REQUIRE(fmt_params(fx.rec->executed[0]) == std::vector<std::string> { "7", "'alice'", "NULL", "7" });

            // on_conflict_set 的 span 重载可直接接收 dto_assign 的动态列表。
            auto upsert_assignments = db::sql::dto_assign(u, compare);
            REQUIRE(upsert_assignments.size() == 3);
            auto upsert = db::sql::insert_into("t")
                              .values(db::fragment { "VALUES (1, 'a', NULL)" })
                              .on_conflict_set(upsert_assignments)
                              .build();
            REQUIRE(sess.render(upsert) == "INSERT INTO \"t\" VALUES (1, 'a', NULL) /*upsert:0,3*/");
            co_await sess.query(std::move(upsert));
            REQUIRE(fx.rec->raw[0] == "INSERT INTO \"t\" VALUES (1, 'a', NULL) /*upsert:0,3*/");
        });
}

TEST_CASE("db(sql): HTTPLIB_DTO_COLUMN skip 标志作用于 insert/upsert/select/returning，where_eq 不受影响",
          "[db][sql][dto]")
{
    auto fx = make_fixture();
    run(
        [&](net::any_io_executor ex) -> net::awaitable<void>
        {
            auto sess = co_await db::session::connect(ex, fx.name, "");

            skip_dto s { 7, "s3cret", "2026-01-01", int64_t { 3 } };

            // INSERT 跳过 skip_insert（created_at）；RETURNING 走 SELECT 子集（跳过 secret）。
            std::vector<skip_dto> rows { s };
            co_await sess.query(db::sql::insert_into("t").values(rows).returning<skip_dto>());
            REQUIRE(fx.rec->prepared[0]
                    == "INSERT INTO \"t\" (\"id\", \"api_secret\", \"rev\") VALUES (?, ?, ?) RETURNING "
                       "\"id\", \"created_at\", \"rev\"");
            REQUIRE(fmt_params(fx.rec->executed[0]) == std::vector<std::string> { "7", "'s3cret'", "3" });

            // columns<T>() 走 INSERT 子集。
            co_await sess.query(
                db::sql::insert_into("t").columns<skip_dto>().values(db::fragment { "VALUES (1, 'a', 2)" }));
            REQUIRE(fx.rec->raw[0] == "INSERT INTO \"t\" (\"id\", \"api_secret\", \"rev\") VALUES (1, 'a', 2)");

            // SELECT 跳过 skip_select（secret），结果集无需该列（无绑定参数，走 raw 路径）。
            co_await sess.query(db::sql::select().columns<skip_dto>().from("t"));
            REQUIRE(fx.rec->raw[1] == "SELECT \"id\", \"created_at\", \"rev\" FROM \"t\"");

            // UPDATE / DELETE 的 returning<T>() 同样走 SELECT 子集。
            co_await sess.query(db::sql::update("t").set("n", 1).returning<skip_dto>());
            REQUIRE(fx.rec->prepared[1]
                    == "UPDATE \"t\" SET \"n\" = ? RETURNING \"id\", \"created_at\", \"rev\"");
            co_await sess.query(db::sql::delete_from("t").returning<skip_dto>());
            REQUIRE(fx.rec->raw[2] == "DELETE FROM \"t\" RETURNING \"id\", \"created_at\", \"rev\"");

            // where_eq 的列由调用方显式指定，不受 skip 声明影响（仍可按别名引用被 skip_select 的列）。
            auto sel = db::sql::select()
                           .columns<skip_dto>()
                           .from("t")
                           .where_eq(s, db::sql::dto_null_mode::compare, "api_secret", "created_at", "rev")
                           .build();
            co_await sess.query(std::move(sel));
            REQUIRE(fx.rec->prepared[2]
                    == "SELECT \"id\", \"created_at\", \"rev\" FROM \"t\" WHERE (\"api_secret\" = ? AND "
                       "\"created_at\" = ? AND \"rev\" = ?)");
            REQUIRE(fmt_params(fx.rec->executed[2])
                    == std::vector<std::string> { "'s3cret'", "'2026-01-01'", "3" });

            // 继承来的 skip 声明同样生效。
            skip_derived_dto d;
            d.id = 1;
            d.created_at = "ignored";
            d.name = "a";
            co_await sess.query(db::sql::insert_into("t").values(d).returning<skip_derived_dto>());
            REQUIRE(fx.rec->prepared[3]
                    == "INSERT INTO \"t\" (\"id\", \"name\") VALUES (?, ?) RETURNING \"id\", \"created_at\", "
                       "\"name\"");
        });
}

TEST_CASE("db(sql): 某操作全部成员被 skip 时抛 invalid_argument", "[db][sql][dto]")
{
    auto fx = make_fixture();
    run(
        [&](net::any_io_executor ex) -> net::awaitable<void>
        {
            (void)co_await db::session::connect(ex, fx.name, "");

            all_skipped_dto u { 1 };
            std::vector<all_skipped_dto> rows { u };

            REQUIRE_THROWS_AS(db::sql::dto_columns<all_skipped_dto>(httplib::db::column_operation::insert),
                              std::invalid_argument);
            REQUIRE_THROWS_AS(db::sql::dto_columns<all_skipped_dto>(httplib::db::column_operation::update),
                              std::invalid_argument);
            REQUIRE_THROWS_AS(db::sql::dto_columns<all_skipped_dto>(httplib::db::column_operation::select),
                              std::invalid_argument);
            REQUIRE_THROWS_AS(db::sql::make_values(rows), std::invalid_argument);
            REQUIRE_THROWS_AS(db::sql::insert_into("t").columns<all_skipped_dto>(), std::invalid_argument);
            REQUIRE_THROWS_AS(db::sql::insert_into("t").values(u), std::invalid_argument);
            REQUIRE_THROWS_AS(db::sql::insert_into("t").values(rows), std::invalid_argument);
            REQUIRE_THROWS_AS(db::sql::select().columns<all_skipped_dto>(), std::invalid_argument);
            REQUIRE_THROWS_AS(db::sql::update("t").set(u, db::sql::dto_null_mode::compare),
                              std::invalid_argument);
            REQUIRE_THROWS_AS(db::sql::insert_into("t").returning<all_skipped_dto>(), std::invalid_argument);
            REQUIRE_THROWS_AS(db::sql::update("t").returning<all_skipped_dto>(), std::invalid_argument);
            REQUIRE_THROWS_AS(db::sql::delete_from("t").returning<all_skipped_dto>(), std::invalid_argument);
        });
}

TEST_CASE("db(sql): select columns/returning/where_eq 由 DTO 反射生成", "[db][sql][dto]")
{
    auto fx = make_fixture();
    run(
        [&](net::any_io_executor ex) -> net::awaitable<void>
        {
            auto sess = co_await db::session::connect(ex, fx.name, "");

            insert_dto u { 7, "alice", std::nullopt };
            // columns<T>() 推导列清单；where_eq 按 DTO 列名/别名匹配，optional 空值 -> IS NULL。
            auto sel = db::sql::select()
                           .columns<insert_dto>()
                           .from("t")
                           .where_eq(u, db::sql::dto_null_mode::compare, "id", "display_name", "parent")
                           .build();
            co_await sess.query(std::move(sel));
            REQUIRE(fx.rec->prepared[0]
                    == "SELECT \"id\", \"display_name\", \"parent\" FROM \"t\" WHERE (\"id\" = ? AND "
                       "\"display_name\" = ? AND \"parent\" IS NULL)");
            REQUIRE(fmt_params(fx.rec->executed[0]) == std::vector<std::string> { "7", "'alice'" });

            // columns<T>("u") 生成限定列；where_eq 的条件使用传入的限定列。
            insert_dto u2 { 7, "alice", int64_t { 9 } };
            auto sel_q = db::sql::select()
                             .columns<insert_dto>("u")
                             .from("t", "u")
                             .where_eq(u2, db::sql::dto_null_mode::compare, "u.id", "u.parent")
                             .build();
            co_await sess.query(std::move(sel_q));
            REQUIRE(fx.rec->prepared[1]
                    == "SELECT \"u\".\"id\", \"u\".\"display_name\", \"u\".\"parent\" FROM \"t\" AS \"u\" "
                       "WHERE (\"u\".\"id\" = ? AND \"u\".\"parent\" = ?)");
            REQUIRE(fmt_params(fx.rec->executed[1]) == std::vector<std::string> { "7", "9" });

            // 自由函数 dto_eq 可用于 JOIN ON；where_eq 支持 initializer_list 与 span 写法。
            std::vector<db::identifier_parts> keys { "u.id", "u.parent" };
            auto joined = db::sql::select()
                              .column("id")
                              .from("t", "u")
                              .join(db::join_type::inner,
                                    "o",
                                    "o",
                                    db::sql::dto_eq(u2, db::sql::dto_null_mode::compare, { "o.id", "o.parent" }))
                              .where_eq(u2, db::sql::dto_null_mode::compare, { "u.display_name" })
                              .where_eq(u2,
                                        db::sql::dto_null_mode::compare,
                                        std::span<db::identifier_parts const>(keys))
                              .build();
            co_await sess.query(std::move(joined));
            REQUIRE(fx.rec->prepared[2]
                    == "SELECT \"id\" FROM \"t\" AS \"u\" INNER JOIN \"o\" AS \"o\" ON (\"o\".\"id\" = ? AND "
                       "\"o\".\"parent\" = ?) WHERE (\"u\".\"display_name\" = ? AND (\"u\".\"id\" = ? AND "
                       "\"u\".\"parent\" = ?))");
            REQUIRE(fmt_params(fx.rec->executed[2])
                    == std::vector<std::string> { "7", "9", "'alice'", "7", "9" });

            // UPDATE / DELETE 复用同一套 where_eq，returning<T>() 推导返回列清单。
            co_await sess.query(db::sql::update("t")
                                    .set("n", 1)
                                    .where_eq(u, db::sql::dto_null_mode::compare, "id", "parent")
                                    .returning<insert_dto>());
            REQUIRE(fx.rec->prepared[3]
                    == "UPDATE \"t\" SET \"n\" = ? WHERE (\"id\" = ? AND \"parent\" IS NULL) RETURNING "
                       "\"id\", \"display_name\", \"parent\"");
            REQUIRE(fmt_params(fx.rec->executed[3]) == std::vector<std::string> { "1", "7" });

            co_await sess.query(db::sql::delete_from("t")
                                    .where_eq(u, db::sql::dto_null_mode::compare, "id")
                                    .returning<insert_dto>());
            REQUIRE(fx.rec->prepared[4]
                    == "DELETE FROM \"t\" WHERE \"id\" = ? RETURNING \"id\", \"display_name\", \"parent\"");
            REQUIRE(fmt_params(fx.rec->executed[4]) == std::vector<std::string> { "7" });

            // 未知列（含被别名覆盖的成员原名）、空列清单、空标识符都必须抛错，不能静默放宽。
            auto base = [] { return db::sql::select().columns<insert_dto>().from("t"); };
            auto const compare = db::sql::dto_null_mode::compare;
            REQUIRE_THROWS_AS(base().where_eq(u, compare, "nope").build(), std::invalid_argument);
            REQUIRE_THROWS_AS(base().where_eq(u, compare, "name").build(), std::invalid_argument);
            std::vector<db::identifier_parts> empty;
            REQUIRE_THROWS_AS(base().where_eq(u, compare, empty).build(), std::invalid_argument);
            std::vector<db::identifier_parts> blank { db::identifier_parts {} };
            REQUIRE_THROWS_AS(base().where_eq(u, compare, blank).build(), std::invalid_argument);
        });
}

TEST_CASE("db(sql): where_eq + dto_null_mode::skip 跳过空 optional，只保留有值条件", "[db][sql][dto]")
{
    auto fx = make_fixture();
    run(
        [&](net::any_io_executor ex) -> net::awaitable<void>
        {
            auto sess = co_await db::session::connect(ex, fx.name, "");

            match_dto filter { 7, std::nullopt, std::nullopt, 3 };
            auto const skip = db::sql::dto_null_mode::skip;
            // id 有值；display_name / parent 为 nullopt 被跳过；tenant_id 非 optional 始终参与。
            auto sel = db::sql::select()
                           .columns<match_dto>()
                           .from("t")
                           .where_eq(filter, skip, "id", "display_name", "parent", "tenant_id")
                           .build();
            co_await sess.query(std::move(sel));
            REQUIRE(fx.rec->prepared[0]
                    == "SELECT \"id\", \"display_name\", \"parent\", \"tenant_id\" FROM \"t\" WHERE "
                       "(\"id\" = ? AND \"tenant_id\" = ?)");
            REQUIRE(fmt_params(fx.rec->executed[0]) == std::vector<std::string> { "7", "3" });

            // 只有空 optional 列参与时全部跳过，抛 invalid_argument（不放宽成无 WHERE）。
            auto base = [] { return db::sql::select().columns<match_dto>().from("t"); };
            REQUIRE_THROWS_AS(base().where_eq(filter, skip, "display_name").build(), std::invalid_argument);
            REQUIRE_THROWS_AS(base().where_eq(filter, skip, "parent", "display_name").build(), std::invalid_argument);
            REQUIRE_THROWS_AS(base().where_eq(filter, skip, "missing").build(), std::invalid_argument);
            std::vector<db::identifier_parts> empty;
            REQUIRE_THROWS_AS(base().where_eq(filter, skip, empty).build(), std::invalid_argument);
            std::vector<db::identifier_parts> blank { db::identifier_parts {} };
            REQUIRE_THROWS_AS(base().where_eq(filter, skip, blank).build(), std::invalid_argument);

            // UPDATE / DELETE 复用同一语义，支持 initializer_list 写法。
            match_dto present { std::nullopt, std::string("alice"), int64_t { 9 }, 3 };
            co_await sess.query(
                db::sql::update("t").set("n", 1).where_eq(present, skip, "id", "display_name"));
            REQUIRE(fx.rec->prepared[1] == "UPDATE \"t\" SET \"n\" = ? WHERE \"display_name\" = ?");
            REQUIRE(fmt_params(fx.rec->executed[1]) == std::vector<std::string> { "1", "'alice'" });

            co_await sess.query(
                db::sql::delete_from("t").where_eq(present, skip, { "display_name", "parent", "tenant_id" }));
            REQUIRE(fx.rec->prepared[2]
                    == "DELETE FROM \"t\" WHERE (\"display_name\" = ? AND \"parent\" = ? AND \"tenant_id\" = ?)");
            REQUIRE(fmt_params(fx.rec->executed[2]) == std::vector<std::string> { "'alice'", "9", "3" });

            // 自由函数 dto_eq + skip 可用于 JOIN ON；限定列保留前缀，空 optional 同样跳过。
            auto joined = db::sql::select()
                              .column("id")
                              .from("t", "u")
                              .join(db::join_type::inner,
                                    "o",
                                    "o",
                                    db::sql::dto_eq(present, skip, "o.id", "o.display_name"))
                              .build();
            co_await sess.query(std::move(joined));
            REQUIRE(fx.rec->prepared[3]
                    == "SELECT \"id\" FROM \"t\" AS \"u\" INNER JOIN \"o\" AS \"o\" ON "
                       "(\"o\".\"display_name\" = ?)");
            REQUIRE(fmt_params(fx.rec->executed[3]) == std::vector<std::string> { "'alice'" });

            // 同一个 filter 改用 compare 时空 optional 仍生成 IS NULL（精确等值语义不受影响）。
            auto exact = db::sql::select()
                             .columns<match_dto>()
                             .from("t")
                             .where_eq(filter,
                                       db::sql::dto_null_mode::compare,
                                       "id",
                                       "display_name",
                                       "parent")
                             .build();
            co_await sess.query(std::move(exact));
            REQUIRE(fx.rec->prepared[4]
                    == "SELECT \"id\", \"display_name\", \"parent\", \"tenant_id\" FROM \"t\" WHERE "
                       "(\"id\" = ? AND \"display_name\" IS NULL AND \"parent\" IS NULL)");
            REQUIRE(fmt_params(fx.rec->executed[4]) == std::vector<std::string> { "7" });
        });
}

TEST_CASE("db(sql): insert_builder.values(dto) 与 columns<T>() / returning<T>() 反射", "[db][sql][dto]")
{
    auto fx = make_fixture();
    run(
        [&](net::any_io_executor ex) -> net::awaitable<void>
        {
            auto sess = co_await db::session::connect(ex, fx.name, "");

            insert_dto u { 7, "alice", std::nullopt };
            co_await sess.query(db::sql::insert_into("t").values(u));
            REQUIRE(fx.rec->prepared[0]
                    == "INSERT INTO \"t\" (\"id\", \"display_name\", \"parent\") VALUES (?, ?, ?)");
            REQUIRE(fmt_params(fx.rec->executed[0]) == std::vector<std::string> { "7", "'alice'", "NULL" });

            co_await sess.query(db::sql::insert_into("t").values(u).returning<insert_dto>());
            REQUIRE(fx.rec->prepared[1]
                    == "INSERT INTO \"t\" (\"id\", \"display_name\", \"parent\") VALUES (?, ?, ?) RETURNING "
                       "\"id\", \"display_name\", \"parent\"");
            REQUIRE(fmt_params(fx.rec->executed[1]) == std::vector<std::string> { "7", "'alice'", "NULL" });

            // columns<T>() 也可配合手写 VALUES 片段或 from_select 使用。
            co_await sess.query(
                db::sql::insert_into("t").columns<insert_dto>().values(db::fragment { "VALUES (1, 'a', NULL)" }));
            REQUIRE(fx.rec->raw[0] == "INSERT INTO \"t\" (\"id\", \"display_name\", \"parent\") VALUES (1, 'a', NULL)");
        });
}

TEST_CASE("db(sql): where_key / dto_key_eq 按 HTTPLIB_DTO_KEY 键成员生成等值条件", "[db][sql][dto]")
{
    auto fx = make_fixture();
    run(
        [&](net::any_io_executor ex) -> net::awaitable<void>
        {
            auto sess = co_await db::session::connect(ex, fx.name, "");

            key_dto k { 7, 3, "alice" };
            // 公开键列清单：按成员声明顺序、db 作用域别名解析。
            REQUIRE(db::sql::dto_key_columns<key_dto>()
                    == std::vector<db::identifier_parts> { "doc_id", "tenant_id" });
            REQUIRE(db::sql::dto_key_columns<nullable_key_dto>()
                    == std::vector<db::identifier_parts> { "id" });
            REQUIRE_THROWS_AS(db::sql::dto_key_columns<insert_dto>(), std::invalid_argument);

            // 复合键按声明顺序 AND 合并；db 作用域别名生效，非键成员不参与。
            auto sel = db::sql::select()
                           .columns<key_dto>()
                           .from("t")
                           .where_key(k)
                           .build();
            co_await sess.query(std::move(sel));
            REQUIRE(fx.rec->prepared[0]
                    == "SELECT \"doc_id\", \"tenant_id\", \"name\" FROM \"t\" WHERE (\"doc_id\" = ? AND "
                       "\"tenant_id\" = ?)");
            REQUIRE(fmt_params(fx.rec->executed[0]) == std::vector<std::string> { "7", "3" });

            // UPDATE / DELETE 复用同一份键元数据。
            co_await sess.query(db::sql::update("t").set("n", 1).where_key(k));
            REQUIRE(fx.rec->prepared[1]
                    == "UPDATE \"t\" SET \"n\" = ? WHERE (\"doc_id\" = ? AND \"tenant_id\" = ?)");
            REQUIRE(fmt_params(fx.rec->executed[1]) == std::vector<std::string> { "1", "7", "3" });

            co_await sess.query(db::sql::delete_from("t").where_key(k));
            REQUIRE(fx.rec->prepared[2] == "DELETE FROM \"t\" WHERE (\"doc_id\" = ? AND \"tenant_id\" = ?)");
            REQUIRE(fmt_params(fx.rec->executed[2]) == std::vector<std::string> { "7", "3" });

            // 自由函数 dto_key_eq 可用于 JOIN ON 等表达式位置。
            auto joined = db::sql::select()
                              .column("id")
                              .from("t", "u")
                              .join(db::join_type::inner, "o", "o", db::sql::dto_key_eq(k))
                              .build();
            co_await sess.query(std::move(joined));
            REQUIRE(fx.rec->prepared[3]
                    == "SELECT \"id\" FROM \"t\" AS \"u\" INNER JOIN \"o\" AS \"o\" ON (\"doc_id\" = ? AND "
                       "\"tenant_id\" = ?)");
            REQUIRE(fmt_params(fx.rec->executed[3]) == std::vector<std::string> { "7", "3" });

            // 可空键有值正常匹配，nullopt 时抛 invalid_argument。
            nullable_key_dto nk { int64_t { 9 }, "x" };
            co_await sess.query(db::sql::select().column("id").from("t").where_key(nk));
            REQUIRE(fx.rec->prepared[4] == "SELECT \"id\" FROM \"t\" WHERE \"id\" = ?");
            REQUIRE(fmt_params(fx.rec->executed[4]) == std::vector<std::string> { "9" });

            nullable_key_dto nk_null { std::nullopt, "x" };
            REQUIRE_THROWS_AS(db::sql::select().column("id").from("t").where_key(nk_null),
                              std::invalid_argument);
            REQUIRE_THROWS_AS(db::sql::update("t").set("n", 1).where_key(nk_null), std::invalid_argument);
            REQUIRE_THROWS_AS(db::sql::delete_from("t").where_key(nk_null), std::invalid_argument);

            // 没有键声明的 DTO 必须报错，不能生成无条件 (或全表) 语句。
            insert_dto keyless { 1, "a", std::nullopt };
            REQUIRE_THROWS_AS(db::sql::select().columns<insert_dto>().from("t").where_key(keyless),
                              std::invalid_argument);
            REQUIRE_THROWS_AS(db::sql::update("t").set("n", 1).where_key(keyless), std::invalid_argument);
            REQUIRE_THROWS_AS(db::sql::delete_from("t").where_key(keyless), std::invalid_argument);
        });
}

TEST_CASE("db(sql): insert_builder.on_conflict_update(dto) 默认冲突键取 HTTPLIB_DTO_KEY", "[db][sql][dto]")
{
    static marker_dialect const d;
    auto fx = make_fixture({}, &d);
    run(
        [&](net::any_io_executor ex) -> net::awaitable<void>
        {
            auto sess = co_await db::session::connect(ex, fx.name, "");

            key_dto k { 1, 2, "alice" };
            // 冲突键为 doc_id + tenant_id（按声明顺序），更新列只剩 name。
            co_await sess.query(db::sql::insert_into("t").values(k).on_conflict_update(k));
            REQUIRE(fx.rec->prepared[0]
                    == "INSERT INTO \"t\" (\"doc_id\", \"tenant_id\", \"name\") VALUES (?, ?, ?) "
                       "/*upsert:2,1*/");

            // DO NOTHING 同样由 HTTPLIB_DTO_KEY 推导冲突键。
            co_await sess.query(db::sql::insert_into("t").values(k).on_conflict_do_nothing(k));
            REQUIRE(fx.rec->prepared[1]
                    == "INSERT INTO \"t\" (\"doc_id\", \"tenant_id\", \"name\") VALUES (?, ?, ?) "
                       "/*upsert:2,0*/");

            // 没有键声明时抛 invalid_argument。
            insert_dto keyless { 1, "a", std::nullopt };
            REQUIRE_THROWS_AS(db::sql::insert_into("t").values(keyless).on_conflict_update(keyless),
                              std::invalid_argument);
            REQUIRE_THROWS_AS(db::sql::insert_into("t").values(keyless).on_conflict_do_nothing(keyless),
                              std::invalid_argument);
        });
}

TEST_CASE("db(sql): insert_builder.on_conflict_update(dto, target) 反射推导冲突键与更新列",
          "[db][sql][dto]")
{
    static marker_dialect const d;
    auto fx = make_fixture({}, &d);
    run(
        [&](net::any_io_executor ex) -> net::awaitable<void>
        {
            auto sess = co_await db::session::connect(ex, fx.name, "");

            insert_dto_renamed u { 1, 7 };
            // 冲突键 id 被排除，更新列为 parent_id。
            co_await sess.query(db::sql::insert_into("t").values(u).on_conflict_update(u, "id"));
            REQUIRE(fx.rec->prepared[0]
                    == "INSERT INTO \"t\" (\"id\", \"parent_id\") VALUES (?, ?) /*upsert:1,1*/");

            // 冲突键不在 DTO 中：原样传给方言，更新列为 DTO 全部成员。
            co_await sess.query(
                db::sql::insert_into("t").values(u).on_conflict_update(u, "external_key"));
            REQUIRE(fx.rec->prepared[1]
                    == "INSERT INTO \"t\" (\"id\", \"parent_id\") VALUES (?, ?) /*upsert:1,2*/");

            // initializer_list、限定名末段匹配与 span 写法。
            insert_dto full { 1, "a", int64_t { 2 } };
            co_await sess.query(db::sql::insert_into("t")
                                    .values(full)
                                    .on_conflict_update(full, { "t.id", "t.display_name" }));
            REQUIRE(fx.rec->prepared[2]
                    == "INSERT INTO \"t\" (\"id\", \"display_name\", \"parent\") VALUES (?, ?, ?) "
                       "/*upsert:2,1*/");

            std::vector<db::identifier_parts> key { "id" };
            co_await sess.query(db::sql::insert_into("t")
                                    .values(full)
                                    .on_conflict_update(full, std::span<db::identifier_parts const>(key)));
            REQUIRE(fx.rec->prepared[3]
                    == "INSERT INTO \"t\" (\"id\", \"display_name\", \"parent\") VALUES (?, ?, ?) "
                       "/*upsert:1,2*/");

            // skip_update 成员（rev）不进入 upsert 更新列（与 insert 列取交集后只剩 api_secret）。
            skip_dto s { 7, "s3cret", "2026-01-01", int64_t { 3 } };
            co_await sess.query(db::sql::insert_into("t").values(s).on_conflict_update(s, "id"));
            REQUIRE(fx.rec->prepared[4]
                    == "INSERT INTO \"t\" (\"id\", \"api_secret\", \"rev\") VALUES (?, ?, ?) "
                       "/*upsert:1,1*/");

            // 空冲突键或所有列都被排除时必须报错，不能退化成无更新的 upsert。
            REQUIRE_THROWS_AS(
                db::sql::insert_into("t").values(u).on_conflict_update(u, std::span<db::identifier_parts const>()),
                std::invalid_argument);
            REQUIRE_THROWS_AS(
                db::sql::insert_into("t").values(u).on_conflict_update(u, "id", "parent_id"),
                std::invalid_argument);
        });
}

#if HTTPLIB_TEST_DATABASE_SQLITE
TEST_CASE("db(sql): sqlite dialect renders reflected upsert", "[db][sql][dto]")
{
    auto fx = make_fixture({}, &db::detail::sqlite_sql_dialect());
    run(
        [&](net::any_io_executor ex) -> net::awaitable<void>
        {
            auto sess = co_await db::session::connect(ex, fx.name, "");

            insert_dto u { 1, "a", std::nullopt };
            co_await sess.query(db::sql::insert_into("t").values(u).on_conflict_update(u, "id"));
            REQUIRE(fx.rec->prepared[0]
                    == "INSERT INTO \"t\" (\"id\", \"display_name\", \"parent\") VALUES (?, ?, ?) ON CONFLICT "
                       "(\"id\") DO UPDATE SET \"display_name\" = excluded.\"display_name\", \"parent\" = "
                       "excluded.\"parent\"");
            REQUIRE(fmt_params(fx.rec->executed[0]) == std::vector<std::string> { "1", "'a'", "NULL" });
        });
}
#endif

TEST_CASE("db(sql): update builder", "[db][sql]")
{
    auto fx = make_fixture();
    run(
        [&](net::any_io_executor ex) -> net::awaitable<void>
        {
            auto sess = co_await db::session::connect(ex, fx.name, "");

            auto upd = db::sql::update(db::identifier_parts{"t"})
                           .set(db::sql::eq(std::string("x"), db::identifier_parts{"name"}))
                           .where_if(true, db::sql::eq(7, db::identifier_parts{"id"}))
                           .build();
            co_await sess.query(upd);
            REQUIRE(fx.rec->prepared[0] == "UPDATE \"t\" SET \"name\" = ? WHERE \"id\" = ?");
            REQUIRE(fmt_params(fx.rec->executed[0]) == std::vector<std::string> { "'x'", "7" });
        });
}

TEST_CASE("db(sql): delete builder", "[db][sql]")
{
    auto fx = make_fixture();
    run(
        [&](net::any_io_executor ex) -> net::awaitable<void>
        {
            auto sess = co_await db::session::connect(ex, fx.name, "");

            auto del = db::sql::delete_from(db::identifier_parts{"t"}).build();
            co_await sess.query(del);
            REQUIRE(fx.rec->raw[0] == "DELETE FROM \"t\"");
        });
}

TEST_CASE("db(sql): update/delete support subquery conditions", "[db][sql]")
{
    auto fx = make_fixture();
    run(
        [&](net::any_io_executor ex) -> net::awaitable<void>
        {
            auto sess = co_await db::session::connect(ex, fx.name, "");

            auto inner = db::sql::select()
                             .column(db::identifier_parts{"id"})
                             .from(db::identifier_parts{"u"})
                             .build();
            auto inner2 = inner;

            co_await sess.query(db::sql::update(db::identifier_parts{"t"})
                                    .set(db::sql::eq(std::string("x"), db::identifier_parts{"name"}))
                                    .where_exists(inner)
                                    .build());
            REQUIRE(fx.rec->prepared[0]
                    == "UPDATE \"t\" SET \"name\" = ? WHERE EXISTS (SELECT \"id\" FROM \"u\")");

            co_await sess.query(db::sql::delete_from(db::identifier_parts{"t"})
                                    .where_not_in(db::identifier_parts{"id"}, inner2)
                                    .build());
            REQUIRE(fx.rec->raw[0] == "DELETE FROM \"t\" WHERE \"id\" NOT IN (SELECT \"id\" FROM \"u\")");
        });
}

TEST_CASE("db(sql): multi-table update and delete render FROM / USING", "[db][sql]")
{
    auto fx = make_fixture();
    run(
        [&](net::any_io_executor ex) -> net::awaitable<void>
        {
            auto sess = co_await db::session::connect(ex, fx.name, "");

            auto inner = db::sql::select()
                             .column(db::identifier_parts{"id"})
                             .from(db::identifier_parts{"u"})
                             .build();

            // 标准形态：`UPDATE t SET ... FROM u [AS alias] WHERE ...`（FROM 在 SET 之后）。
            co_await sess.query(db::sql::update(db::identifier_parts{"t"})
                                    .set(db::sql::assign(db::identifier_parts{"n"}, db::sql::val(1)))
                                    .from(db::identifier_parts{"u"}, "u")
                                    .where(db::sql::eq(db::sql::col(db::identifier_parts{"t", "id"}),
                                                       db::sql::col(db::identifier_parts{"u", "id"})))
                                    .build());
            REQUIRE(fx.rec->prepared[0]
                    == "UPDATE \"t\" SET \"n\" = ? FROM \"u\" AS \"u\" WHERE \"t\".\"id\" = \"u\".\"id\"");

            // 标准形态：`DELETE FROM t USING <source> WHERE ...`；派生表来源同样递归编译。
            co_await sess.query(db::sql::delete_from(db::identifier_parts{"t"})
                                    .using_(inner, "s")
                                    .where_in(db::identifier_parts{"id"}, inner)
                                    .build());
            REQUIRE(fx.rec->raw[0]
                    == "DELETE FROM \"t\" USING (SELECT \"id\" FROM \"u\") AS \"s\" "
                       "WHERE \"id\" IN (SELECT \"id\" FROM \"u\")");
        });
}

TEST_CASE("db(sql): update and delete targets accept an alias", "[db][sql]")
{
    auto fx = make_fixture();
    run(
        [&](net::any_io_executor ex) -> net::awaitable<void>
        {
            auto sess = co_await db::session::connect(ex, fx.name, "");

            auto upd = db::sql::update(db::identifier_parts{"t"}, "x")
                           .set(db::sql::assign(db::identifier_parts{"n"}, db::sql::val(1)))
                           .where(db::sql::eq(db::sql::col(db::identifier_parts{"x", "id"}),
                                              db::sql::val(7)))
                           .build();
            REQUIRE(sess.render(upd) == "UPDATE \"t\" AS \"x\" SET \"n\" = ? WHERE \"x\".\"id\" = ?");

            auto del = db::sql::delete_from(db::identifier_parts{"t"}, "x")
                           .where(db::sql::eq(db::sql::col(db::identifier_parts{"x", "id"}),
                                              db::sql::val(7)))
                           .build();
            REQUIRE(sess.render(del) == "DELETE FROM \"t\" AS \"x\" WHERE \"x\".\"id\" = ?");
        });
}

TEST_CASE("db(sql): builder records pagination and upsert intent, rendered by the backend", "[db][sql]")
{
    static marker_dialect const d;
    auto fx = make_fixture({}, &d);
    run(
        [&](net::any_io_executor ex) -> net::awaitable<void>
        {
            auto sess = co_await db::session::connect(ex, fx.name, "");

            // 分页意图在 build() 时只是记录；执行时由后端方言渲染进 SQL 尾部。
            auto sel = db::sql::select()
                           .column(db::identifier_parts{"id"})
                           .from(db::identifier_parts{"t"})
                           .limit(5)
                           .offset(10)
                           .build();
            co_await sess.query(std::move(sel));
            REQUIRE(fx.rec->raw[0] == "SELECT \"id\" FROM \"t\" /*page*/");

            // upsert：build() 只记录意图（冲突键 + 更新列），语法由后端方言生成。
            auto ins = db::sql::insert_into(db::identifier_parts{"t"})
                           .values(db::fragment { "VALUES (1)" })
                           .on_conflict_update({ db::identifier_parts{"name"} })
                           .build();
            co_await sess.query(std::move(ins));
            REQUIRE(fx.rec->raw[1] == "INSERT INTO \"t\" VALUES (1) /*upsert:0,1*/");

            // 显式冲突键也要完整传到方言：target=1, update=1。
            auto ins2 = db::sql::insert_into(db::identifier_parts{"t"})
                            .values(db::fragment { "VALUES (1)" })
                            .on_conflict_update({ db::identifier_parts{"id"} }, { db::identifier_parts{"name"} })
                            .build();
            co_await sess.query(std::move(ins2));
            REQUIRE(fx.rec->raw[2] == "INSERT INTO \"t\" VALUES (1) /*upsert:1,1*/");
        });
}

TEST_CASE("db(sql): dialect can rewrite a whole statement via compile", "[db][sql]")
{
    static merge_dialect const d;
    auto fx = make_fixture({}, &d);
    run(
        [&](net::any_io_executor ex) -> net::awaitable<void>
        {
            auto sess = co_await db::session::connect(ex, fx.name, "");

            // 结构化 statement 让方言能整句重写：insert + upsert 意图被 MERGE 取代。
            auto ins = db::sql::insert_into(db::identifier_parts{"t"})
                           .values(db::fragment { "VALUES (1)" })
                           .on_conflict_update({ db::identifier_parts{"name"} })
                           .build();
            REQUIRE(ins.kind() == db::statement_kind::insert);
            co_await sess.query(std::move(ins));
            REQUIRE(fx.rec->raw[0] == "MERGE INTO \"t\" /*merge*/");

            // 非 upsert 语句仍走基类 writer，说明覆写是「整体但可委托」的。
            auto sel = db::sql::select()
                           .column(db::identifier_parts{"id"})
                           .from(db::identifier_parts{"t"})
                           .build();
            co_await sess.query(std::move(sel));
            REQUIRE(fx.rec->raw[1] == "SELECT \"id\" FROM \"t\"");
        });
}

TEST_CASE("db(sql): structured values render columns and rows", "[db][sql]")
{
    auto fx = make_fixture();
    run(
        [&](net::any_io_executor ex) -> net::awaitable<void>
        {
            auto sess = co_await db::session::connect(ex, fx.name, "");

            using row = std::tuple<int, std::string>;
            std::vector<row> rows { { 1, "a" }, { 2, "b" } };

            // 结构化 VALUES：列清单 + 行值；RETURNING 由默认方言渲染。
            auto ins = db::sql::insert_into(db::identifier_parts{"t"})
                           .values(rows, db::identifier_parts{"id"}, db::identifier_parts{"name"})
                           .returning({ db::identifier_parts{"id"} })
                           .build();
            co_await sess.query(std::move(ins));
            REQUIRE(fx.rec->prepared[0]
                    == "INSERT INTO \"t\" (\"id\", \"name\") VALUES (?, ?), (?, ?) RETURNING \"id\"");
            REQUIRE(fmt_params(fx.rec->executed[0]) == std::vector<std::string> { "1", "'a'", "2", "'b'" });
        });
}

TEST_CASE("db(sql): assign and update set accept values directly", "[db][sql]")
{
    auto direct = db::sql::assign("n", 1).to_fragment();
    REQUIRE(direct.text().find(" = :") != std::string::npos);
    REQUIRE(fmt_param(direct.binds()[0].value) == "1");

    auto fx = make_fixture();
    run(
        [&](net::any_io_executor ex) -> net::awaitable<void>
        {
            auto sess = co_await db::session::connect(ex, fx.name, "");

            co_await sess.query(db::sql::update("t").set("n", 1).where(db::sql::eq(7, "id")));
            REQUIRE(fx.rec->prepared[0] == "UPDATE \"t\" SET \"n\" = ? WHERE \"id\" = ?");
            REQUIRE(fmt_params(fx.rec->executed[0]) == std::vector<std::string> { "1", "7" });

            // 右侧是 expr 时仍走原重载。
            co_await sess.query(db::sql::update("t").set(
                db::sql::assign("n", db::sql::add(db::sql::col("n"), db::sql::val(1)))));
            REQUIRE(fx.rec->prepared[1] == "UPDATE \"t\" SET \"n\" = (\"n\" + ?)");
        });
}

TEST_CASE("db(sql): values accept column names as strings", "[db][sql]")
{
    std::vector<std::tuple<int64_t, std::string>> rows { { 1, "a" }, { 2, "b" } };

    auto clause = db::sql::values_clause(rows, "id", "name");
    REQUIRE(clause.identifiers().size() == 2);
    REQUIRE(clause.binds().size() == 4);

    auto fx = make_fixture();
    run(
        [&](net::any_io_executor ex) -> net::awaitable<void>
        {
            auto sess = co_await db::session::connect(ex, fx.name, "");
            co_await sess.query(db::sql::insert_into("t").values(rows, "id", "name"));
            REQUIRE(fx.rec->prepared[0] == "INSERT INTO \"t\" (\"id\", \"name\") VALUES (?, ?), (?, ?)");
            REQUIRE(fmt_params(fx.rec->executed[0]) == std::vector<std::string> { "1", "'a'", "2", "'b'" });
        });
}

TEST_CASE("db(sql): select columns list and star", "[db][sql]")
{
    auto fx = make_fixture();
    run(
        [&](net::any_io_executor ex) -> net::awaitable<void>
        {
            auto sess = co_await db::session::connect(ex, fx.name, "");

            REQUIRE(sess.render(db::sql::select().columns("id", "name").from("t"))
                    == "SELECT \"id\", \"name\" FROM \"t\"");
            REQUIRE(sess.render(db::sql::select().columns({ "id", "name" }).from("t"))
                    == "SELECT \"id\", \"name\" FROM \"t\"");
            REQUIRE(sess.render(db::sql::select().column(db::sql::star()).from("t")) == "SELECT * FROM \"t\"");
        });
}

TEST_CASE("db(sql): builders convert to statement directly", "[db][sql]")
{
    // build() 仍是显式入口；隐式转换只是让 session 调用处省掉它。
    db::statement converted = db::sql::select()
                                  .column(db::identifier_parts{"id"})
                                  .from(db::identifier_parts{"t"});
    REQUIRE(converted.kind() == db::statement_kind::select);

    auto fx = make_fixture();
    run(
        [&](net::any_io_executor ex) -> net::awaitable<void>
        {
            auto sess = co_await db::session::connect(ex, fx.name, "");

            co_await sess.query(db::sql::select()
                                    .column(db::identifier_parts{"id"})
                                    .from(db::identifier_parts{"t"})
                                    .where(db::sql::eq(db::sql::col(db::identifier_parts{"id"}),
                                                       db::sql::val(7))));
            REQUIRE(fx.rec->prepared[0] == "SELECT \"id\" FROM \"t\" WHERE \"id\" = ?");
            REQUIRE(fmt_params(fx.rec->executed[0]) == std::vector<std::string> { "7" });

            // stmt / render 同样接收 builder。
            auto st = sess.stmt(db::sql::delete_from(db::identifier_parts{"t"})
                                    .where(db::sql::eq(db::sql::col(db::identifier_parts{"id"}),
                                                       db::sql::val(9))));
            co_await st.execute();
            REQUIRE(fx.rec->prepared[1] == "DELETE FROM \"t\" WHERE \"id\" = ?");
            REQUIRE(fmt_params(fx.rec->executed[1]) == std::vector<std::string> { "9" });

            REQUIRE(sess.render(db::sql::select()
                                    .column(db::identifier_parts{"id"})
                                    .from(db::identifier_parts{"t"}))
                    == "SELECT \"id\" FROM \"t\"");

            // 嵌套位置（INSERT ... SELECT、派生表）同样接受 builder。
            REQUIRE(sess.render(db::sql::insert_into(db::identifier_parts{"archive"})
                                    .from_select(db::sql::select()
                                                     .column(db::identifier_parts{"id"})
                                                     .from(db::identifier_parts{"t"})))
                    == "INSERT INTO \"archive\" SELECT \"id\" FROM \"t\"");

            REQUIRE(sess.render(db::sql::select()
                                    .column(db::identifier_parts{"id"})
                                    .from(db::sql::select()
                                              .column(db::identifier_parts{"id"})
                                              .from(db::identifier_parts{"t"}),
                                          "x"))
                    == "SELECT \"id\" FROM (SELECT \"id\" FROM \"t\") AS \"x\"");
        });
}

TEST_CASE("db(sql): derived tables compile as nested statements", "[db][sql]")
{
    auto fx = make_fixture();
    run(
        [&](net::any_io_executor ex) -> net::awaitable<void>
        {
            auto sess = co_await db::session::connect(ex, fx.name, "");

            auto recent = db::sql::select()
                              .column(db::identifier_parts{"user_id"})
                              .column(db::sql::count(), "n")
                              .from(db::identifier_parts{"orders"})
                              .group_by(db::identifier_parts{"user_id"})
                              .build();

            // 派生表 JOIN：子查询在执行时由同一方言递归编译。
            co_await sess.query(db::sql::select()
                                    .column(db::sql::col(db::identifier_parts{"u", "id"}))
                                    .column(db::sql::col(db::identifier_parts{"r", "n"}))
                                    .from(db::identifier_parts{"users"}, "u")
                                    .join(db::join_type::left,
                                          recent,
                                          "r",
                                          db::sql::eq(db::sql::col(db::identifier_parts{"u", "id"}),
                                                      db::sql::col(db::identifier_parts{"r", "user_id"})))
                                    .build());
            REQUIRE(fx.rec->raw[0]
                    == "SELECT \"u\".\"id\", \"r\".\"n\" FROM \"users\" AS \"u\" LEFT JOIN (SELECT "
                       "\"user_id\", COUNT(*) AS \"n\" FROM \"orders\" GROUP BY \"user_id\") AS \"r\" ON "
                       "(\"u\".\"id\" = \"r\".\"user_id\")");

            // 派生表 FROM。
            auto inner = db::sql::select()
                             .column(db::identifier_parts{"id"})
                             .from(db::identifier_parts{"t"})
                             .build();
            co_await sess.query(db::sql::select()
                                    .column(db::identifier_parts{"id"})
                                    .from(inner, "x")
                                    .build());
            REQUIRE(fx.rec->raw[1] == "SELECT \"id\" FROM (SELECT \"id\" FROM \"t\") AS \"x\"");

            // 派生表必须带别名。
            REQUIRE_THROWS_AS(db::sql::select()
                                  .column(db::identifier_parts{"id"})
                                  .from(std::move(inner), "")
                                  .build(),
                              std::invalid_argument);
        });
}

TEST_CASE("db(sql): raw table sources render from and join", "[db][sql]")
{
    auto fx = make_fixture();
    run(
        [&](net::any_io_executor ex) -> net::awaitable<void>
        {
            auto sess = co_await db::session::connect(ex, fx.name, "");

            db::fragment source;
            source += db::sql::make_ident("detect_component");
            source += " AS ";
            source += db::sql::make_ident("dw");
            source += " FORCE INDEX(";
            source += db::sql::make_ident("_idx_program_time");
            source += ")";

            db::fragment json_table;
            json_table += "JSON_TABLE(";
            json_table += db::sql::make_ident("dw.defect_name");
            json_table += ", '$[*]' COLUMNS(defect_name TEXT PATH '$'))";

            auto const q = db::sql::select()
                               .column(db::sql::col("jt.defect_name"), "name")
                               .column(db::sql::count(), "count")
                               .from_raw(source)
                               .join_raw(db::join_type::inner, json_table, "jt", db::sql::expr {})
                               .where(db::sql::eq(db::sql::col("dw.program_id"), db::sql::val(1)))
                               .group_by(db::sql::col("jt.defect_name"))
                               .order_by(db::sql::col("count"), true)
                               .build();
            REQUIRE(sess.render(q)
                    == "SELECT \"jt\".\"defect_name\" AS \"name\", COUNT(*) AS \"count\" FROM "
                       "\"detect_component\" AS \"dw\" FORCE INDEX(\"_idx_program_time\") INNER JOIN "
                       "JSON_TABLE(\"dw\".\"defect_name\", '$[*]' COLUMNS(defect_name TEXT PATH '$')) AS "
                       "\"jt\" WHERE \"dw\".\"program_id\" = ? GROUP BY \"jt\".\"defect_name\" ORDER BY "
                       "\"count\" DESC");

            REQUIRE_THROWS_AS(db::sql::select().from_raw(db::fragment {}).build(), std::invalid_argument);
        });
}

TEST_CASE("db(sql): with clause renders ctes and recursion", "[db][sql]")
{
    auto fx = make_fixture();
    run(
        [&](net::any_io_executor ex) -> net::awaitable<void>
        {
            auto sess = co_await db::session::connect(ex, fx.name, "");

            auto inner = db::sql::select()
                             .column(db::identifier_parts{"id"})
                             .from(db::identifier_parts{"t"})
                             .build();

            co_await sess.query(db::sql::select()
                                    .column(db::identifier_parts{"id"})
                                    .from(db::identifier_parts{"recent"})
                                    .with(db::sql::cte("recent", inner))
                                    .build());
            REQUIRE(fx.rec->raw[0] == "WITH \"recent\" AS (SELECT \"id\" FROM \"t\") SELECT \"id\" FROM \"recent\"");

            // 列别名 + RECURSIVE 关键字。
            co_await sess.query(db::sql::select()
                                    .column(db::identifier_parts{"id"})
                                    .from(db::identifier_parts{"tree"})
                                    .with_recursive(db::sql::cte(
                                        "tree",
                                        { db::identifier_parts{"id"}, db::identifier_parts{"depth"} },
                                        inner))
                                    .build());
            REQUIRE(fx.rec->raw[1]
                    == "WITH RECURSIVE \"tree\" (\"id\", \"depth\") AS (SELECT \"id\" FROM \"t\") SELECT "
                       "\"id\" FROM \"tree\"");

            // 多条 CTE 按顺序用逗号连接（每条各用一份 statement：单次编译内占位名必须唯一）。
            auto inner2 = db::sql::select()
                              .column(db::identifier_parts{"id"})
                              .from(db::identifier_parts{"t"})
                              .build();
            co_await sess.query(db::sql::select()
                                    .column(db::identifier_parts{"id"})
                                    .from(db::identifier_parts{"a"})
                                    .with({ db::sql::cte("a", inner), db::sql::cte("b", inner2) })
                                    .build());
            REQUIRE(fx.rec->raw[2]
                    == "WITH \"a\" AS (SELECT \"id\" FROM \"t\"), \"b\" AS (SELECT \"id\" FROM \"t\") SELECT "
                       "\"id\" FROM \"a\"");
        });
}

TEST_CASE("db(sql): insert from select reuses the structured column list", "[db][sql]")
{
    auto fx = make_fixture();
    run(
        [&](net::any_io_executor ex) -> net::awaitable<void>
        {
            auto sess = co_await db::session::connect(ex, fx.name, "");

            auto src = db::sql::select()
                           .column(db::identifier_parts{"id"})
                           .column(db::identifier_parts{"name"})
                           .from(db::identifier_parts{"t"})
                           .build();

            REQUIRE(sess.render(db::sql::insert_into(db::identifier_parts { "archive" }).columns("id").from_select(src))
                    == R"(INSERT INTO "archive" ("id") SELECT "id", "name" FROM "t")");
            REQUIRE(sess.render(
                        db::sql::insert_into(db::identifier_parts { "archive" }).columns("id", "name").from_select(src))
                    == R"(INSERT INTO "archive" ("id", "name") SELECT "id", "name" FROM "t")");

            auto ins = db::sql::insert_into(db::identifier_parts{"archive"})
                           .columns({ db::identifier_parts{"id"}, db::identifier_parts{"name"} })
                           .from_select(src)
                           .returning({ db::identifier_parts{"id"} })
                           .build();
            co_await sess.query(std::move(ins));
            REQUIRE(fx.rec->raw[0]
                    == "INSERT INTO \"archive\" (\"id\", \"name\") SELECT \"id\", \"name\" FROM \"t\" "
                       "RETURNING \"id\"");

            // 不带列清单时仍可 INSERT ... SELECT。
            co_await sess.query(db::sql::insert_into(db::identifier_parts{"archive"}).from_select(src).build());
            REQUIRE(fx.rec->raw[1] == "INSERT INTO \"archive\" SELECT \"id\", \"name\" FROM \"t\"");
        });
}

TEST_CASE("db(sql): exists/in subqueries and row locks", "[db][sql]")
{
    auto fx = make_fixture();
    run(
        [&](net::any_io_executor ex) -> net::awaitable<void>
        {
            auto sess = co_await db::session::connect(ex, fx.name, "");

            auto inner = db::sql::select()
                             .column(db::identifier_parts{"id"})
                             .from(db::identifier_parts{"u"})
                             .build();
            auto inner2 = inner;

            co_await sess.query(db::sql::select()
                                    .column(db::identifier_parts{"id"})
                                    .from(db::identifier_parts{"t"})
                                    .where_exists(inner)
                                    .build());
            REQUIRE(fx.rec->raw[0] == "SELECT \"id\" FROM \"t\" WHERE EXISTS (SELECT \"id\" FROM \"u\")");

            co_await sess.query(db::sql::select()
                                    .column(db::identifier_parts{"id"})
                                    .from(db::identifier_parts{"t"})
                                    .where_not_exists(inner2)
                                    .build());
            REQUIRE(fx.rec->raw[1] == "SELECT \"id\" FROM \"t\" WHERE NOT EXISTS (SELECT \"id\" FROM \"u\")");

            co_await sess.query(db::sql::select()
                                    .column(db::identifier_parts{"id"})
                                    .from(db::identifier_parts{"t"})
                                    .where_in(db::identifier_parts{"id"}, inner)
                                    .build());
            REQUIRE(fx.rec->raw[2] == "SELECT \"id\" FROM \"t\" WHERE \"id\" IN (SELECT \"id\" FROM \"u\")");

            // 行锁：默认方言渲染标准 FOR UPDATE / FOR SHARE。
            co_await sess.query(db::sql::select()
                                    .column(db::identifier_parts{"id"})
                                    .from(db::identifier_parts{"t"})
                                    .for_update()
                                    .build());
            REQUIRE(fx.rec->raw[3] == "SELECT \"id\" FROM \"t\" FOR UPDATE");

            co_await sess.query(db::sql::select()
                                    .column(db::identifier_parts{"id"})
                                    .from(db::identifier_parts{"t"})
                                    .for_share(false, true)
                                    .build());
            REQUIRE(fx.rec->raw[4] == "SELECT \"id\" FROM \"t\" FOR SHARE SKIP LOCKED");

            // NOWAIT 与 SKIP LOCKED 互斥，编译期抛错。
            auto bad = db::sql::select()
                           .column(db::identifier_parts{"id"})
                           .from(db::identifier_parts{"t"})
                           .for_update(true, true)
                           .build();
            REQUIRE_THROWS_AS(db::ansi_dialect().compile(bad), std::invalid_argument);
        });
}

TEST_CASE("db(sql): structured values validate upsert update columns", "[db][sql]")
{
    using row = std::tuple<int>;
    std::vector<row> rows { { 1 } };

    auto bad = db::sql::insert_into(db::identifier_parts{"t"})
                   .values(rows, db::identifier_parts{"id"})
                   .on_conflict_update({ db::identifier_parts{"id"} }, { db::identifier_parts{"age"} });
    REQUIRE_THROWS_AS(bad.build(), std::invalid_argument);

    // 结构化 VALUES 的行数为 0 → 与原始 VALUES 缺失一样被拒绝。
    auto empty = db::sql::insert_into(db::identifier_parts{"t"}).values(db::insert_values {});
    REQUIRE_THROWS_AS(empty.build(), std::invalid_argument);
}

TEST_CASE("db(sql): date_add renders cross-dialect time arithmetic", "[db][sql]")
{
    using namespace db::sql;

    auto const from = db::identifier_parts { "t" };

    // amount 走绑定参数：ANSI 形如 `(base + :p * INTERVAL '1' MINUTE)`，只带一个绑定值。
    auto st = select().column(add_minutes(now(), 5)).from(from).build();
    auto frag = db::ansi_dialect().compile(st);
    REQUIRE(frag.text().find(" + ") != std::string::npos);
    REQUIRE(frag.text().find("INTERVAL '1' MINUTE") != std::string::npos);
    // 值只以占位符出现：整条语句恰好一个绑定（5 被参数化）。
    REQUIRE(frag.binds().size() == 1);
    REQUIRE(frag.text().find("* INTERVAL") != std::string::npos);

    // 各单位映射成对应关键字。
    for (auto [unit, word] : std::array<std::pair<expr_interval_add::unit, std::string_view>, 4> {
             { { expr_interval_add::unit::second, "SECOND" },
               { expr_interval_add::unit::minute, "MINUTE" },
               { expr_interval_add::unit::hour, "HOUR" },
               { expr_interval_add::unit::day, "DAY" } } })
    {
        auto one = select().column(date_add(now(), 1, unit)).from(from).build();
        REQUIRE(db::ansi_dialect().compile(one).text().find(word) != std::string::npos);
    }

    // 便捷入口覆盖四个单位：绑定值原样透传。
    struct convention
    {
        expr (*make)(expr, std::int64_t);
        std::string_view word;
    };
    for (auto const& c : std::array {
             convention { &add_seconds, "SECOND" },
             convention { &add_minutes, "MINUTE" },
             convention { &add_hours, "HOUR" },
             convention { &add_days, "DAY" },
         })
    {
        auto q = select().column(c.make(now(), 7)).from(from).build();
        auto f = db::ansi_dialect().compile(q);
        REQUIRE(f.text().find(c.word) != std::string::npos);
        REQUIRE(f.text().find("INTERVAL '1' ") != std::string::npos);
        REQUIRE(f.binds().size() == 1);
        REQUIRE(std::get<std::int64_t>(f.binds()[0].value) == 7);
    }

    // 减时间就是负区间：绑定为负，SQL 拼写与加法完全一样。
    auto minus = select().column(add_minutes(now(), -3)).from(from).build();
    auto combined = db::ansi_dialect().compile(minus);
    REQUIRE(combined.text().find("INTERVAL '1' MINUTE") != std::string::npos);
    REQUIRE(combined.text().find(" + ") != std::string::npos);
    REQUIRE(combined.binds().size() == 1);
    REQUIRE(std::get<std::int64_t>(combined.binds()[0].value) == -3);
}

TEST_CASE("db(sql): SELECT without FROM serves as INSERT row source", "[db][sql]")
{
    // `SELECT 1, CURRENT_TIMESTAMP`：无 FROM 是标准写法，也是 INSERT ... SELECT 的行源。
    auto const row = db::sql::select()
                         .column(db::sql::val(1), "a")
                         .column(db::sql::now(), "b")
                         .build();
    auto const frag = db::ansi_dialect().compile(row);
    REQUIRE(frag.text().find("SELECT ") == 0);
    REQUIRE(frag.text().find(" FROM ") == std::string::npos);
    REQUIRE(frag.text().find("CURRENT_TIMESTAMP") != std::string::npos);
    REQUIRE(frag.binds().size() == 1);

    auto const insert = db::sql::insert_into(db::identifier_parts { "t" })
                            .columns({ "a", "b" })
                            .from_select(row)
                            .build();
    auto const ins = db::ansi_dialect().compile(insert);
    REQUIRE(ins.text().find("INSERT INTO") == 0);
    REQUIRE(ins.text().find("SELECT") != std::string::npos);
    REQUIRE(ins.text().find(" FROM ") == std::string::npos);
    REQUIRE(ins.binds().size() == 1);

    // JOIN / 行锁没有作用的表，仍要提前报错。
    REQUIRE_THROWS_AS(db::sql::select()
                          .column(db::sql::val(1))
                          .join(db::join_type::inner, "u", "u", db::sql::eq(db::sql::val(1), db::sql::val(1)))
                          .build(),
                      std::invalid_argument);
    REQUIRE_THROWS_AS(db::sql::select().column(db::sql::val(1)).for_update().build(), std::invalid_argument);
}

#if HTTPLIB_TEST_DATABASE_MYSQL
TEST_CASE("db(sql): mysql dialect compiles upsert and validates pagination", "[db][sql]")
{
    auto const& d = db::detail::mysql_sql_dialect();

    // upsert：整句编译后应有 MySQL 的 ON DUPLICATE KEY UPDATE 尾部。
    auto ins = db::sql::insert_into(db::identifier_parts{"t"})
                   .values(db::fragment { "VALUES (1)" })
                   .on_conflict_update({ db::identifier_parts{"name"}, db::identifier_parts{"age"} })
                   .build();
    auto compiled = d.compile(ins);
    REQUIRE(compiled.text().find(" AS new ON DUPLICATE KEY UPDATE ") != std::string::npos);

    // MySQL 用主键判定冲突，显式冲突键应被忽略。每列赋值渲染成 `col = new.col`，
    // 左右两侧各登记一个标识符引用，加上表本身 = 3；带/不带 target 必须一致。
    auto with_target = db::sql::insert_into(db::identifier_parts{"t"})
                           .values(db::fragment { "VALUES (1)" })
                           .on_conflict_update({ db::identifier_parts{"id"} }, { db::identifier_parts{"name"} })
                           .build();
    auto no_target = db::sql::insert_into(db::identifier_parts{"t"})
                         .values(db::fragment { "VALUES (1)" })
                         .on_conflict_update({ db::identifier_parts{"name"} })
                         .build();
    REQUIRE(d.compile(with_target).identifiers().size() == 3);
    REQUIRE(d.compile(with_target).identifiers().size() == d.compile(no_target).identifiers().size());

    // 更新列为空则无法生成 upsert（用结构体形态绕开空 initializer_list 的重载歧义）。
    auto const empty_target = std::array<db::identifier_parts, 1> { db::identifier_parts{"id"} };
    auto empty_update = db::sql::insert_into(db::identifier_parts{"t"})
                            .values(db::fragment { "VALUES (1)" })
                            .on_conflict_update(std::span<db::identifier_parts const>(empty_target),
                                                std::span<db::identifier_parts const>())
                            .build();
    REQUIRE_THROWS_AS(d.compile(empty_update), std::invalid_argument);

    // DO NOTHING：MySQL 没有该语法，用 INSERT IGNORE 模拟。
    auto do_nothing = db::sql::insert_into(db::identifier_parts{"t"})
                          .values(db::fragment { "VALUES (1)" })
                          .on_conflict_do_nothing()
                          .build();
    REQUIRE(d.compile(do_nothing).text().find("INSERT IGNORE INTO ") != std::string::npos);

    // MySQL 不支持 RETURNING。
    auto ret = db::sql::insert_into(db::identifier_parts{"t"})
                   .values(db::fragment { "VALUES (1)" })
                   .returning({ db::identifier_parts{"id"} })
                   .build();
    REQUIRE_THROWS_AS(d.compile(ret), std::invalid_argument);

    // MySQL 的 OFFSET 必须与 LIMIT 同时出现。
    auto sel = db::sql::select()
                   .column(db::identifier_parts{"id"})
                   .from(db::identifier_parts{"t"})
                   .offset(5)
                   .build();
    REQUIRE_THROWS_AS(d.compile(sel), std::invalid_argument);

    // MySQL 的单表 UPDATE / DELETE 支持 ORDER BY + LIMIT。
    auto upd = db::sql::update(db::identifier_parts{"t"})
                   .set(db::sql::eq(1, db::identifier_parts{"n"}))
                   .order_by(db::identifier_parts{"id"})
                   .limit(3)
                   .build();
    auto upd_sql = d.compile(upd).text();
    REQUIRE(upd_sql.find(" ORDER BY ") != std::string::npos);
    REQUIRE(upd_sql.find(" LIMIT ") != std::string::npos);

    // 但不支持 OFFSET。
    auto upd_off = db::sql::update(db::identifier_parts{"t"})
                       .set(db::sql::eq(1, db::identifier_parts{"n"}))
                       .limit(3)
                       .offset(1)
                       .build();
    REQUIRE_THROWS_AS(d.compile(upd_off), std::invalid_argument);

    // date_add 渲染成 DATE_ADD(base, INTERVAL n MINUTE)；n 保持占位，单位固定关键字。
    auto date_added = db::sql::select()
                          .column(db::sql::add_minutes(db::sql::now(), 30))
                          .from(db::identifier_parts{"t"})
                          .build();
    auto const date_frag = d.compile(date_added);
    auto const& date_sql = date_frag.text();
    REQUIRE(date_sql.find("DATE_ADD(") != std::string::npos);
    REQUIRE(date_sql.find("INTERVAL ") != std::string::npos);
    REQUIRE(date_sql.find("MINUTE") != std::string::npos);
    REQUIRE(date_frag.binds().size() == 1);
    REQUIRE(std::get<std::int64_t>(date_frag.binds()[0].value) == 30);

    // 减时间是负区间（DATE_ADD 接受负数），不生成 DATE_SUB：只有绑定为负。
    auto subtracted = db::sql::select()
                          .column(db::sql::add_minutes(db::sql::now(), -30))
                          .from(db::identifier_parts{"t"})
                          .build();
    auto const sub_frag = d.compile(subtracted);
    REQUIRE(sub_frag.text().find("DATE_ADD(") != std::string::npos);
    REQUIRE(sub_frag.text().find("DATE_SUB") == std::string::npos);
    REQUIRE(std::get<std::int64_t>(sub_frag.binds()[0].value) == -30);

    // upsert 的 SET 是结构化赋值：`new.{col}` 由方言渲染，可参与运算。
    auto expr_upsert = db::sql::insert_into(db::identifier_parts{"t"})
                           .values(db::fragment { "VALUES (1)" })
                           .on_conflict_set({ db::sql::assign(
                               db::identifier_parts{"n"},
                               db::sql::add(db::sql::incoming(db::identifier_parts{"n"}), db::sql::val(1))) })
                           .build();
    // 已有行列引用自动限定为目标表列，即使整句带了 `AS new` 也不会歧义。
    auto existing_col_upsert
        = db::sql::insert_into(db::identifier_parts { "t" })
              .values(db::fragment { "VALUES (1)" })
              .on_conflict_set(
                  { db::sql::assign(db::identifier_parts { "id" },
                                    db::sql::func("LAST_INSERT_ID", db::sql::col(db::identifier_parts { "id" }))) })
              .build();
    auto mixed_upsert
        = db::sql::insert_into(db::identifier_parts { "t" })
              .values(db::fragment { "VALUES (1)" })
              .on_conflict_set({ db::sql::assign(db::identifier_parts { "n" },
                                                 db::sql::add(db::sql::incoming(db::identifier_parts { "n" }),
                                                              db::sql::col(db::identifier_parts { "n" }))) })
              .build();
    auto qualified_col_upsert
        = db::sql::insert_into(db::identifier_parts { "t" })
              .values(db::fragment { "VALUES (1)" })
              .on_conflict_set({ db::sql::assign(
                  db::identifier_parts { "n" },
                  db::sql::func("COALESCE", db::sql::col(db::identifier_parts { "u", "n" }), db::sql::val(0))) })
              .build();
    auto sub_select = db::sql::select()
                          .column(db::sql::col(db::identifier_parts { "id" }))
                          .from(db::identifier_parts { "u" })
                          .build();
    auto subquery_upsert = db::sql::insert_into(db::identifier_parts { "t" })
                               .values(db::fragment { "VALUES (1)" })
                               .on_conflict_set({ db::sql::assign(db::identifier_parts { "n" },
                                                                  db::sql::subquery(std::move(sub_select))) })
                               .build();
    auto fx = make_fixture({}, &d);
    run(
        [&](net::any_io_executor ex) -> net::awaitable<void>
        {
            auto sess = co_await db::session::connect(ex, fx.name, "");
            REQUIRE(sess.render(expr_upsert)
                    == "INSERT INTO \"t\" VALUES (1) AS new ON DUPLICATE KEY UPDATE \"n\" = (new.\"n\" + ?)");
            REQUIRE(sess.render(existing_col_upsert)
                    == "INSERT INTO \"t\" VALUES (1) AS new ON DUPLICATE KEY UPDATE "
                       "\"id\" = LAST_INSERT_ID(\"t\".\"id\")");
            REQUIRE(sess.render(mixed_upsert)
                    == "INSERT INTO \"t\" VALUES (1) AS new ON DUPLICATE KEY UPDATE "
                       "\"n\" = (new.\"n\" + \"t\".\"n\")");
            REQUIRE(sess.render(qualified_col_upsert)
                    == "INSERT INTO \"t\" VALUES (1) AS new ON DUPLICATE KEY UPDATE "
                       "\"n\" = COALESCE(\"u\".\"n\", ?)");
            // 子查询内部的列属于子查询自己的表作用域，不继承外层的 `t.` 限定。
            REQUIRE(sess.render(subquery_upsert)
                    == "INSERT INTO \"t\" VALUES (1) AS new ON DUPLICATE KEY UPDATE "
                       "\"n\" = (SELECT \"id\" FROM \"u\")");
        });
}

TEST_CASE("db(sql): mysql multi-table update uses a comma list", "[db][sql]")
{
    auto fx = make_fixture({}, &db::detail::mysql_sql_dialect());
    run(
        [&](net::any_io_executor ex) -> net::awaitable<void>
        {
            auto sess = co_await db::session::connect(ex, fx.name, "");

            auto upd = db::sql::update(db::identifier_parts{"t"})
                           .set(db::sql::assign(db::identifier_parts{"n"}, db::sql::val(1)))
                           .from(db::identifier_parts{"u"}, "u")
                           .where(db::sql::eq(db::sql::col(db::identifier_parts{"t", "id"}),
                                              db::sql::col(db::identifier_parts{"u", "id"})))
                           .build();
            auto sql = sess.render(upd);
            // 来源进逗号列表，且没有 `FROM`。
            REQUIRE(sql.find("UPDATE \"t\", \"u\" AS \"u\" SET ") != std::string::npos);
            REQUIRE(sql.find(" FROM ") == std::string::npos);

            // UPDATE 目标别名合法（MySQL 支持 `UPDATE t AS x SET ...`）。
            auto aliased = db::sql::update(db::identifier_parts{"t"}, "x")
                               .set(db::sql::assign(db::identifier_parts{"n"}, db::sql::val(1)))
                               .build();
            REQUIRE(sess.render(aliased).find("UPDATE \"t\" AS \"x\" SET ") != std::string::npos);

            // 但别名 / 多表 DELETE 需要 `DELETE t FROM ...` 形态，暂不支持。
            REQUIRE_THROWS_AS(sess.render(db::sql::delete_from(db::identifier_parts{"t"}, "x").build()),
                              std::invalid_argument);
            REQUIRE_THROWS_AS(sess.render(db::sql::delete_from(db::identifier_parts{"t"})
                                              .using_(db::identifier_parts{"u"}, "u")
                                              .build()),
                              std::invalid_argument);

            // 多表 DML 不支持 ORDER BY / LIMIT。
            auto ordered = db::sql::update(db::identifier_parts{"t"})
                               .set(db::sql::assign(db::identifier_parts{"n"}, db::sql::val(1)))
                               .from(db::identifier_parts{"u"}, "u")
                               .order_by(db::identifier_parts{"id"})
                               .build();
            REQUIRE_THROWS_AS(sess.render(ordered), std::invalid_argument);
        });
}
#endif

#if HTTPLIB_TEST_DATABASE_SQLITE
TEST_CASE("db(sql): sqlite dialect renders explicit conflict target", "[db][sql]")
{
    auto fx = make_fixture({}, &db::detail::sqlite_sql_dialect());
    run(
        [&](net::any_io_executor ex) -> net::awaitable<void>
        {
            auto sess = co_await db::session::connect(ex, fx.name, "");

            // 显式冲突键：渲染成 `ON CONFLICT (target) DO UPDATE SET ...`。
            auto ins = db::sql::insert_into(db::identifier_parts{"t"})
                           .values(db::fragment { "VALUES (1, 'a')" })
                           .on_conflict_update({ db::identifier_parts{"id"} }, { db::identifier_parts{"name"} })
                           .build();
            co_await sess.query(std::move(ins));
            REQUIRE(fx.rec->raw[0]
                    == "INSERT INTO \"t\" VALUES (1, 'a') ON CONFLICT (\"id\") DO UPDATE SET \"name\" = excluded.\"name\"");

            // 无显式冲突键：沿用原行为（省略目标，适用于任意唯一约束）。
            auto no_target = db::sql::insert_into(db::identifier_parts{"t"})
                                 .values(db::fragment { "VALUES (1, 'a')" })
                                 .on_conflict_update({ db::identifier_parts{"name"} })
                                 .build();
            co_await sess.query(std::move(no_target));
            REQUIRE(fx.rec->raw[1]
                    == "INSERT INTO \"t\" VALUES (1, 'a') ON CONFLICT DO UPDATE SET \"name\" = excluded.\"name\"");

            // DO NOTHING：带/不带显式冲突键。
            auto do_nothing = db::sql::insert_into(db::identifier_parts{"t"})
                                  .values(db::fragment { "VALUES (1, 'a')" })
                                  .on_conflict_do_nothing({ db::identifier_parts{"id"} })
                                  .build();
            co_await sess.query(std::move(do_nothing));
            REQUIRE(fx.rec->raw[2]
                    == "INSERT INTO \"t\" VALUES (1, 'a') ON CONFLICT (\"id\") DO NOTHING");

            auto do_nothing_any = db::sql::insert_into(db::identifier_parts{"t"})
                                      .values(db::fragment { "VALUES (1, 'a')" })
                                      .on_conflict_do_nothing()
                                      .build();
            co_await sess.query(std::move(do_nothing_any));
            REQUIRE(fx.rec->raw[3] == "INSERT INTO \"t\" VALUES (1, 'a') ON CONFLICT DO NOTHING");

            // RETURNING：SQLite 支持，语法在语句末尾。
            auto ret = db::sql::insert_into(db::identifier_parts{"t"})
                           .values(db::fragment { "VALUES (1, 'a')" })
                           .returning({ db::identifier_parts{"id"} })
                           .build();
            co_await sess.query(std::move(ret));
            REQUIRE(fx.rec->raw[4] == "INSERT INTO \"t\" VALUES (1, 'a') RETURNING \"id\"");

            // SQLite 不支持行锁。
            auto locked = db::sql::select()
                              .column(db::identifier_parts{"id"})
                              .from(db::identifier_parts{"t"})
                              .for_update()
                              .build();
            REQUIRE_THROWS_AS(db::detail::sqlite_sql_dialect().compile(locked), std::invalid_argument);

            // upsert 的 SET 是结构化赋值：可引用本次插入值并参与运算。
            auto expr_upsert = db::sql::insert_into(db::identifier_parts{"t"})
                                   .values(db::fragment { "VALUES (1)" })
                                   .on_conflict_set({ db::sql::assign(
                                       db::identifier_parts{"n"},
                                       db::sql::add(db::sql::incoming(db::identifier_parts{"n"}),
                                                    db::sql::val(1))) })
                                   .build();
            REQUIRE(sess.render(expr_upsert)
                    == "INSERT INTO \"t\" VALUES (1) ON CONFLICT DO UPDATE SET \"n\" = (excluded.\"n\" + ?)");

            // date_add 渲染成 datetime(base, n || ' minutes')；n 保持占位。
            auto date_added = db::sql::select()
                                  .column(db::sql::add_minutes(db::sql::now(), 30))
                                  .from(db::identifier_parts{"t"})
                                  .build();
            auto const date_frag = db::detail::sqlite_sql_dialect().compile(date_added);
            auto const& date_sql = date_frag.text();
            REQUIRE(date_sql.find("datetime(") != std::string::npos);
            REQUIRE(date_sql.find("minutes") != std::string::npos);
            REQUIRE(date_frag.binds().size() == 1);
            REQUIRE(std::get<std::int64_t>(date_frag.binds()[0].value) == 30);

            // 减时间走负区间：`datetime(base, '-n minutes')`，SQLite 原生支持。
            auto subtracted = db::sql::select()
                                  .column(db::sql::add_minutes(db::sql::now(), -30))
                                  .from(db::identifier_parts{"t"})
                                  .build();
            auto const sub_frag = db::detail::sqlite_sql_dialect().compile(subtracted);
            REQUIRE(sub_frag.text().find("datetime(") != std::string::npos);
            REQUIRE(sub_frag.text().find("minutes") != std::string::npos);
            REQUIRE(std::get<std::int64_t>(sub_frag.binds()[0].value) == -30);
        });
}

TEST_CASE("db(sql): sqlite supports update-from but rejects delete using", "[db][sql]")
{
    auto const& d = db::detail::sqlite_sql_dialect();

    // SQLite 3.33+ 支持 `UPDATE ... FROM ...`。
    auto upd = db::sql::update(db::identifier_parts{"t"})
                   .set(db::sql::assign(db::identifier_parts{"n"}, db::sql::val(1)))
                   .from(db::identifier_parts{"u"}, "u")
                   .where(db::sql::eq(db::sql::col(db::identifier_parts{"t", "id"}),
                                      db::sql::col(db::identifier_parts{"u", "id"})))
                   .build();
    auto sql = d.compile(upd).text();
    REQUIRE(sql.find(" SET ") < sql.find(" FROM "));

    // SQLite 没有 `DELETE ... USING`，也没有 `DELETE FROM ... AS alias`。
    auto del = db::sql::delete_from(db::identifier_parts{"t"})
                   .using_(db::identifier_parts{"u"}, "u")
                   .build();
    REQUIRE_THROWS_AS(d.compile(del), std::invalid_argument);
    auto del_alias = db::sql::delete_from(db::identifier_parts{"t"}, "x").build();
    REQUIRE_THROWS_AS(d.compile(del_alias), std::invalid_argument);

    // 但 UPDATE 的目标别名是合法的（SQLite 3.25+）。
    auto upd_alias = db::sql::update(db::identifier_parts{"t"}, "x")
                         .set(db::sql::assign(db::identifier_parts{"n"}, db::sql::val(1)))
                         .build();
    REQUIRE(d.compile(upd_alias).text().find(" AS ") != std::string::npos);
}
#endif

TEST_CASE("db(sql): builder validation rejects incomplete statements", "[db][sql]")
{
    // SELECT 缺列仍报错；缺 FROM 合法（无 FROM 的常量 SELECT / INSERT ... SELECT 行源），
    // 但 JOIN 与行锁没有作用的表要报错。
    REQUIRE_THROWS_AS(db::sql::select().from(db::identifier_parts{"t"}).build(), std::invalid_argument);
    REQUIRE_NOTHROW(db::sql::select().column(db::identifier_parts{"c"}).build());
    REQUIRE_THROWS_AS(db::sql::select()
                          .column(db::identifier_parts{"c"})
                          .join(db::join_type::inner, "u", "u", db::sql::eq(db::sql::val(1), db::sql::val(1)))
                          .build(),
                      std::invalid_argument);
    REQUIRE_THROWS_AS(db::sql::select().column(db::identifier_parts{"c"}).for_update().build(), std::invalid_argument);

    // UPDATE 缺 SET。
    REQUIRE_THROWS_AS(db::sql::update(db::identifier_parts{"t"}).build(), std::invalid_argument);

    // INSERT 缺 VALUES。
    REQUIRE_THROWS_AS(db::sql::insert_into(db::identifier_parts{"t"}).build(), std::invalid_argument);

    // INSERT 不允许同时给 VALUES 与 SELECT 来源。
    auto src = db::sql::select().column(db::identifier_parts{"c"}).from(db::identifier_parts{"t"}).build();
    REQUIRE_THROWS_AS(db::sql::insert_into(db::identifier_parts{"t"})
                          .values(db::fragment { "VALUES (1)" })
                          .from_select(src)
                          .build(),
                      std::invalid_argument);

    // LIMIT / OFFSET 不接受负数。
    REQUIRE_THROWS_AS(
        db::sql::select().column(db::identifier_parts{"c"}).from(db::identifier_parts{"t"}).limit(-1),
        std::invalid_argument);
    REQUIRE_THROWS_AS(
        db::sql::select().column(db::identifier_parts{"c"}).from(db::identifier_parts{"t"}).offset(-1),
        std::invalid_argument);

    // 默认方言不支持 UPDATE / DELETE 的排序与限制。
    auto upd_tail = db::sql::update(db::identifier_parts{"t"})
                        .set(db::sql::eq(1, db::identifier_parts{"n"}))
                        .limit(5)
                        .build();
    REQUIRE_THROWS_AS(db::ansi_dialect().compile(upd_tail), std::invalid_argument);
}
