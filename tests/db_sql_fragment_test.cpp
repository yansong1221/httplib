#include "db/backend.hpp"
#include "db/backend/mysql/mysql_lex.hpp"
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
#include <array>
#include <exception>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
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
        a.bind_ident("c", db::make_identifier_parts("v1"));
        auto b = db::sql_fragment { " JOIN {c} ON 1" };
        b.bind_ident("c", db::make_identifier_parts("v2"));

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
        b.bind_ident("c", db::make_identifier_parts("v"));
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
    ida.bind_ident("c", db::make_identifier_parts("x")).bind_ident("ta", db::make_identifier_parts("t1"));
    db::sql_fragment idb { " WHERE {d} = 1" };
    idb.bind_ident("d", db::make_identifier_parts("y"));
    auto joined = db::join(" AND ", { ida, idb });
    REQUIRE(joined.identifiers().size() == 3);

    // 同名命名标识符在 join 合并时抛 duplicate_identifier。
    db::sql_fragment id1 { "SELECT {c} FROM t1" };
    id1.bind_ident("c", db::make_identifier_parts("a"));
    db::sql_fragment id2 { "SELECT {c} FROM t2" };
    id2.bind_ident("c", db::make_identifier_parts("b"));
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

TEST_CASE("db(sql): eq factory generates unique placeholders", "[db][sql]")
{
    auto c1 = db::sql_fragment::eq(std::string("NG"), db::make_identifier_parts("state"));
    auto c2 = db::sql_fragment::eq(std::string("OK"), db::make_identifier_parts("state"));
    REQUIRE(c1.binds().size() == 1);
    REQUIRE(c1.identifiers().size() == 1);
    REQUIRE(c1.text().find("{col_") != std::string::npos);
    REQUIRE(c1.binds()[0].name.rfind("v_", 0) == 0);
    REQUIRE(c1.text() == "{" + c1.identifiers()[0].name + "} = :" + c1.binds()[0].name);
    REQUIRE(c1.binds()[0].name != c2.binds()[0].name);
    REQUIRE(c1.identifiers()[0].name != c2.identifiers()[0].name);

    auto both = db::sql_fragment::and_({ c1, c2 });
    REQUIRE(both.binds().size() == 2);
    REQUIRE(both.text().find(" AND ") != std::string::npos);

    auto q = db::sql_fragment { "WHERE 1 = 1" } + db::sql_fragment::eq(1, db::make_identifier_parts("t", "state"));
    REQUIRE(q.identifiers()[0].parts == db::make_identifier_parts("t", "state"));
}

TEST_CASE("db(sql): unique_ident/unique_param generate reusable placeholder tokens", "[db][sql]")
{
    auto ident = db::sql_fragment::unique_ident();
    auto ord = db::sql_fragment::unique_ident("ord");
    auto limit = db::sql_fragment::unique_param("limit");
    auto val = db::sql_fragment::unique_param();

    REQUIRE(ident.name != ord.name);
    REQUIRE(limit.name != val.name);
    REQUIRE(ident.text == "{" + ident.name + "}");
    REQUIRE(ord.text == "{" + ord.name + "}");
    REQUIRE(limit.text == ":" + limit.name);
    REQUIRE(val.text == ":" + val.name);
    REQUIRE(ord.name.rfind("ord_", 0) == 0);
    REQUIRE(limit.name.rfind("limit_", 0) == 0);
    REQUIRE(ident.name.rfind("col_", 0) == 0);
    REQUIRE(val.name.rfind("v_", 0) == 0);

    // 生成的 token 可直接手工拼装条件并登记绑定
    db::sql_fragment f { ord.text + " IS NOT NULL" };
    f.bind_ident(ord.name, db::make_identifier_parts("t", "c"));
    REQUIRE(f.text() == ord.text + " IS NOT NULL");
    REQUIRE(f.identifiers().size() == 1);
    REQUIRE(f.identifiers()[0].name == ord.name);
    REQUIRE(f.identifiers()[0].parts == db::make_identifier_parts("t", "c"));
}

TEST_CASE("db(sql): in_clause handles empty range and qualified names", "[db][sql]")
{
    auto empty = db::sql_fragment::in_clause(std::vector<int> {}, db::make_identifier_parts("id"));
    REQUIRE(empty.text() == "1 = 0");
    REQUIRE(empty.binds().empty());
    REQUIRE(empty.identifiers().empty());

    auto ids = db::sql_fragment::in_clause(std::vector<int64_t> { 1, 2, 3 }, db::make_identifier_parts("id"));
    REQUIRE(ids.binds().size() == 3);
    REQUIRE(ids.text().find("{col_") != std::string::npos);
    REQUIRE(ids.text().find(" IN (") != std::string::npos);
    for (auto const& b : ids.binds())
    {
        REQUIRE(ids.text().find(":" + b.name) != std::string::npos);
    }
    REQUIRE(ids.identifiers().size() == 1);

    auto names = db::sql_fragment::in_clause(std::vector<int64_t> { 4 }, db::make_identifier_parts("t", "id"));
    REQUIRE(names.identifiers().size() == 1);
    REQUIRE(names.identifiers()[0].parts == db::make_identifier_parts("t", "id"));
    REQUIRE(names.binds().size() == 1);
}

TEST_CASE("db(sql): is_null/is_not_null build null-check fragments", "[db][sql]")
{
    auto null_f = db::sql_fragment::is_null(db::make_identifier_parts("state"));
    REQUIRE(null_f.identifiers().size() == 1);
    REQUIRE(null_f.binds().empty());
    REQUIRE(null_f.text() == "{" + null_f.identifiers()[0].name + "} IS NULL");

    auto not_null = db::sql_fragment::is_not_null(db::make_identifier_parts("t", "state"));
    REQUIRE(not_null.identifiers().size() == 1);
    REQUIRE(not_null.identifiers()[0].parts == db::make_identifier_parts("t", "state"));
    REQUIRE(not_null.text() == "{" + not_null.identifiers()[0].name + "} IS NOT NULL");

    // 两个工厂生成的占位名互不冲突，可直接 and_ 合并
    auto both = db::sql_fragment::and_({ null_f, not_null });
    REQUIRE(both.identifiers().size() == 2);
    REQUIRE(both.identifiers()[0].name != both.identifiers()[1].name);
    REQUIRE(both.text().find(" IS NULL") != std::string::npos);
    REQUIRE(both.text().find(" IS NOT NULL") != std::string::npos);
}

TEST_CASE("db(sql): escape_like escapes wildcards and escape char", "[db][sql]")
{
    REQUIRE(db::escape_like("") == "");
    REQUIRE(db::escape_like("abc") == "abc");
    REQUIRE(db::escape_like("a%b_c") == "a~%b~_c");
    REQUIRE(db::escape_like("a~b") == "a~~b");
    REQUIRE(db::escape_like("a%b", '|') == "a|%b");
    REQUIRE(db::escape_like("a|b", '|') == "a||b");
    REQUIRE(db::escape_like("a_b", '|') == "a|_b");
}

TEST_CASE("db(sql): like factory binds pattern and emits ESCAPE", "[db][sql]")
{
    auto f = db::sql_fragment::like(db::escape_like("k_w%"), db::make_identifier_parts("name"));
    REQUIRE(f.binds().size() == 1);
    REQUIRE(f.identifiers().size() == 1);
    REQUIRE(f.binds()[0].name.rfind("v_", 0) == 0);
    REQUIRE(f.identifiers()[0].parts == db::make_identifier_parts("name"));
    REQUIRE(f.text() == "{" + f.identifiers()[0].name + "} LIKE :" + f.binds()[0].name + " ESCAPE '~'");

    auto qualified = db::sql_fragment::like("kw%", db::make_identifier_parts("t", "name"));
    REQUIRE(qualified.identifiers()[0].parts == db::make_identifier_parts("t", "name"));
    REQUIRE(qualified.binds().size() == 1);

    // 自定义转义符：ESCAPE 子句与 pattern 转义必须一致
    auto pipe = db::sql_fragment::like(db::escape_like("k_w", '|') + "%",
                                       db::make_identifier_parts("name"), '|');
    REQUIRE(pipe.text() == "{" + pipe.identifiers()[0].name + "} LIKE :" + pipe.binds()[0].name
                               + " ESCAPE '|'");
    REQUIRE(pipe.binds().size() == 1);

    // 非法转义符：破坏 SQL 字面量的 ' 与 \，以及不可见字符
    REQUIRE_THROWS_AS(db::sql_fragment::like("a", db::make_identifier_parts("c"), '\''),
                      std::invalid_argument);
    REQUIRE_THROWS_AS(db::sql_fragment::like("a", db::make_identifier_parts("c"), '\\'),
                      std::invalid_argument);
    REQUIRE_THROWS_AS(db::sql_fragment::like("a", db::make_identifier_parts("c"), '\n'),
                      std::invalid_argument);
    REQUIRE_THROWS_AS(db::sql_fragment::like("a", db::make_identifier_parts("c"), '\0'),
                      std::invalid_argument);
}

TEST_CASE("db(sql): bind_ident accepts dotted strings via implicit conversion", "[db][sql]")
{
    db::sql_fragment f { "{a}.{b}" };
    f.bind_ident("t.state");
    REQUIRE(f.identifiers().size() == 1);
    REQUIRE(f.identifiers()[0].name.empty());
    REQUIRE(f.identifiers()[0].parts == db::make_identifier_parts("t", "state"));

    db::sql_fragment g { "{c} LIKE :v" };
    g.bind_ident("c", "t.name");
    g.bind("v", std::string("kw"));
    REQUIRE(g.identifiers().size() == 1);
    REQUIRE(g.identifiers()[0].name == "c");
    REQUIRE(g.identifiers()[0].parts == db::make_identifier_parts("t", "name"));
    REQUIRE(g.binds().size() == 1);

    // 无点号时与单段等价
    db::sql_fragment h { "{a}" };
    h.bind_ident("state");
    REQUIRE(h.identifiers()[0].parts == db::make_identifier_parts("state"));

    // 畸形输入：空段 / 空串 / 空白，一律 invalid_identifier
    REQUIRE_THROWS_AS(db::sql_fragment { "{}" }.bind_ident("bad name"), db::db_exception);
    REQUIRE_THROWS_AS(db::sql_fragment { "{}" }.bind_ident("t."), db::db_exception);
    REQUIRE_THROWS_AS(db::sql_fragment { "{}" }.bind_ident(".t"), db::db_exception);
    REQUIRE_THROWS_AS(db::sql_fragment { "{}" }.bind_ident("t..u"), db::db_exception);
    REQUIRE_THROWS_AS(db::sql_fragment { "{}" }.bind_ident(""), db::db_exception);
    REQUIRE_THROWS_AS((void)db::bind_ident("t."), db::db_exception);
    REQUIRE_THROWS_AS((void)db::bind_ident("c", ".t"), db::db_exception);

    auto positional = db::bind_ident("t.col");
    REQUIRE(positional.name.empty());
    REQUIRE(positional.parts == db::make_identifier_parts("t", "col"));
    auto named = db::bind_ident("c", "t.col");
    REQUIRE(named.name == "c");
    REQUIRE(named.parts == db::make_identifier_parts("t", "col"));
}

TEST_CASE("db(sql): identifier_parts dotted and list construction", "[db][sql]")
{
    auto dotted = db::identifier_parts("t.user");
    REQUIRE(dotted == db::make_identifier_parts("t", "user"));
    REQUIRE(dotted.size() == 2);
    REQUIRE(!dotted.empty());
    REQUIRE(dotted[0] == "t");
    REQUIRE(dotted[1] == "user");

    auto list = db::identifier_parts { "t", "user" };
    REQUIRE(list == dotted);
    REQUIRE(!(list != dotted));

    // 单段点分与列表形式等价
    REQUIRE(db::identifier_parts("col") == db::make_identifier_parts("col"));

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
    auto asc = db::sql_fragment::order_clause(db::make_identifier_parts("t", "create_time"));
    REQUIRE(asc.identifiers().size() == 1);
    REQUIRE(asc.binds().empty());
    REQUIRE(asc.text() == "{" + asc.identifiers()[0].name + "}");
    REQUIRE(asc.identifiers()[0].parts == db::make_identifier_parts("t", "create_time"));

    auto desc = db::sql_fragment::order_clause(db::make_identifier_parts("id"), true);
    REQUIRE(desc.text() == "{" + desc.identifiers()[0].name + "} DESC");

    // 多列排序：前缀与分隔由调用方组合
    auto multi = db::sql_fragment { " ORDER BY " }
                 + db::join(", ", std::vector<db::sql_fragment> { asc, desc });
    REQUIRE(multi.text() == " ORDER BY {" + asc.identifiers()[0].name + "}, {"
                                + desc.identifiers()[0].name + "} DESC");
    REQUIRE(multi.identifiers().size() == 2);
}

TEST_CASE("db(sql): order_by builds full order clause", "[db][sql]")
{
    REQUIRE(db::sql_fragment::order_by({}).empty());

    // 排序键可直接传点分字符串（identifier_parts 隐式转换），也可显式分段
    auto clause = db::sql_fragment::order_by({
        { db::make_identifier_parts("t", "a") },
        { "t.b", true },
    });
    REQUIRE(clause.identifiers().size() == 2);
    REQUIRE(clause.binds().empty());
    REQUIRE(clause.text() == " ORDER BY {" + clause.identifiers()[0].name + "}, {"
                                 + clause.identifiers()[1].name + "} DESC");
    REQUIRE(clause.identifiers()[0].parts == db::make_identifier_parts("t", "a"));
    REQUIRE(clause.identifiers()[1].parts == db::make_identifier_parts("t", "b"));

    // 链式追加与聚合初始化产出同构片段（占位名各自唯一，不能比较全文）
    auto chained = db::sql_fragment::order_by(
        db::sql_fragment::order_keys {}.add("t.a").add("t.b", true));
    REQUIRE(chained.identifiers().size() == 2);
    REQUIRE(chained.identifiers()[0].parts == db::make_identifier_parts("t", "a"));
    REQUIRE(chained.identifiers()[1].parts == db::make_identifier_parts("t", "b"));
    REQUIRE(chained.text() == " ORDER BY {" + chained.identifiers()[0].name + "}, {"
                                 + chained.identifiers()[1].name + "} DESC");
}

TEST_CASE("db(sql): and_/or_ combine fragments and detect conflicts", "[db][sql]")
{
    auto a = db::sql_fragment { "a = :a" }.bind("a", 1);
    auto b = db::sql_fragment { "b = :b" }.bind("b", 2);
    db::sql_fragment nil;

    auto one = db::sql_fragment::and_({ nil, a, nil });
    REQUIRE(one.text() == a.text());
    REQUIRE(one.binds().size() == 1);

    auto both = db::sql_fragment::and_({ a, nil, b });
    REQUIRE(both.text() == "(a = :a AND b = :b)");
    REQUIRE(both.binds().size() == 2);

    auto either = db::sql_fragment::or_({ a, b });
    REQUIRE(either.text() == "(a = :a OR b = :b)");
    REQUIRE(db::sql_fragment::and_({ nil, nil }).empty());

    REQUIRE_THROWS_AS(db::sql_fragment::and_({ a, a }), db::db_exception);
}

TEST_CASE("db(sql): && and || operators combine conditions", "[db][sql]")
{
    using db::sql_fragment;

    auto a = sql_fragment::eq(1, db::make_identifier_parts("a"));
    auto b = sql_fragment::eq(2, db::make_identifier_parts("b"));
    auto c = sql_fragment::eq(3, db::make_identifier_parts("c"));
    sql_fragment nil;

    REQUIRE((nil && a).text() == a.text());
    REQUIRE((a && b).text() == sql_fragment::and_({ a, b }).text());
    REQUIRE((a || b).text() == sql_fragment::or_({ a, b }).text());

    // && 优先级高于 ||：a && b || c 等价于 (a && b) || c。
    auto nested = a && b || c;
    REQUIRE(nested.text() == sql_fragment::or_({ a && b, c }).text());
    REQUIRE(nested.binds().size() == 3);

    // 两侧都求值，与 and_/or_ 一样做重名检查。
    REQUIRE_THROWS_AS(a && a, db::db_exception);
}

TEST_CASE("db(sql): values_clause builds a bulk insert fragment", "[db][sql]")
{
    using row = std::tuple<int64_t, int64_t, std::string>;

    auto empty = db::sql_fragment::values_clause(
        std::vector<row> {}, db::make_identifier_parts("point_id"), db::make_identifier_parts("image_id"),
        db::make_identifier_parts("reason"));
    REQUIRE(empty.empty());
    REQUIRE(empty.text().empty());
    REQUIRE(empty.binds().empty());
    REQUIRE(empty.identifiers().empty());

    std::vector<row> rows { { 1, 100, "src" }, { 2, 200, "dst" } };
    auto frag = db::sql_fragment::values_clause(
        rows, db::make_identifier_parts("point_id"), db::make_identifier_parts("image_id"), db::make_identifier_parts("reason"));

    REQUIRE(frag.text().rfind("({col_", 0) == 0);
    REQUIRE(frag.text().find(") VALUES (") != std::string::npos);
    REQUIRE(frag.text().find("), (") != std::string::npos);
    REQUIRE(frag.identifiers().size() == 3);
    REQUIRE(frag.identifiers()[0].parts == db::make_identifier_parts("point_id"));
    REQUIRE(frag.identifiers()[1].parts == db::make_identifier_parts("image_id"));
    REQUIRE(frag.identifiers()[2].parts == db::make_identifier_parts("reason"));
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
    auto ins = db::sql_fragment { "INSERT INTO t" } + frag;
    REQUIRE(ins.text().rfind("INSERT INTO t(", 0) == 0);
    REQUIRE(ins.binds().size() == frag.binds().size());
    REQUIRE(ins.identifiers().size() == frag.identifiers().size());

    // 跨调用也不会复用名字，便于多个片段合并。
    auto again = db::sql_fragment::values_clause(
        rows, db::make_identifier_parts("point_id"), db::make_identifier_parts("image_id"), db::make_identifier_parts("reason"));
    REQUIRE(again.binds()[0].name != frag.binds()[0].name);
    REQUIRE(again.identifiers()[0].name != frag.identifiers()[0].name);
}

TEST_CASE("db(sql): values_clause handles qualified names and generic row ranges", "[db][sql]")
{
    using db::sql_fragment;

    auto single = sql_fragment::values_clause(
        std::vector<std::tuple<int64_t>> { { 7 } }, db::make_identifier_parts("id"));
    REQUIRE(single.text().find("(") == 0);
    REQUIRE(single.text().find(") VALUES (") != std::string::npos);
    REQUIRE(single.identifiers().size() == 1);
    REQUIRE(single.identifiers()[0].parts == db::make_identifier_parts("id"));
    REQUIRE(single.binds().size() == 1);
    REQUIRE(fmt_param(single.binds()[0].value) == "7");

    // 每列的标识符由 identifier_parts 显式给出，可以是多段限定名。
    auto qual = sql_fragment::values_clause(
        std::vector<std::tuple<int, int>> { { 1, 2 } },
        db::make_identifier_parts("t", "a"), db::make_identifier_parts("t", "b"));
    REQUIRE(qual.identifiers().size() == 2);
    REQUIRE(qual.identifiers()[0].parts == db::make_identifier_parts("t", "a"));
    REQUIRE(qual.identifiers()[1].parts == db::make_identifier_parts("t", "b"));
    REQUIRE(qual.binds().size() == 2);
    REQUIRE(fmt_param(qual.binds()[0].value) == "1");
    REQUIRE(fmt_param(qual.binds()[1].value) == "2");

    // Rows 不限于 std::vector。
    std::array<std::tuple<int64_t>, 2> arr { std::tuple<int64_t> { 3 }, std::tuple<int64_t> { 4 } };
    auto from_array = sql_fragment::values_clause(arr, db::make_identifier_parts("id"));
    REQUIRE(from_array.binds().size() == 2);
    REQUIRE(fmt_param(from_array.binds()[0].value) == "3");
    REQUIRE(fmt_param(from_array.binds()[1].value) == "4");
}

TEST_CASE("db(sql): values_clause binds NULL and validates identifiers", "[db][sql]")
{
    using nullable = std::tuple<std::optional<int64_t>, std::string_view>;
    std::vector<nullable> rows { { std::nullopt, "a" }, { int64_t { 3 }, "b" } };
    auto frag = db::sql_fragment::values_clause(
        rows, db::make_identifier_parts("v"), db::make_identifier_parts("s"));
    REQUIRE(fmt_param(frag.binds()[0].value) == "NULL");
    REQUIRE(fmt_param(frag.binds()[1].value) == "'a'");
    REQUIRE(fmt_param(frag.binds()[2].value) == "3");
    REQUIRE(fmt_param(frag.binds()[3].value) == "'b'");

    try
    {
        (void)db::sql_fragment::values_clause(
            std::vector<std::tuple<int>> { { 1 } }, db::make_identifier_parts("bad name"));
        FAIL("values_clause must reject invalid identifiers");
    }
    catch (db::db_exception const& e)
    {
        REQUIRE(e.code() == db::make_error_code(db::error::invalid_identifier));
    }
}

TEST_CASE("db(sql): bind_ident uses the shared identifier factory", "[db][sql]")
{
    using db::sql_fragment;

    // identifier_parts 已升级为自定义类：支持点分字符串与段列表两种构造，
    // 不再是 std::vector<std::string> 的别名，但绑定侧 API 形态不变。
    STATIC_REQUIRE(!std::is_same_v<db::identifier_parts, std::vector<std::string>>);
    STATIC_REQUIRE(std::is_default_constructible_v<db::identifier_parts>);
    STATIC_REQUIRE(std::is_same_v<decltype(db::detail::identifier_arg::parts), db::identifier_parts>);

    auto parts = db::make_identifier_parts("t", "user");
    REQUIRE(parts == db::make_identifier_parts({ "t", "user" }));

    auto free = db::bind_ident(db::make_identifier_parts("t", "user"));
    REQUIRE(free.name.empty());
    REQUIRE(free.parts == db::make_identifier_parts("t", "user"));

    auto free_named = db::bind_ident("c", db::make_identifier_parts("t", "user"));
    REQUIRE(free_named.name == "c");
    REQUIRE(free_named.parts == db::make_identifier_parts("t", "user"));

    auto made = db::make_identifier_arg("c", { "t", "user" });
    REQUIRE(made.name == "c");
    REQUIRE(made.parts == db::make_identifier_parts("t", "user"));

    sql_fragment member;
    member.bind_ident(db::make_identifier_parts("t", "user"));
    REQUIRE(member.identifiers()[0].parts == free.parts);

    auto cond = sql_fragment::eq(1, db::make_identifier_parts("t", "user"));
    REQUIRE(cond.identifiers()[0].parts == free.parts);

    try
    {
        (void)db::bind_ident(db::make_identifier_parts("bad name"));
        FAIL("bind_ident must reject invalid identifiers at construction");
    }
    catch (db::db_exception const& e)
    {
        REQUIRE(e.code() == db::make_error_code(db::error::invalid_identifier));
    }

    try
    {
        (void)db::bind_ident("c", db::make_identifier_parts("1bad"));
        FAIL("bind_ident must reject invalid identifiers at construction");
    }
    catch (db::db_exception const& e)
    {
        REQUIRE(e.code() == db::make_error_code(db::error::invalid_identifier));
    }
}

TEST_CASE("db(sql): cmp builds comparison fragment", "[db][sql]")
{
    auto eq = db::sql_fragment::cmp(db::sql_fragment::cmp_op::eq, 1, db::make_identifier_parts("a"));
    auto ne = db::sql_fragment::cmp(db::sql_fragment::cmp_op::ne, 2, db::make_identifier_parts("a"));
    auto lt = db::sql_fragment::cmp(db::sql_fragment::cmp_op::lt, 3, db::make_identifier_parts("a"));
    auto le = db::sql_fragment::cmp(db::sql_fragment::cmp_op::le, 4, db::make_identifier_parts("a"));
    auto gt = db::sql_fragment::cmp(db::sql_fragment::cmp_op::gt, 5, db::make_identifier_parts("a"));
    auto ge = db::sql_fragment::cmp(db::sql_fragment::cmp_op::ge, 6, db::make_identifier_parts("a"));

    REQUIRE(eq.text().find(" = :") != std::string::npos);
    REQUIRE(ne.text().find(" <> :") != std::string::npos);
    REQUIRE(lt.text().find(" < :") != std::string::npos);
    REQUIRE(le.text().find(" <= :") != std::string::npos);
    REQUIRE(gt.text().find(" > :") != std::string::npos);
    REQUIRE(ge.text().find(" >= :") != std::string::npos);

    std::vector<db::sql_fragment> all { eq, ne, lt, le, gt, ge };
    for (auto const& q : all)
    {
        REQUIRE(q.binds().size() == 1);
        REQUIRE(q.identifiers().size() == 1);
        REQUIRE(q.identifiers()[0].parts == db::make_identifier_parts("a"));
    }
    REQUIRE(eq.binds()[0].name != ne.binds()[0].name);
    REQUIRE(eq.identifiers()[0].name != ne.identifiers()[0].name);

    REQUIRE_THROWS_AS(
        db::sql_fragment::cmp(db::sql_fragment::cmp_op::gt, 1, db::make_identifier_parts("bad name")),
        db::db_exception);
}
