#include "db/backend.hpp"
#include "db/mysql/mysql_lex.hpp"
#include "db/registry.hpp"
#include "db/render.hpp"
#include "httplib/config.hpp"
#include "httplib/db/binder.hpp"
#include "httplib/db/error.hpp"
#include "httplib/db/exception.hpp"
#include "httplib/db/prepared_statement.hpp"
#include "httplib/db/result.hpp"
#include "httplib/db/session.hpp"
#include "httplib/db/sql_fragment.hpp"
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/io_context.hpp>
#include <catch2/catch_test_macros.hpp>
#include <exception>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace db = httplib::db;
namespace net = httplib::net;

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

        explicit recording_backend(std::shared_ptr<record> r, db::detail::sql_lex_rules rs = {})
            : rec(std::move(r))
            , rules(std::move(rs))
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
    make_fixture(db::detail::sql_lex_rules rules = {})
    {
        static int seq = 0;
        auto rec = std::make_shared<record>();
        auto name = "sql_test_backend_" + std::to_string(++seq);
        bool const ok = db::detail::register_backend(
            name,
            [rec, rules](net::any_io_executor, db::options const&) -> std::unique_ptr<db::detail::backend>
            { return std::make_unique<recording_backend>(rec, rules); });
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
} // namespace

TEST_CASE("db(sql): compose text and named params", "[db][sql]")
{
    db::sql_fragment q { "SELECT * FROM t" };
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
    db::sql_fragment pos { "SELECT :a, :b" };
    pos.bind(9).bind(10);
    REQUIRE(pos.binds().size() == 2);
    REQUIRE(pos.binds()[0].name.empty());
    REQUIRE(fmt_param(pos.binds()[0].value) == "9");
    REQUIRE(fmt_param(pos.binds()[1].value) == "10");

    // 同一片段内命名/位置混用：bind 时立即抛错，片段保持不变。
    REQUIRE_THROWS_AS(q.bind(9), db::db_exception);
    REQUIRE(q.binds().size() == 1);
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

    auto suffixed = q + db::sql_fragment { " ORDER BY 1" };
    REQUIRE(suffixed.text() == "SELECT * FROM t WHERE a = :a AND b = :b ORDER BY 1");
    REQUIRE(suffixed.binds().size() == 2);
}

TEST_CASE("db(sql): combining fragments rejects conflicts", "[db][sql]")
{
    SECTION("duplicate named parameter")
    {
        auto a = db::sql_fragment { " a = :x" };
        a.bind("x", 1);
        auto b = db::sql_fragment { " b = :x" };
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
        auto named = db::sql_fragment { " a = :x" };
        named.bind("x", 1);
        auto positional = db::sql_fragment { " b = :y" };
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
        auto a = db::sql_fragment { "SELECT {c} FROM t" };
        a.bind_ident_named("c", "v1");
        auto b = db::sql_fragment { " JOIN {c} ON 1" };
        b.bind_ident_named("c", "v2");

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
        auto a = db::sql_fragment { "SELECT {c} FROM t" };
        auto b = db::sql_fragment {}; // 无文本、无值参数，只有标识符
        b.bind_ident_named("c", "v");
        a += b;
        REQUIRE(a.text() == "SELECT {c} FROM t");
        REQUIRE(a.identifiers().size() == 1);
    }
}

TEST_CASE("db(sql): join fragments", "[db][sql]")
{
    db::sql_fragment a { "a = :a" };
    a.bind("a", 1);
    db::sql_fragment b { "b = :b" };
    b.bind("b", 2);

    auto all = db::join(" AND ", { a, b });
    REQUIRE(all.text() == "a = :a AND b = :b");
    REQUIRE(all.binds().size() == 2);

    std::vector<db::sql_fragment> parts { a, b };
    auto same = db::join(" OR ", parts);
    REQUIRE(same.text() == "a = :a OR b = :b");

    REQUIRE(db::join(", ", std::vector<db::sql_fragment> {}).text().empty());

    // 命名片段与位置片段混合：合并时立即抛错。
    db::sql_fragment pos { "c = :c" };
    pos.bind(3);
    REQUIRE_THROWS_AS(db::join(" AND ", { a, pos }), db::db_exception);

    // 不同名的命名标识符可以一起合并。
    db::sql_fragment ida { "SELECT {c} FROM {ta}" };
    ida.bind_ident_named("c", "x").bind_ident_named("ta", "t1");
    db::sql_fragment idb { " WHERE {d} = 1" };
    idb.bind_ident_named("d", "y");
    auto joined = db::join(" AND ", { ida, idb });
    REQUIRE(joined.identifiers().size() == 3);

    // 同名命名标识符在 join 合并时抛 duplicate_identifier。
    db::sql_fragment id1 { "SELECT {c} FROM t1" };
    id1.bind_ident_named("c", "a");
    db::sql_fragment id2 { "SELECT {c} FROM t2" };
    id2.bind_ident_named("c", "b");
    try
    {
        (void)db::join(" UNION ", { id1, id2 });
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
            auto extra = db::sql_fragment { "SELECT :a AS x" };
            extra.bind("a", 1).bind("b", 2);
            co_await sess.query(extra);
            REQUIRE(fx.rec->prepared.size() == 1);
            REQUIRE(fx.rec->prepared[0] == "SELECT ? AS x");
            REQUIRE(fmt_params(fx.rec->executed[0]) == std::vector<std::string> { "1" });

            // SQL 里的占位符没有绑定值 → 执行前抛错，不 prepare。
            auto missing = db::sql_fragment { "SELECT :a AS x, :b AS y" };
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
            auto too_few = db::sql_fragment { "SELECT :a AS x, :b AS y" };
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
            auto too_many = db::sql_fragment { "SELECT :a AS x" };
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
            auto quoted = db::sql_fragment { "SELECT ':b' AS s, :a AS x" };
            quoted.bind("a", 1);
            co_await sess.query(quoted);
            REQUIRE(fx.rec->prepared.size() == 2);
        });
}

TEST_CASE("db(sql): placeholder parsing follows the backend's comment rules", "[db][sql]")
{
    // MySQL 的 `#` 行注释：注释里的 `:tmp` 不是占位符。
    auto const mysql = db::detail::mysql_lex_rules();

    auto q = db::sql_fragment { "SELECT :a AS x # :tmp\n" };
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
    auto p = db::sql_fragment { "SELECT :a" };
    p.bind(1);
    p += p;
    REQUIRE(p.text() == "SELECT :aSELECT :a");
    REQUIRE(p.binds().size() == 2);

    auto named = db::sql_fragment { " a = :x" };
    named.bind("x", 1);
    REQUIRE_THROWS_AS(named += named, db::db_exception);
    REQUIRE(named.text() == " a = :x");
    REQUIRE(named.binds().size() == 1);
}

TEST_CASE("db(sql): query(sql) binds params without caching", "[db][sql]")
{
    auto fx = make_fixture();
    run(
        [&](net::any_io_executor ex) -> net::awaitable<void>
        {
            auto sess = co_await db::session::connect(ex, fx.name, "");

            db::sql_fragment q { "SELECT * FROM t WHERE id = :id AND name = :name" };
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

            db::sql_fragment q { "SELECT :a, :b, :c" };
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

            // query(sql_fragment) + 本次 bind：同名参数替换，不留下两个值。
            db::sql_fragment q { "SELECT :id AS x, :n AS y" };
            q.bind("id", 1).bind("n", 2);
            co_await sess.query(q, db::bind("id", 9));
            REQUIRE(fx.rec->executed[0].size() == 2);
            REQUIRE(fmt_params(fx.rec->executed[0]) == std::vector<std::string> { "9", "2" });

            // 同一个变参里的同名 bind 也按后者覆盖。
            co_await sess.query("SELECT :id AS x", db::bind("id", 7), db::bind("id", 8));
            REQUIRE(fmt_params(fx.rec->executed[1]) == std::vector<std::string> { "8" });

            // stmt 的三层参数：preset → bind() 默认 → 本次 bind，最终只留一个值。
            db::sql_fragment frag { "SELECT :a AS x" };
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
