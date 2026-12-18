#include "httplib/db/error.hpp"
#include "httplib/db/runtime/pool.hpp"
#include "httplib/db/runtime/session.hpp"
#include "httplib/db/sql/bind.hpp"
#include "httplib/db/sql/builder.hpp"
#include "httplib/db/sql/dsl.hpp"
#include "httplib/db/sql/expr.hpp"
#include "httplib/db/value/into.hpp"
#include "httplib/fs.hpp"
#ifdef HTTPLIB_ENABLED_DATABASE_SQLITE
#include "db/sql/render.hpp"
#include <atomic>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <filesystem>
#include <optional>
#include <string>
#include <system_error>
#include <thread>
#include <tuple>
#include <vector>

namespace db = httplib::db;
namespace net = httplib::net;

TEST_CASE("db(sqlite): connect via connection string", "[db][sqlite]")
{
    net::io_context ioc;
    std::exception_ptr err;
    net::co_spawn(
        ioc,
        [&]() -> net::awaitable<void>
        {
            auto sess = co_await db::session::connect(ioc.get_executor(), "sqlite", "db=:memory:");
            co_await sess.query("CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT)");
            co_await sess.query("INSERT INTO t VALUES (1, 'x')");
            auto r = co_await sess.query("SELECT COUNT(*) AS n FROM t");
            REQUIRE(*r[0].as_int64("n") == 1);
        },
        [&](std::exception_ptr e) { err = e; });
    ioc.run();
    if (err)
    {
        std::rethrow_exception(err);
    }
}

TEST_CASE("db(sqlite): connection string aliases", "[db][sqlite]")
{
    net::io_context ioc;
    std::exception_ptr err;
    net::co_spawn(
        ioc,
        [&]() -> net::awaitable<void>
        {
            // path= 与 db= 别名等价
            {
                auto sess = co_await db::session::connect(ioc.get_executor(), "sqlite", "path=:memory:");
                co_await sess.query("CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT)");
                auto r = co_await sess.query("SELECT COUNT(*) AS n FROM t");
                REQUIRE(*r[0].as_int64("n") == 0);
            }
            // 空连接串 → 默认 :memory:
            {
                auto sess = co_await db::session::connect(ioc.get_executor(), "sqlite", "");
                co_await sess.query("CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT)");
                co_await sess.query("INSERT INTO t VALUES (1, 'x')");
                auto r = co_await sess.query("SELECT COUNT(*) AS n FROM t");
                REQUIRE(*r[0].as_int64("n") == 1);
            }
        },
        [&](std::exception_ptr e) { err = e; });
    ioc.run();
    if (err)
    {
        std::rethrow_exception(err);
    }
}

TEST_CASE("db(sqlite): basic round-trip", "[db][sqlite]")
{
    net::io_context ioc;
    std::exception_ptr err;
    net::co_spawn(
        ioc,
        [&]() -> net::awaitable<void>
        {
            auto sess = co_await db::session::connect(ioc.get_executor(),
                                                      "sqlite",
                                                      db::sqlite_config { ":memory:" }.to_connection_string());

            co_await sess.query("CREATE TABLE t (id INTEGER PRIMARY KEY, name TEXT, n INTEGER)");

            co_await sess.query("INSERT INTO t VALUES (:id, :name, :n)",
                                db::bind("id", 1),
                                db::bind("name", std::string("alice")),
                                db::bind("n", 42));

            co_await sess.query("INSERT INTO t VALUES (:id, :name, :n)",
                                db::bind("id", 2),
                                db::bind("name", std::string("bob")),
                                db::bind("n", nullptr));

            auto r = co_await sess.query("SELECT id, name, n FROM t ORDER BY id");
            REQUIRE(r.row_count() == 2);
            REQUIRE(r.column_count() == 3);
            REQUIRE(*r[0].as_int64("id") == 1);
            REQUIRE(*r[0].as_string("name") == "alice");
            REQUIRE(*r[0].as_int64("n") == 42);
            REQUIRE(r[1].is_null("n"));
            REQUIRE(*r[1].as_string("name") == "bob");

            std::vector<std::string> names;
            co_await sess.query("SELECT name FROM t ORDER BY id", db::into(names));
            REQUIRE(names == std::vector<std::string> { "alice", "bob" });
        },
        [&](std::exception_ptr e) { err = e; });
    ioc.run();
    if (err)
    {
        std::rethrow_exception(err);
    }
}

TEST_CASE("db(sqlite): bitwise expressions evaluate", "[db][sqlite]")
{
    net::io_context ioc;
    std::exception_ptr err;
    net::co_spawn(
        ioc,
        [&]() -> net::awaitable<void>
        {
            auto sess = co_await db::session::connect(ioc.get_executor(), "sqlite", "db=:memory:");
            co_await sess.query("CREATE TABLE t (id INTEGER PRIMARY KEY, v INTEGER)");
            co_await sess.query("INSERT INTO t VALUES (1, 6), (2, 5)");

            auto id = db::sql::col(db::identifier_parts{"id"});
            auto v = db::sql::col(db::identifier_parts{"v"});
            auto st = db::sql::select()
                          .column(id, "id")
                          .column(db::sql::bit_and(v, 6), "band")
                          .column(db::sql::bit_or(v, 6), "bor")
                          .column(db::sql::bit_xor(v, 6), "bxor")
                          .column(db::sql::bit_xor(db::sql::bit_xor(v, 6), 2), "bxor2")
                          .column(db::sql::bit_not(v), "bnot")
                          .column(db::sql::shift_left(v, 2), "shl")
                          .column(db::sql::shift_right(v, 2), "shr")
                          .from(db::identifier_parts{"t"})
                          .where(db::sql::bit_test(v, 1))
                          .build();
            auto r = co_await sess.query(st);
            // 只有 id=2 的行（v=5，最低位为 1）通过 bit_test。
            REQUIRE(r.row_count() == 1);
            REQUIRE(*r[0].as_int64("id") == 2);
            REQUIRE(*r[0].as_int64("band") == 4);
            REQUIRE(*r[0].as_int64("bor") == 7);
            REQUIRE(*r[0].as_int64("bxor") == 3);
            REQUIRE(*r[0].as_int64("bxor2") == 1);
            REQUIRE(*r[0].as_int64("bnot") == -6);
            REQUIRE(*r[0].as_int64("shl") == 20);
            REQUIRE(*r[0].as_int64("shr") == 1);
        },
        [&](std::exception_ptr e) { err = e; });
    ioc.run();
    if (err)
    {
        std::rethrow_exception(err);
    }
}

TEST_CASE("db(sqlite): values_clause bulk insert", "[db][sqlite]")
{
    net::io_context ioc;
    std::exception_ptr err;
    net::co_spawn(
        ioc,
        [&]() -> net::awaitable<void>
        {
            auto sess = co_await db::session::connect(ioc.get_executor(),
                                                      "sqlite",
                                                      db::sqlite_config { ":memory:" }.to_connection_string());

            co_await sess.query("CREATE TABLE t (id INTEGER PRIMARY KEY, name TEXT)");

            using row = std::tuple<int64_t, std::string>;
            std::vector<row> rows { { 1, "alice" }, { 2, "o'reilly" } };
            auto values = db::sql::values_clause(
                rows, db::identifier_parts{"id"}, db::identifier_parts{"name"});
            auto ins = db::fragment { "INSERT INTO t" } + values;

            auto inserted = co_await sess.query(ins);
            REQUIRE(inserted.affected_rows() == 2);

            auto r = co_await sess.query("SELECT id, name FROM t ORDER BY id");
            REQUIRE(r.row_count() == 2);
            REQUIRE(*r[0].as_int64("id") == 1);
            REQUIRE(*r[0].as_string("name") == "alice");
            REQUIRE(*r[1].as_int64("id") == 2);
            REQUIRE(*r[1].as_string("name") == "o'reilly");
        },
        [&](std::exception_ptr e) { err = e; });
    ioc.run();
    if (err)
    {
        std::rethrow_exception(err);
    }
}

TEST_CASE("db(sqlite): upsert ON CONFLICT DO UPDATE / DO NOTHING executes", "[db][sqlite]")
{
    net::io_context ioc;
    std::exception_ptr err;
    net::co_spawn(
        ioc,
        [&]() -> net::awaitable<void>
        {
            auto sess = co_await db::session::connect(ioc.get_executor(), "sqlite", "db=:memory:");
            co_await sess.query("CREATE TABLE t (id INTEGER PRIMARY KEY, name TEXT NOT NULL, n INTEGER)");

            using row = std::tuple<int64_t, std::string, int64_t>;
            std::vector<row> initial { { 1, "a", 10 }, { 2, "b", 20 } };
            co_await sess.query(
                db::sql::insert_into(db::identifier_parts{"t"})
                    .values(initial,
                            db::identifier_parts{"id"},
                            db::identifier_parts{"name"},
                            db::identifier_parts{"n"}));

            // 显式冲突键：更新 id=1，同时插入 id=3。
            std::vector<row> upsert_rows { { 1, "a2", 11 }, { 3, "c", 30 } };
            co_await sess.query(
                db::sql::insert_into(db::identifier_parts{"t"})
                    .values(upsert_rows,
                            db::identifier_parts{"id"},
                            db::identifier_parts{"name"},
                            db::identifier_parts{"n"})
                    .on_conflict_update({ db::identifier_parts{"id"} },
                                        { db::identifier_parts{"name"}, db::identifier_parts{"n"} }));

            // 省略冲突键：作用于任意唯一约束，更新 id=2。
            std::vector<row> no_target_rows { { 2, "b2", 22 } };
            co_await sess.query(
                db::sql::insert_into(db::identifier_parts{"t"})
                    .values(no_target_rows,
                            db::identifier_parts{"id"},
                            db::identifier_parts{"name"},
                            db::identifier_parts{"n"})
                    .on_conflict_update({ db::identifier_parts{"name"}, db::identifier_parts{"n"} }));

            // 计算赋值：incoming(col) 在 SQLite 下渲染为 excluded.col。
            std::vector<row> counter_rows { { 1, "ignored", 100 } };
            co_await sess.query(
                db::sql::insert_into(db::identifier_parts{"t"})
                    .values(counter_rows,
                            db::identifier_parts{"id"},
                            db::identifier_parts{"name"},
                            db::identifier_parts{"n"})
                    .on_conflict_update({ db::identifier_parts{"id"} }, {})
                    .on_conflict_set({ db::sql::assign(
                        db::identifier_parts{"n"},
                        db::sql::add(db::sql::incoming(db::identifier_parts{"n"}), db::sql::val(5))) }));

            // DO NOTHING：已有 id=2 保持不变，缺失的 id=4 正常插入。
            std::vector<row> do_nothing_rows { { 2, "x", 999 }, { 4, "d", 40 } };
            co_await sess.query(
                db::sql::insert_into(db::identifier_parts{"t"})
                    .values(do_nothing_rows,
                            db::identifier_parts{"id"},
                            db::identifier_parts{"name"},
                            db::identifier_parts{"n"})
                    .on_conflict_do_nothing({ db::identifier_parts{"id"} }));

            auto r = co_await sess.query("SELECT id, name, n FROM t ORDER BY id");
            REQUIRE(r.row_count() == 4);
            REQUIRE(*r[0].as_int64("id") == 1);
            REQUIRE(*r[0].as_string("name") == "a2");
            REQUIRE(*r[0].as_int64("n") == 105);
            REQUIRE(*r[1].as_int64("id") == 2);
            REQUIRE(*r[1].as_string("name") == "b2");
            REQUIRE(*r[1].as_int64("n") == 22);
            REQUIRE(*r[2].as_int64("id") == 3);
            REQUIRE(*r[2].as_string("name") == "c");
            REQUIRE(*r[2].as_int64("n") == 30);
            REQUIRE(*r[3].as_int64("id") == 4);
            REQUIRE(*r[3].as_string("name") == "d");
            REQUIRE(*r[3].as_int64("n") == 40);
        },
        [&](std::exception_ptr e) { err = e; });
    ioc.run();
    if (err)
    {
        std::rethrow_exception(err);
    }
}

TEST_CASE("db(sqlite): RETURNING executes for INSERT / UPDATE / DELETE", "[db][sqlite]")
{
    net::io_context ioc;
    std::exception_ptr err;
    net::co_spawn(
        ioc,
        [&]() -> net::awaitable<void>
        {
            auto sess = co_await db::session::connect(ioc.get_executor(), "sqlite", "db=:memory:");
            co_await sess.query("CREATE TABLE t (id INTEGER PRIMARY KEY, name TEXT, n INTEGER)");

            using row = std::tuple<int64_t, std::string, int64_t>;
            std::vector<row> rows { { 1, "a", 10 }, { 2, "b", 20 } };
            auto inserted = co_await sess.query(
                db::sql::insert_into(db::identifier_parts{"t"})
                    .values(rows,
                            db::identifier_parts{"id"},
                            db::identifier_parts{"name"},
                            db::identifier_parts{"n"})
                    .returning({ db::identifier_parts{"id"},
                                 db::identifier_parts{"name"},
                                 db::identifier_parts{"n"} }));
            REQUIRE(inserted.row_count() == 2);
            REQUIRE(*inserted[0].as_int64("id") == 1);
            REQUIRE(*inserted[0].as_string("name") == "a");
            REQUIRE(*inserted[1].as_int64("id") == 2);
            REQUIRE(*inserted[1].as_int64("n") == 20);

            auto updated = co_await sess.query(
                db::sql::update(db::identifier_parts{"t"})
                    .set("n", 21)
                    .where(db::sql::eq(2, db::identifier_parts{"id"}))
                    .returning({ db::identifier_parts{"id"}, db::identifier_parts{"n"} }));
            REQUIRE(updated.row_count() == 1);
            REQUIRE(*updated[0].as_int64("id") == 2);
            REQUIRE(*updated[0].as_int64("n") == 21);

            auto deleted = co_await sess.query(
                db::sql::delete_from(db::identifier_parts{"t"})
                    .where(db::sql::eq(1, db::identifier_parts{"id"}))
                    .returning({ db::identifier_parts{"id"}, db::identifier_parts{"name"} }));
            REQUIRE(deleted.row_count() == 1);
            REQUIRE(*deleted[0].as_int64("id") == 1);
            REQUIRE(*deleted[0].as_string("name") == "a");

            // upsert + RETURNING：冲突更新返回更新后的行。
            std::vector<row> upsert_ret { { 2, "b-new", 99 } };
            auto upserted = co_await sess.query(
                db::sql::insert_into(db::identifier_parts{"t"})
                    .values(upsert_ret,
                            db::identifier_parts{"id"},
                            db::identifier_parts{"name"},
                            db::identifier_parts{"n"})
                    .on_conflict_update({ db::identifier_parts{"id"} },
                                        { db::identifier_parts{"name"}, db::identifier_parts{"n"} })
                    .returning({ db::identifier_parts{"id"},
                                 db::identifier_parts{"name"},
                                 db::identifier_parts{"n"} }));
            REQUIRE(upserted.row_count() == 1);
            REQUIRE(*upserted[0].as_int64("id") == 2);
            REQUIRE(*upserted[0].as_string("name") == "b-new");
            REQUIRE(*upserted[0].as_int64("n") == 99);

            auto remaining = co_await sess.query("SELECT id, n FROM t ORDER BY id");
            REQUIRE(remaining.row_count() == 1);
            REQUIRE(*remaining[0].as_int64("id") == 2);
            REQUIRE(*remaining[0].as_int64("n") == 99);
        },
        [&](std::exception_ptr e) { err = e; });
    ioc.run();
    if (err)
    {
        std::rethrow_exception(err);
    }
}

TEST_CASE("db(sqlite): UPDATE ... FROM and target alias execute", "[db][sqlite]")
{
    net::io_context ioc;
    std::exception_ptr err;
    net::co_spawn(
        ioc,
        [&]() -> net::awaitable<void>
        {
            auto sess = co_await db::session::connect(ioc.get_executor(), "sqlite", "db=:memory:");
            co_await sess.query("CREATE TABLE t (id INTEGER PRIMARY KEY, n INTEGER)");
            co_await sess.query("CREATE TABLE u (id INTEGER PRIMARY KEY, n INTEGER)");
            co_await sess.query("INSERT INTO t VALUES (1, 10), (2, 20), (3, 30)");
            co_await sess.query("INSERT INTO u VALUES (1, 100), (2, 200)");

            // SQLite 3.33+：UPDATE t SET n = u.n FROM u AS u WHERE ...
            co_await sess.query(
                db::sql::update(db::identifier_parts{"t"})
                    .set(db::sql::assign(db::identifier_parts{"n"},
                                         db::sql::col(db::identifier_parts{"u", "n"})))
                    .from(db::identifier_parts{"u"}, "u")
                    .where(db::sql::eq(db::sql::col(db::identifier_parts{"t", "id"}),
                                       db::sql::col(db::identifier_parts{"u", "id"}))));

            auto r = co_await sess.query("SELECT id, n FROM t ORDER BY id");
            REQUIRE(r.row_count() == 3);
            REQUIRE(*r[0].as_int64("n") == 100);
            REQUIRE(*r[1].as_int64("n") == 200);
            REQUIRE(*r[2].as_int64("n") == 30);

            // SQLite 3.25+：UPDATE t AS x SET ... WHERE x.id = ?
            co_await sess.query(db::sql::update(db::identifier_parts{"t"}, "x")
                                    .set("n", 300)
                                    .where(db::sql::eq(db::sql::col(db::identifier_parts{"x", "id"}),
                                                       db::sql::val(3))));
            auto after_alias = co_await sess.query("SELECT n FROM t WHERE id = 3");
            REQUIRE(*after_alias[0].as_int64("n") == 300);
        },
        [&](std::exception_ptr e) { err = e; });
    ioc.run();
    if (err)
    {
        std::rethrow_exception(err);
    }
}

TEST_CASE("db(sqlite): connection pool round-trip", "[db][sqlite]")
{
    auto path = (std::filesystem::temp_directory_path() / "httplib_pool_test.db").string();
    std::error_code ec;
    std::filesystem::remove(path, ec);

    net::io_context ioc;
    std::exception_ptr err;
    net::co_spawn(
        ioc,
        [&]() -> net::awaitable<void>
        {
            db::pool_params p;
            p.min_connections = 1;
            p.max_connections = 2;
            db::connection_pool pool = db::make_pool(ioc.get_executor(), "sqlite", "db=" + path, p);

            auto h1 = co_await pool.async_acquire();
            co_await h1->query("CREATE TABLE t (id INTEGER PRIMARY KEY, name TEXT)");
            co_await h1->query("INSERT INTO t VALUES (1, 'x')");
        },
        [&](std::exception_ptr e) { err = e; });
    ioc.run();
    if (err)
    {
        std::filesystem::remove(path, ec);
        std::rethrow_exception(err);
    }
    std::filesystem::remove(path, ec);
}

TEST_CASE("db(sqlite): multi-row fetch accuracy", "[db][sqlite]")
{
    net::io_context ioc;
    std::exception_ptr err;
    net::co_spawn(
        ioc,
        [&]() -> net::awaitable<void>
        {
            auto sess = co_await db::session::connect(ioc.get_executor(),
                                                      "sqlite",
                                                      db::sqlite_config { ":memory:" }.to_connection_string());
            co_await sess.query("CREATE TABLE t (id INTEGER PRIMARY KEY, name TEXT, n INTEGER, d REAL, note TEXT)");
            co_await sess.query(
                "INSERT INTO t VALUES (1,'alpha',10,1.5,'x'),(2,'beta',20,2.5,NULL),(3,'gamma',30,3.5,'z')");

            auto r = co_await sess.query("SELECT id, name, n, d, note FROM t ORDER BY id");
            REQUIRE(r.row_count() == 3);
            REQUIRE(r.column_count() == 5);
            REQUIRE(*r[0].as_int64("id") == 1);
            REQUIRE(*r[0].as_string("name") == "alpha");
            REQUIRE(*r[0].as_int64("n") == 10);
            REQUIRE(*r[0].as_double("d") == 1.5);
            REQUIRE(*r[0].as_string("note") == "x");
            REQUIRE(*r[1].as_string("name") == "beta");
            REQUIRE(*r[1].as_int64("n") == 20);
            REQUIRE(r[1].is_null("note"));
            REQUIRE(*r[2].as_string("name") == "gamma");
            REQUIRE(*r[2].as_double("d") == 3.5);

            // 1000 行批量写入后逐行核对
            co_await sess.query("CREATE TABLE t2 (id INTEGER PRIMARY KEY, v TEXT)");
            auto stmt = sess.stmt("INSERT INTO t2 VALUES (:id, :v)");
            for (int i = 0; i < 1000; ++i)
            {
                co_await stmt.bind("id", i).bind("v", "row-" + std::to_string(i)).execute();
            }
            auto r2 = co_await sess.query("SELECT id, v FROM t2 ORDER BY id");
            REQUIRE(r2.row_count() == 1000);
            int64_t sum = 0;
            for (size_t i = 0; i < r2.row_count(); ++i)
            {
                REQUIRE(*r2[i].as_int64("id") == static_cast<int64_t>(i));
                REQUIRE(*r2[i].as_string("v") == "row-" + std::to_string(i));
                sum += *r2[i].as_int64("id");
            }
            REQUIRE(sum == 999 * 1000 / 2);
        },
        [&](std::exception_ptr e) { err = e; });
    ioc.run();
    if (err)
    {
        std::rethrow_exception(err);
    }
}

TEST_CASE("db(sqlite): prepared statement bind types", "[db][sqlite]")
{
    net::io_context ioc;
    std::exception_ptr err;
    net::co_spawn(
        ioc,
        [&]() -> net::awaitable<void>
        {
            auto sess = co_await db::session::connect(ioc.get_executor(),
                                                      "sqlite",
                                                      db::sqlite_config { ":memory:" }.to_connection_string());
            co_await sess.query("CREATE TABLE t (u INTEGER, d REAL, b BLOB, dt TEXT, tm TEXT)");

            auto stmt = sess.stmt("INSERT INTO t VALUES (:u, :d, :b, :dt, :tm)");
            std::byte blob[] = { std::byte { 0x00 }, std::byte { 0xFF } };
            co_await stmt.bind("u", uint64_t { 7 })
                .bind("d", 3.25)
                .bind("b", std::span<std::byte const>(blob, 2))
                .bind("dt", db::datetime { 2024, 6, 1, 12, 0, 0, 0 })
                .bind("tm", db::time::from_duration(std::chrono::hours { 2 }))
                .execute();

            auto r = co_await sess.query("SELECT u, d, b, dt, tm FROM t");
            REQUIRE(r.row_count() == 1);
            REQUIRE(*r[0].as_uint64("u") == 7);
            REQUIRE(*r[0].as_double("d") == 3.25);
            REQUIRE(r[0].as_blob("b")->size() == 2);
        },
        [&](std::exception_ptr e) { err = e; });
    ioc.run();
    if (err)
    {
        std::rethrow_exception(err);
    }
}

TEST_CASE("db(sqlite): transactions", "[db][sqlite]")
{
    net::io_context ioc;
    std::exception_ptr err;
    net::co_spawn(
        ioc,
        [&]() -> net::awaitable<void>
        {
            auto sess = co_await db::session::connect(ioc.get_executor(), "sqlite", "db=:memory:");
            co_await sess.query("CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT)");

            // 手动 begin/rollback：数据不落库
            co_await sess.begin_transaction();
            co_await sess.query("INSERT INTO t VALUES (1, 'a')");
            REQUIRE(sess.in_transaction());
            co_await sess.rollback();
            REQUIRE_FALSE(sess.in_transaction());
            auto r = co_await sess.query("SELECT COUNT(*) AS n FROM t");
            REQUIRE(*r[0].as_int64("n") == 0);

            // 手动 begin/commit：数据落库
            co_await sess.begin_transaction();
            co_await sess.query("INSERT INTO t VALUES (1, 'a')");
            co_await sess.commit();
            REQUIRE_FALSE(sess.in_transaction());
            auto r2 = co_await sess.query("SELECT COUNT(*) AS n FROM t");
            REQUIRE(*r2[0].as_int64("n") == 1);

            // with_transaction 成功 → 提交
            co_await sess.with_transaction([](db::session& s) -> net::awaitable<void>
                                           { co_await s.query("INSERT INTO t VALUES (2, 'b')"); });
            auto r3 = co_await sess.query("SELECT COUNT(*) AS n FROM t");
            REQUIRE(*r3[0].as_int64("n") == 2);

            // with_transaction 抛异常 → 回滚
            REQUIRE_THROWS_AS(co_await sess.with_transaction(
                                  [](db::session& s) -> net::awaitable<void>
                                  {
                                      co_await s.query("INSERT INTO t VALUES (3, 'c')");
                                      throw std::runtime_error("boom");
                                  }),
                              std::runtime_error);
            auto r4 = co_await sess.query("SELECT COUNT(*) AS n FROM t");
            REQUIRE(*r4[0].as_int64("n") == 2);
        },
        [&](std::exception_ptr e) { err = e; });
    ioc.run();
    if (err)
    {
        std::rethrow_exception(err);
    }
}

TEST_CASE("db(sqlite): file persistence and reconnect", "[db][sqlite]")
{
    auto path = (std::filesystem::temp_directory_path() / "httplib_persist_test.db").string();
    std::error_code ec;
    std::filesystem::remove(path, ec);

    net::io_context ioc;
    std::exception_ptr err;
    net::co_spawn(
        ioc,
        [&]() -> net::awaitable<void>
        {
            {
                auto sess = co_await db::session::connect(ioc.get_executor(), "sqlite", "db=" + path);
                co_await sess.query("CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT)");
                co_await sess.query("INSERT INTO t VALUES (1, 'persisted')");
                REQUIRE(co_await sess.ping());
            }
            // 新会话读同一文件；reconnect 后数据仍在
            {
                auto sess = co_await db::session::connect(ioc.get_executor(), "sqlite", "db=" + path);
                auto r = co_await sess.query("SELECT v FROM t WHERE id = 1");
                REQUIRE(*r[0].as_string("v") == "persisted");
                co_await sess.reconnect();
                auto r2 = co_await sess.query("SELECT COUNT(*) AS n FROM t");
                REQUIRE(*r2[0].as_int64("n") == 1);
            }
        },
        [&](std::exception_ptr e) { err = e; });
    ioc.run();
    if (err)
    {
        std::filesystem::remove(path, ec);
        std::rethrow_exception(err);
    }
    std::filesystem::remove(path, ec);
}

TEST_CASE("db(sqlite): from_unix_time converts unix seconds to local datetime text", "[db][sqlite]")
{
    net::io_context ioc;
    std::exception_ptr err;
    net::co_spawn(
        ioc,
        [&]() -> net::awaitable<void>
        {
            auto sess = co_await db::session::connect(ioc.get_executor(), "sqlite", "db=:memory:");
            auto q = db::sql::select()
                         .column(db::sql::from_unix_time(db::sql::val(std::int64_t { 1700000000 })), "t")
                         .build();
            auto r = co_await sess.query(q);
            auto expected = co_await sess.query("SELECT datetime(1700000000, 'unixepoch', 'localtime') AS t");
            REQUIRE(r[0].as_string("t").has_value());
            REQUIRE(*r[0].as_string("t") == *expected[0].as_string("t"));
        },
        [&](std::exception_ptr e) { err = e; });
    ioc.run();
    if (err)
    {
        std::rethrow_exception(err);
    }
}

TEST_CASE("db(sqlite): temporal types round-trip", "[db][sqlite]")
{
    net::io_context ioc;
    std::exception_ptr err;
    net::co_spawn(
        ioc,
        [&]() -> net::awaitable<void>
        {
            auto sess = co_await db::session::connect(ioc.get_executor(), "sqlite", "db=:memory:");
            co_await sess.query("CREATE TABLE t (d DATE, dt DATETIME, tm TIME, ts TIMESTAMP)");
            co_await sess.query("INSERT INTO t VALUES (:d, :dt, :tm, :ts)",
                                db::bind("d", db::date { 2024, 6, 1 }),
                                db::bind("dt", db::datetime { 2024, 6, 1, 12, 30, 45, 123456 }),
                                db::bind("tm", db::time::from_duration(std::chrono::microseconds { 3723000000LL })),
                                db::bind("ts", db::datetime { 2024, 6, 1, 12, 0, 0 }));

            auto r = co_await sess.query("SELECT d, dt, tm, ts FROM t");
            REQUIRE(r.column_count() == 4);
            REQUIRE(r.column_type(0) == db::column_type::date);
            REQUIRE(r.column_type(1) == db::column_type::datetime);
            REQUIRE(r.column_type(2) == db::column_type::time);
            REQUIRE(r.column_type(3) == db::column_type::datetime); // sqlite 后端把 TIMESTAMP 声明映射为 datetime

            auto d = *r[0].as_date("d");
            REQUIRE(d.year == 2024);
            REQUIRE(d.month == 6);
            REQUIRE(d.day == 1);

            auto dt = *r[0].as_datetime("dt");
            REQUIRE(dt.year == 2024);
            REQUIRE(dt.month == 6);
            REQUIRE(dt.day == 1);
            REQUIRE(dt.hour == 12);
            REQUIRE(dt.minute == 30);
            REQUIRE(dt.second == 45);
            REQUIRE(dt.microsecond == 123456);

            auto tm = *r[0].as_time("tm");
            REQUIRE(tm.to_duration() == std::chrono::microseconds { 3723000000LL });

            // TIMESTAMP 声明映射为 datetime；as_timestamp 把 datetime 按本地时区解释为时间点
            auto ts = *r[0].as_timestamp("ts");
            REQUIRE(ts == db::datetime { 2024, 6, 1, 12, 0, 0 }.to_local_time_point());

            // timestamp（绝对时间点）绑定：SQLite 无时区语义 → 显式报错
            REQUIRE_THROWS_AS(co_await sess.query("INSERT INTO t (ts) VALUES (:ts)",
                                                  db::bind("ts", std::chrono::system_clock::time_point {})),
                              db::db_exception);
        },
        [&](std::exception_ptr e) { err = e; });
    ioc.run();
    if (err)
    {
        std::rethrow_exception(err);
    }
}

TEST_CASE("db(sqlite): integer edge values", "[db][sqlite]")
{
    net::io_context ioc;
    std::exception_ptr err;
    net::co_spawn(
        ioc,
        [&]() -> net::awaitable<void>
        {
            auto sess = co_await db::session::connect(ioc.get_executor(), "sqlite", "db=:memory:");
            co_await sess.query("CREATE TABLE t (a INTEGER, b INTEGER)");
            int64_t const neg = -9007199254740993LL;     // 超出 double 精确范围
            uint64_t const big = 9223372036854775807ULL; // INT64_MAX
            co_await sess.query("INSERT INTO t VALUES (:a, :b)", db::bind("a", neg), db::bind("b", big));

            auto r = co_await sess.query("SELECT a, b FROM t");
            REQUIRE(*r[0].as_int64("a") == neg);
            REQUIRE(*r[0].as_uint64("b") == big);
        },
        [&](std::exception_ptr e) { err = e; });
    ioc.run();
    if (err)
    {
        std::rethrow_exception(err);
    }
}

TEST_CASE("db(sqlite): affected rows", "[db][sqlite]")
{
    net::io_context ioc;
    std::exception_ptr err;
    net::co_spawn(
        ioc,
        [&]() -> net::awaitable<void>
        {
            auto sess = co_await db::session::connect(ioc.get_executor(), "sqlite", "db=:memory:");
            co_await sess.query("CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT)");
            auto ins = co_await sess.query("INSERT INTO t VALUES (1, 'a'), (2, 'b'), (3, 'c')");
            REQUIRE(ins.affected_rows() == 3);
            auto upd = co_await sess.query("UPDATE t SET v = 'x' WHERE id <= 2");
            REQUIRE(upd.affected_rows() == 2);
            auto del = co_await sess.query("DELETE FROM t WHERE id > 2");
            REQUIRE(del.affected_rows() == 1);
            auto sel = co_await sess.query("SELECT * FROM t");
            REQUIRE(sel.affected_rows() == 0);
        },
        [&](std::exception_ptr e) { err = e; });
    ioc.run();
    if (err)
    {
        std::rethrow_exception(err);
    }
}

TEST_CASE("db(sqlite): empty resultset", "[db][sqlite]")
{
    net::io_context ioc;
    std::exception_ptr err;
    net::co_spawn(
        ioc,
        [&]() -> net::awaitable<void>
        {
            auto sess = co_await db::session::connect(ioc.get_executor(), "sqlite", "db=:memory:");
            co_await sess.query("CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT)");
            auto r = co_await sess.query("SELECT * FROM t WHERE id = 999");
            REQUIRE(r.empty());
            REQUIRE(r.row_count() == 0);
            REQUIRE(r.column_count() == 2);
        },
        [&](std::exception_ptr e) { err = e; });
    ioc.run();
    if (err)
    {
        std::rethrow_exception(err);
    }
}

TEST_CASE("db(sqlite): error paths", "[db][sqlite]")
{
    net::io_context ioc;
    std::exception_ptr err;
    net::co_spawn(
        ioc,
        [&]() -> net::awaitable<void>
        {
            auto sess = co_await db::session::connect(ioc.get_executor(), "sqlite", "db=:memory:");

            // 非法 SQL → db_exception
            REQUIRE_THROWS_AS(co_await sess.query("SELECT FROM nowhere"), db::db_exception);

            // 未绑定/未知命名参数（统一层抛 std::runtime_error）
            REQUIRE_THROWS_AS(co_await sess.query("SELECT :a AS x", db::bind("nope", 1)), std::runtime_error);
            REQUIRE_THROWS_AS(co_await sess.stmt("SELECT :a AS x").bind("b", 42).execute(), std::runtime_error);
            REQUIRE_THROWS_AS(co_await sess.stmt("SELECT :a AS x").execute(), std::runtime_error);

            // 主键冲突 → SQLITE_CONSTRAINT → db_exception
            co_await sess.query("CREATE TABLE t_pk (id INTEGER PRIMARY KEY, v INTEGER NOT NULL)");
            co_await sess.query("INSERT INTO t_pk VALUES (1, 10)");
            REQUIRE_THROWS_AS(co_await sess.query("INSERT INTO t_pk VALUES (1, 20)"), db::db_exception);

            // 唯一约束冲突 → db_exception
            co_await sess.query("CREATE TABLE t_uq (id INTEGER PRIMARY KEY, v INTEGER UNIQUE NOT NULL)");
            co_await sess.query("INSERT INTO t_uq VALUES (1, 7)");
            REQUIRE_THROWS_AS(co_await sess.query("INSERT INTO t_uq VALUES (2, 7)"), db::db_exception);

            // NOT NULL 约束冲突（sqlite 动态类型，无类型转换/越界错误）→ db_exception
            co_await sess.query("CREATE TABLE t_nn (id INTEGER PRIMARY KEY, v INTEGER NOT NULL)");
            REQUIRE_THROWS_AS(co_await sess.query("INSERT INTO t_nn (id, v) VALUES (1, NULL)"), db::db_exception);

            // 绑定位置/命名混用 → 通用层抛 runtime_error
            REQUIRE_THROWS_AS(co_await sess.stmt("SELECT :a AS x").bind(1).bind("a", 2).execute(), std::runtime_error);
            REQUIRE_THROWS_AS(co_await sess.stmt("SELECT :a AS x").bind("a", 2).bind(1).execute(), std::runtime_error);

            // 同名重复绑定 → 后者生效（不抛）
            auto dup = co_await sess.stmt("SELECT :v AS x").bind("v", 1).bind("v", 2).execute();
            REQUIRE(*dup[0].as_int64("x") == 2);

            // 位置绑定数量多于占位符 → db_exception（后端参数不匹配）
            REQUIRE_THROWS_AS(co_await sess.stmt("SELECT :a AS x").bind(1).bind(2).execute(), db::db_exception);

            // 事务内出错（SQL 层错误）→ with_transaction 自动回滚，数据不落库
            REQUIRE_THROWS_AS(co_await sess.with_transaction(
                                  [&](db::session& s) -> net::awaitable<void>
                                  {
                                      co_await s.query("INSERT INTO t_pk VALUES (2, 99)");
                                      co_await s.query("INSERT INTO t_pk VALUES (1, 100)");
                                  }),
                              db::db_exception);
            auto after = co_await sess.query("SELECT COUNT(*) AS c FROM t_pk WHERE v = 99");
            REQUIRE(*after[0].as_int64("c") == 0);

            // NULL 读回：字符串/二进制 NULL 列 → as_string / as_blob 返回 nullopt
            co_await sess.query("CREATE TABLE t_null (s TEXT NULL, b BLOB NULL)");
            co_await sess.query("INSERT INTO t_null VALUES (NULL, NULL)");
            auto rn = co_await sess.query("SELECT s, b FROM t_null LIMIT 1");
            REQUIRE(rn.row_count() == 1);
            REQUIRE(!rn[0].as_string("s").has_value());
            REQUIRE(!rn[0].as_blob("b").has_value());

            // 正常绑定不受影响
            auto r = co_await sess.stmt("SELECT :a AS x").bind("a", 42).execute();
            REQUIRE(*r[0].as_int64("x") == 42);
        },
        [&](std::exception_ptr e) { err = e; });
    ioc.run();
    if (err)
    {
        std::rethrow_exception(err);
    }
}

TEST_CASE("db(sqlite): query logger", "[db][sqlite]")
{
    net::io_context ioc;
    std::exception_ptr err;
    net::co_spawn(
        ioc,
        [&]() -> net::awaitable<void>
        {
            auto sess = co_await db::session::connect(ioc.get_executor(), "sqlite", "db=:memory:");
            std::vector<db::query_log_entry> logs;
            sess.set_query_logger([&](db::query_log_entry const& e) { logs.push_back(e); });

            co_await sess.query("CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT)");
            co_await sess.query("INSERT INTO t VALUES (:id, :v)", db::bind("id", 1), db::bind("v", std::string("x")));
            co_await sess.query("SELECT COUNT(*) AS n FROM t");

            REQUIRE(logs.size() == 3);
            REQUIRE_FALSE(logs[0].is_parameterized); // CREATE TABLE
            REQUIRE(logs[0].affected_rows == 0);

            REQUIRE(logs[1].is_parameterized); // INSERT 带参数
            REQUIRE(logs[1].sql.find(":id") != std::string::npos);
            REQUIRE(logs[1].affected_rows == 1);
            REQUIRE(logs[1].row_count == 0);

            REQUIRE_FALSE(logs[2].is_parameterized); // SELECT
            REQUIRE(logs[2].row_count == 1);
        },
        [&](std::exception_ptr e) { err = e; });
    ioc.run();
    if (err)
    {
        std::rethrow_exception(err);
    }
}

TEST_CASE("db(sqlite): scalar accessors and column types", "[db][sqlite]")
{
    net::io_context ioc;
    std::exception_ptr err;
    net::co_spawn(
        ioc,
        [&]() -> net::awaitable<void>
        {
            auto sess = co_await db::session::connect(ioc.get_executor(), "sqlite", "db=:memory:");
            co_await sess.query("CREATE TABLE t (i INTEGER, r REAL, s TEXT, b BLOB, n TEXT)");

            std::byte blob[] = { std::byte { 0x00 }, std::byte { 0xFF }, std::byte { 0x7F } };
            co_await sess.query("INSERT INTO t VALUES (:i, :r, :s, :b, :n)",
                                db::bind("i", int64_t { 1 }),
                                db::bind("r", 3.5),
                                db::bind("s", std::string("{\"k\":42}")),
                                db::bind("b", std::span<std::byte const>(blob, 3)),
                                db::bind("n", nullptr));

            auto r = co_await sess.query("SELECT i, r, s, b, n FROM t");
            REQUIRE(r.row_count() == 1);

            // 普通列声明类型不在 DATE/DATETIME/TIME 之列 → unknown
            REQUIRE(r.column_type(0) == db::column_type::unknown); // INTEGER
            REQUIRE(r.column_type(1) == db::column_type::unknown); // REAL
            REQUIRE(r.column_type(2) == db::column_type::unknown); // TEXT
            REQUIRE(r.column_type(3) == db::column_type::unknown); // BLOB
            REQUIRE(r.column_type(4) == db::column_type::unknown); // NULL

            // 各类标量访问器
            REQUIRE(*r[0].as_bool("i")); // INTEGER 1 → true
            REQUIRE(*r[0].as_float("r") == 3.5f);
            REQUIRE(*r[0].as_string("s") == "{\"k\":42}");
            REQUIRE(r[0].get<int>("i") == 1);
            REQUIRE(r[0].get<unsigned short>("i") == 1);
            REQUIRE(r[0].get<std::string>("s") == "{\"k\":42}");
            REQUIRE(r[0].is_null("n"));
            REQUIRE_FALSE(r[0].as_string("n").has_value());

            // BLOB 内容往返一致
            auto b = r[0].as_blob("b");
            REQUIRE(b.has_value());
            REQUIRE(b->size() == 3);
            REQUIRE((*b)[0] == std::byte { 0x00 });
            REQUIRE((*b)[1] == std::byte { 0xFF });
            REQUIRE((*b)[2] == std::byte { 0x7F });

            // JSON 文本 → as_json
            auto j = r[0].as_json("s");
            REQUIRE(j.has_value());
            REQUIRE(j->at("k").as_int64() == 42);
        },
        [&](std::exception_ptr e) { err = e; });
    ioc.run();
    if (err)
    {
        std::rethrow_exception(err);
    }
}

TEST_CASE("db(sqlite): prepared statement binds", "[db][sqlite]")
{
    net::io_context ioc;
    std::exception_ptr err;
    net::co_spawn(
        ioc,
        [&]() -> net::awaitable<void>
        {
            auto sess = co_await db::session::connect(ioc.get_executor(), "sqlite", "db=:memory:");

            // 位置绑定
            auto r = co_await sess.stmt("SELECT :a + :b AS x").bind(1).bind(2).execute();
            REQUIRE(*r[0].as_int64("x") == 3);

            // 位置绑定 + into
            std::optional<int64_t> v;
            co_await sess.stmt("SELECT :a AS x").bind(42).execute(db::into(v, 0));
            REQUIRE(*v == 42);

            // 命名绑定重绑：同一 stmt 换值
            auto stmt = sess.stmt("SELECT :v AS x");
            auto r1 = co_await stmt.bind("v", 10).execute();
            auto r2 = co_await stmt.bind("v", 20).execute();
            REQUIRE(*r1[0].as_int64("x") == 10);
            REQUIRE(*r2[0].as_int64("x") == 20);

            // 同名重复绑定 → 后者生效
            auto r3 = co_await sess.stmt("SELECT :v AS x").bind("v", 1).bind("v", 2).execute();
            REQUIRE(*r3[0].as_int64("x") == 2);

            // 位置/命名混用 → 通用层抛
            REQUIRE_THROWS_AS(co_await sess.stmt("SELECT :a AS x").bind(1).bind("a", 2).execute(), std::runtime_error);
            REQUIRE_THROWS_AS(co_await sess.stmt("SELECT :a AS x").bind("a", 2).bind(1).execute(), std::runtime_error);

            // 位置绑定数量多于占位符 → sqlite 层抛 db_exception
            REQUIRE_THROWS_AS(co_await sess.stmt("SELECT :a AS x").bind(1).bind(2).execute(), db::db_exception);

            // 未绑定的命名参数 → 通用层抛
            REQUIRE_THROWS_AS(co_await sess.stmt("SELECT :a AS x").execute(), std::runtime_error);
        },
        [&](std::exception_ptr e) { err = e; });
    ioc.run();
    if (err)
    {
        std::rethrow_exception(err);
    }
}

TEST_CASE("db(sqlite): into scalar types", "[db][sqlite]")
{
    net::io_context ioc;
    std::exception_ptr err;
    net::co_spawn(
        ioc,
        [&]() -> net::awaitable<void>
        {
            auto sess = co_await db::session::connect(ioc.get_executor(), "sqlite", "db=:memory:");
            co_await sess.query("CREATE TABLE t (a INTEGER, s TEXT, n INTEGER)");
            co_await sess.query("INSERT INTO t VALUES (1, 'x', NULL)");

            // 位置序（第一列）
            int64_t a = 0;
            co_await sess.query("SELECT a FROM t", db::into(a));
            REQUIRE(a == 1);

            // 下标
            int64_t b = 0;
            co_await sess.query("SELECT a, s FROM t", db::into(b, 0));
            REQUIRE(b == 1);

            // 列名
            std::string s;
            co_await sess.query("SELECT a, s FROM t", db::into(s, "s"));
            REQUIRE(s == "x");

            // 裸类型 + prepared stmt
            int64_t c = 0;
            co_await sess.stmt("SELECT :v AS a").bind("v", 7).execute(db::into(c, "a"));
            REQUIRE(c == 7);

            // NULL → 抛异常（与 optional 的 nullopt 语义不同）
            REQUIRE_THROWS_AS(co_await sess.query("SELECT n FROM t", db::into(a, 0)), std::runtime_error);
        },
        [&](std::exception_ptr e) { err = e; });
    ioc.run();
    if (err)
    {
        std::rethrow_exception(err);
    }
}

TEST_CASE("db(sqlite): bind optional syntax sugar", "[db][sqlite]")
{
    net::io_context ioc;
    std::exception_ptr err;
    net::co_spawn(
        ioc,
        [&]() -> net::awaitable<void>
        {
            auto sess = co_await db::session::connect(ioc.get_executor(), "sqlite", "db=:memory:");
            co_await sess.query("CREATE TABLE t (id INTEGER PRIMARY KEY, a INTEGER, s TEXT, d REAL)");

            // 命名绑定：有值 → 值；nullopt → NULL
            co_await sess.query("INSERT INTO t VALUES (1, :a, :s, :d)",
                                db::bind("a", std::optional<int64_t> { 42 }),
                                db::bind("s", std::optional<std::string> {}),
                                db::bind("d", std::optional<double> { 3.5 }));

            // 位置绑定 + nullopt
            co_await sess.query("INSERT INTO t VALUES (2, :a, :s, :d)",
                                db::bind(std::optional<int> {}),
                                db::bind(std::optional<std::string> { std::string("y") }),
                                db::bind(std::optional<double> {}));

            auto r = co_await sess.query("SELECT a, s, d FROM t ORDER BY id");
            REQUIRE(r.row_count() == 2);
            REQUIRE(*r[0].as_int64("a") == 42);
            REQUIRE(r[0].is_null("s"));
            REQUIRE(*r[0].as_double("d") == 3.5);
            REQUIRE(r[1].is_null("a"));
            REQUIRE(*r[1].as_string("s") == "y");
            REQUIRE(r[1].is_null("d"));
        },
        [&](std::exception_ptr e) { err = e; });
    ioc.run();
    if (err)
    {
        std::rethrow_exception(err);
    }
}

TEST_CASE("db(sqlite): repeated named placeholders", "[db][sqlite]")
{
    net::io_context ioc;
    std::exception_ptr err;
    net::co_spawn(
        ioc,
        [&]() -> net::awaitable<void>
        {
            auto sess = co_await db::session::connect(ioc.get_executor(), "sqlite", "db=:memory:");

            // 同一个命名参数出现多次：每处占位符都取同一绑定值
            auto r = co_await sess.stmt("SELECT :a + :a AS x").bind("a", 21).execute();
            REQUIRE(*r[0].as_int64("x") == 42);

            // 与另一个命名参数交错
            auto r2 = co_await sess.stmt("SELECT :a + :b + :a AS x").bind("a", 10).bind("b", 5).execute();
            REQUIRE(*r2[0].as_int64("x") == 25);

            // query 路径同样支持
            auto r3 = co_await sess.query("SELECT :a + :a AS x", db::bind("a", 7));
            REQUIRE(*r3[0].as_int64("x") == 14);

            // 同名重复绑定 → 后者生效（每处占位符都取最终值）
            auto r4 = co_await sess.stmt("SELECT :a + :a AS x").bind("a", 1).bind("a", 2).execute();
            REQUIRE(*r4[0].as_int64("x") == 4);
        },
        [&](std::exception_ptr e) { err = e; });
    ioc.run();
    if (err)
    {
        std::rethrow_exception(err);
    }
}

TEST_CASE("db(sqlite): query bind parity with stmt", "[db][sqlite]")
{
    net::io_context ioc;
    std::exception_ptr err;
    net::co_spawn(
        ioc,
        [&]() -> net::awaitable<void>
        {
            auto sess = co_await db::session::connect(ioc.get_executor(), "sqlite", "db=:memory:");

            // 位置绑定
            auto r = co_await sess.query("SELECT :a + :b AS x", db::bind(1), db::bind(2));
            REQUIRE(*r[0].as_int64("x") == 3);

            // 位置绑定 + into
            std::optional<int64_t> v;
            co_await sess.query("SELECT :a AS x", db::bind(42), db::into(v, 0));
            REQUIRE(*v == 42);

            // 命名绑定
            auto r2 = co_await sess.query("SELECT :a AS x", db::bind("a", 42));
            REQUIRE(*r2[0].as_int64("x") == 42);

            // 同名重复绑定 → 后者生效
            auto r3 = co_await sess.query("SELECT :a AS x", db::bind("a", 1), db::bind("a", 2));
            REQUIRE(*r3[0].as_int64("x") == 2);

            // 位置/命名混用 → 通用层抛
            REQUIRE_THROWS_AS(co_await sess.query("SELECT :a AS x", db::bind(1), db::bind("a", 2)), std::runtime_error);

            // 位置绑定数量多于占位符 → sqlite 层抛 db_exception
            REQUIRE_THROWS_AS(co_await sess.query("SELECT :a AS x", db::bind(1), db::bind(2)), db::db_exception);
        },
        [&](std::exception_ptr e) { err = e; });
    ioc.run();
    if (err)
    {
        std::rethrow_exception(err);
    }
}

TEST_CASE("db(sqlite): comments in parameterized SQL", "[db][sqlite]")
{
    net::io_context ioc;
    std::exception_ptr err;
    net::co_spawn(
        ioc,
        [&]() -> net::awaitable<void>
        {
            auto sess = co_await db::session::connect(ioc.get_executor(), "sqlite", "db=:memory:");

            // 闭合块注释里的 `;` 和 `:b` 不是语句分隔 / 占位符，真实 SQLite 应正常执行。
            auto r = co_await sess.query("SELECT :a AS v /* :b ; SELECT 999 */", db::bind("a", 42));
            REQUIRE(*r[0].as_int64("v") == 42);

            // 行注释同理；统一 scanner 的规则经真实 prepare/execute 路径生效。
            auto r2 = co_await sess.query("SELECT :a AS v -- :b ; SELECT 999\n", db::bind("a", 7));
            REQUIRE(*r2[0].as_int64("v") == 7);
        },
        [&](std::exception_ptr e) { err = e; });
    ioc.run();
    if (err)
    {
        std::rethrow_exception(err);
    }
}

TEST_CASE("db(sqlite): query(fragment) applies extractors", "[db][sqlite]")
{
    net::io_context ioc;
    std::exception_ptr err;
    net::co_spawn(
        ioc,
        [&]() -> net::awaitable<void>
        {
            auto sess = co_await db::session::connect(ioc.get_executor(), "sqlite", "db=:memory:");

            // 片段自带参数 + 结果提取器。
            db::fragment q { "SELECT :a AS v, :b AS name" };
            q.bind("a", 7).bind("b", "seven");
            std::optional<int64_t> v;
            std::optional<std::string> name;
            auto r = co_await sess.query(q, db::into(v, "v"), db::into(name, "name"));
            REQUIRE(r.row_count() == 1);
            REQUIRE(v == 7);
            REQUIRE(name == "seven");

            // 同一个变参里 mix bind + into：param_arg 绑定，extractor 提取。
            db::fragment q2 { "SELECT :a AS v" };
            std::optional<int64_t> v2;
            co_await sess.query(q2, db::bind("a", 9), db::into(v2, "v"));
            REQUIRE(v2 == 9);
        },
        [&](std::exception_ptr e) { err = e; });
    ioc.run();
    if (err)
    {
        std::rethrow_exception(err);
    }
}

TEST_CASE("db(sqlite): fragment identifiers are quoted", "[db][sqlite]")
{
    net::io_context ioc;
    std::exception_ptr err;
    net::co_spawn(
        ioc,
        [&]() -> net::awaitable<void>
        {
            auto sess = co_await db::session::connect(ioc.get_executor(), "sqlite", "db=:memory:");
            co_await sess.query("CREATE TABLE t (v INTEGER)");
            co_await sess.query("INSERT INTO t VALUES (42)");

            // 命名式 bind_ident(name, identifier_parts)
            db::fragment q { "SELECT {col} FROM {tbl}" };
            q.bind_ident("col", db::identifier_parts{"v"});
            q.bind_ident("tbl", db::identifier_parts{"t"});
            auto r = co_await sess.query(q);
            REQUIRE(r.row_count() == 1);
            REQUIRE(*r[0].as_int64("v") == 42);

            // stmt(fragment) 同样保留标识符占位。
            auto st = sess.stmt(q);
            auto r2 = co_await st.execute();
            REQUIRE(*r2[0].as_int64("v") == 42);

            // 位置式 bind_ident(part) 按 {name} 出现顺序消费。
            db::fragment positional { "SELECT {c} FROM {t}" };
            positional.bind_ident(db::identifier_parts{"v"});
            positional.bind_ident(db::identifier_parts{"t"});
            auto rp = co_await sess.query(positional);
            REQUIRE(rp.row_count() == 1);
            REQUIRE(*rp[0].as_int64("v") == 42);

            // 标识符与值绑定共存：{col} 内联、:v 走绑定。
            db::fragment mixed { "SELECT {col} FROM {tbl} WHERE {col} = :v" };
            mixed.bind_ident("col", db::identifier_parts{"v"});
            mixed.bind_ident("tbl", db::identifier_parts{"t"});
            mixed.bind("v", 42);
            auto r3 = co_await sess.query(mixed);
            REQUIRE(r3.row_count() == 1);
            REQUIRE(*r3[0].as_int64("v") == 42);

            db::fragment bad;
            REQUIRE_THROWS_AS(bad.bind_ident("c", db::identifier_parts{"v; DROP TABLE t"}), db::db_exception);
        },
        [&](std::exception_ptr e) { err = e; });
    ioc.run();
    if (err)
    {
        std::rethrow_exception(err);
    }
}

TEST_CASE("db(sqlite): identifier binding failures propagate", "[db][sqlite]")
{
    net::io_context ioc;
    std::exception_ptr err;
    net::co_spawn(
        ioc,
        [&]() -> net::awaitable<void>
        {
            auto sess = co_await db::session::connect(ioc.get_executor(), "sqlite", "db=:memory:");
            co_await sess.query("CREATE TABLE t (v INTEGER)");
            co_await sess.query("INSERT INTO t VALUES (42)");

            // 未绑定的 {name} → 执行期抛 unbound_identifier（不是静默生成坏 SQL）。
            {
                db::fragment q { "SELECT {missing} FROM t" };
                bool caught = false;
                try
                {
                    (void)co_await sess.query(q);
                }
                catch (db::db_exception const& e)
                {
                    caught = true;
                    REQUIRE(e.code() == db::make_error_code(db::error::unbound_identifier));
                }
                REQUIRE(caught);
            }

            // 标识符有效但值 :missing 没绑定 → unbound_parameter。
            {
                db::fragment q { "SELECT {c} FROM t WHERE v = :missing" };
                q.bind_ident("c", db::identifier_parts{"v"});
                bool caught = false;
                try
                {
                    (void)co_await sess.query(q);
                }
                catch (db::db_exception const& e)
                {
                    caught = true;
                    REQUIRE(e.code() == db::make_error_code(db::error::unbound_parameter));
                }
                REQUIRE(caught);
            }

            // stmt(fragment) 路径同样传播未绑定错误。
            {
                db::fragment q { "SELECT {missing} FROM t" };
                auto st = sess.stmt(q);
                bool caught = false;
                try
                {
                    (void)co_await st.execute();
                }
                catch (db::db_exception const& e)
                {
                    caught = true;
                    REQUIRE(e.code() == db::make_error_code(db::error::unbound_identifier));
                }
                REQUIRE(caught);
            }

            // 上述失败都发生在渲染期，不毒化会话：后续查询仍能正常执行。
            db::fragment good { "SELECT {c} FROM t" };
            good.bind_ident("c", db::identifier_parts{"v"});
            auto r = co_await sess.query(good);
            REQUIRE(r.row_count() == 1);
            REQUIRE(*r[0].as_int64("v") == 42);
        },
        [&](std::exception_ptr e) { err = e; });
    ioc.run();
    if (err)
    {
        std::rethrow_exception(err);
    }
}

TEST_CASE("db(sqlite): prepared_statement binds identifiers", "[db][sqlite]")
{
    net::io_context ioc;
    std::exception_ptr err;
    net::co_spawn(
        ioc,
        [&]() -> net::awaitable<void>
        {
            auto sess = co_await db::session::connect(ioc.get_executor(), "sqlite", "db=:memory:");
            co_await sess.query("CREATE TABLE t1 (v INTEGER)");
            co_await sess.query("INSERT INTO t1 VALUES (42)");
            co_await sess.query("CREATE TABLE t2 (v INTEGER)");
            co_await sess.query("INSERT INTO t2 VALUES (7)");

            // 纯字符串语句也能用 {name}：标识符由语句的默认值提供。
            auto st = sess.stmt("SELECT {col} FROM {tbl}");
            auto r = co_await st.bind_ident("col", db::identifier_parts{"v"}).bind_ident("tbl", db::identifier_parts{"t1"}).execute();
            REQUIRE(r.row_count() == 1);
            REQUIRE(*r[0].as_int64("v") == 42);

            // 改绑命名标识符后复用同一条语句（渲染文本变化，走新的缓存项）。
            st.bind_ident("tbl", db::identifier_parts{"t2"});
            auto r2 = co_await st.execute();
            REQUIRE(*r2[0].as_int64("v") == 7);

            // reset() 清空 bind_ident*() 的默认值，{name} 重新变成未绑定。
            st.reset();
            bool caught = false;
            try
            {
                (void)co_await st.execute();
            }
            catch (db::db_exception const& e)
            {
                caught = e.code() == db::make_error_code(db::error::unbound_identifier);
            }
            REQUIRE(caught);

            // 位置式标识符与值绑定共存。
            auto st2 = sess.stmt("SELECT {c} FROM {t} WHERE v = :v");
            auto r3 = co_await st2.bind_ident(db::identifier_parts{"v"})
                          .bind_ident(db::identifier_parts{"t1"})
                          .bind("v", 42)
                          .execute();
            REQUIRE(*r3[0].as_int64("v") == 42);

            // 非法标识符在 bind_ident*() 时就被拒绝。
            auto st3 = sess.stmt("SELECT {c} FROM t1");
            try
            {
                st3.bind_ident("c", db::identifier_parts{"bad name"});
                FAIL("expected db_exception");
            }
            catch (db::db_exception const& e)
            {
                REQUIRE(e.code() == db::make_error_code(db::error::invalid_identifier));
            }

            // 标识符的命名/位置混用 → mixed_parameters。
            auto st4 = sess.stmt("SELECT {a}, {b}");
            st4.bind_ident(db::identifier_parts{"v"});
            try
            {
                st4.bind_ident("b", db::identifier_parts{"t1"});
                FAIL("expected db_exception");
            }
            catch (db::db_exception const& e)
            {
                REQUIRE(e.code() == db::make_error_code(db::error::mixed_parameters));
            }

            // stmt(fragment) 的预置标识符属于「预置」层，reset() 后仍然可用。
            db::fragment q { "SELECT {c} FROM t1" };
            q.bind_ident("c", db::identifier_parts{"v"});
            auto st5 = sess.stmt(std::move(q));
            st5.bind_ident("c", db::identifier_parts{"v"});
            st5.reset();
            auto r4 = co_await st5.execute();
            REQUIRE(*r4[0].as_int64("v") == 42);
        },
        [&](std::exception_ptr e) { err = e; });
    ioc.run();
    if (err)
    {
        std::rethrow_exception(err);
    }
}

TEST_CASE("db(sqlite): query and execute accept bind_ident arguments", "[db][sqlite]")
{
    net::io_context ioc;
    std::exception_ptr err;
    net::co_spawn(
        ioc,
        [&]() -> net::awaitable<void>
        {
            auto sess = co_await db::session::connect(ioc.get_executor(), "sqlite", "db=:memory:");
            co_await sess.query("CREATE TABLE t1 (v INTEGER)");
            co_await sess.query("INSERT INTO t1 VALUES (42)");
            co_await sess.query("CREATE TABLE t2 (v INTEGER)");
            co_await sess.query("INSERT INTO t2 VALUES (7)");

            // 命名式标识符与值绑定混在同一个变参列表里。
            auto r = co_await sess.query("SELECT {c} FROM {t} WHERE v = :v",
                                         db::bind_ident("c", db::identifier_parts{"v"}),
                                         db::bind_ident("t", db::identifier_parts{"t1"}),
                                         db::bind("v", 42));
            REQUIRE(r.row_count() == 1);
            REQUIRE(*r[0].as_int64("v") == 42);

            // 位置式标识符按 {name} 出现顺序消费。
            auto r2 = co_await sess.query(
                "SELECT {a} FROM {b}", db::bind_ident(db::identifier_parts{"v"}),
                db::bind_ident(db::identifier_parts{"t2"}));
            REQUIRE(*r2[0].as_int64("v") == 7);

            // 片段里没绑的 {t} 由本次变参补上。
            db::fragment q { "SELECT {c} FROM {t}" };
            q.bind_ident("c", db::identifier_parts{"v"});
            auto r3 = co_await sess.query(q, db::bind_ident("t", db::identifier_parts{"t2"}));
            REQUIRE(*r3[0].as_int64("v") == 7);

            // 变参与片段同名时后者覆盖（t1 → t2）。
            db::fragment q2 { "SELECT {c} FROM {t}" };
            q2.bind_ident("c", db::identifier_parts{"v"});
            q2.bind_ident("t", db::identifier_parts{"t1"});
            auto r4 = co_await sess.query(q2, db::bind_ident("t", db::identifier_parts{"t2"}));
            REQUIRE(*r4[0].as_int64("v") == 7);

            // prepared_statement：本次标识符只对这一次生效，且能覆盖默认值。
            auto st = sess.stmt("SELECT {c} FROM {t}");
            st.bind_ident("c", db::identifier_parts{"v"});
            auto r5 = co_await st.execute(db::bind_ident("t", db::identifier_parts{"t1"}));
            REQUIRE(*r5[0].as_int64("v") == 42);

            st.bind_ident("t", db::identifier_parts{"t1"});
            auto r6 = co_await st.execute(db::bind_ident("t", db::identifier_parts{"t2"}));
            REQUIRE(*r6[0].as_int64("v") == 7);

            st.reset();
            bool caught = false;
            try
            {
                (void)co_await st.execute();
            }
            catch (db::db_exception const& e)
            {
                caught = e.code() == db::make_error_code(db::error::unbound_identifier);
            }
            REQUIRE(caught);

            // 片段位置式 + 变参命名式 → mixed_parameters。
            db::fragment pos { "SELECT {a} FROM {b}" };
            pos.bind_ident(db::identifier_parts{"v"});
            try
            {
                (void)co_await sess.query(pos, db::bind_ident("b", db::identifier_parts{"t1"}));
                FAIL("expected db_exception");
            }
            catch (db::db_exception const& e)
            {
                REQUIRE(e.code() == db::make_error_code(db::error::mixed_parameters));
            }

            // 变参里的非法标识符在渲染期（访问数据库前）拒绝。
            try
            {
                (void)co_await sess.query("SELECT {c} FROM t1", db::bind_ident("c", db::identifier_parts{"bad name"}));
                FAIL("expected db_exception");
            }
            catch (db::db_exception const& e)
            {
                REQUIRE(e.code() == db::make_error_code(db::error::invalid_identifier));
            }

            // 位置式标识符少于占位符 → identifier_count_mismatch。
            try
            {
                (void)co_await sess.query(
                    "SELECT {a}, {b} FROM t1", db::bind_ident(db::identifier_parts{"v"}));
                FAIL("expected db_exception");
            }
            catch (db::db_exception const& e)
            {
                REQUIRE(e.code() == db::make_error_code(db::error::identifier_count_mismatch));
            }
        },
        [&](std::exception_ptr e) { err = e; });
    ioc.run();
    if (err)
    {
        std::rethrow_exception(err);
    }
}

TEST_CASE("db(sqlite): execute with bind args", "[db][sqlite]")
{
    net::io_context ioc;
    std::exception_ptr err;
    net::co_spawn(
        ioc,
        [&]() -> net::awaitable<void>
        {
            auto sess = co_await db::session::connect(ioc.get_executor(), "sqlite", "db=:memory:");

            // 命名 + into
            std::optional<int64_t> v;
            co_await sess.stmt("SELECT :a AS x").execute(db::bind("a", 42), db::into(v, 0));
            REQUIRE(*v == 42);

            // 位置绑定
            auto r = co_await sess.stmt("SELECT :a + :b AS x").execute(db::bind(10), db::bind(32));
            REQUIRE(*r[0].as_int64("x") == 42);

            // 与链式 bind 混用
            auto mix = co_await sess.stmt("SELECT :a + :b AS x").bind(10).execute(db::bind(32));
            REQUIRE(*mix[0].as_int64("x") == 42);

            // 绑定了 SQL 中不存在的名字 → 抛
            REQUIRE_THROWS_AS(co_await sess.stmt("SELECT :a AS x").execute(db::bind("nope", 1)), std::runtime_error);
        },
        [&](std::exception_ptr e) { err = e; });
    ioc.run();
    if (err)
    {
        std::rethrow_exception(err);
    }
}

TEST_CASE("db: render_query placeholder comes from backend", "[db]")
{
    namespace detail = db::detail;

    struct stub_backend : detail::backend
    {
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
        execute(std::string_view) override
        {
            co_return db::result {};
        }
        net::awaitable<detail::statement_handle>
        prepare(std::string_view) override
        {
            co_return detail::statement_handle {};
        }
        net::awaitable<db::result>
        execute_statement(detail::statement_handle, std::vector<db::param> const&) override
        {
            co_return db::result {};
        }
        net::awaitable<void>
        close_statement(detail::statement_handle) noexcept override
        {
            co_return;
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

    // 后端决定占位符文本：默认 `?`（MySQL/SQLite 同款）
    stub_backend def;
    auto r1 = detail::render_query("SELECT :a + :a AS x", { db::bind("a", 5) }, def);
    REQUIRE(r1.sql == "SELECT ? + ? AS x");
    REQUIRE(r1.params.size() == 2);

    // `$N` 风格：同名重复也独立编号（每处独立参数）
    struct dollar_backend : stub_backend
    {
        std::string
        placeholder(size_t index, std::string_view) const override
        {
            return "$" + std::to_string(index + 1);
        }
    };
    dollar_backend dollar;
    auto r2 = detail::render_query("SELECT :a + :a AS x", { db::bind("a", 5) }, dollar);
    REQUIRE(r2.sql == "SELECT $1 + $2 AS x");
    REQUIRE(r2.params.size() == 2);

    // `$N` 位置绑定按序编号
    auto r4 = detail::render_query("SELECT :a + :b AS x", { db::bind(1), db::bind(2) }, dollar);
    REQUIRE(r4.sql == "SELECT $1 + $2 AS x");
    REQUIRE(r4.params.size() == 2);

    // 命名风格后端：直接使用参数名
    struct name_backend : stub_backend
    {
        std::string
        placeholder(size_t, std::string_view name) const override
        {
            return name.empty() ? "?" : ":" + std::string(name);
        }
    };
    name_backend named;
    auto r5 = detail::render_query("SELECT :a + :a AS x", { db::bind("a", 5) }, named);
    REQUIRE(r5.sql == "SELECT :a + :a AS x");
    REQUIRE(r5.params.size() == 2);

    // 字符串字面量 "values"（普通位置）不会误触发 VALUES 分支
    auto r11 = detail::render_query("SELECT :a AS x FROM t WHERE s = 'values'", { db::bind("a", 7) }, def);
    REQUIRE(r11.sql == "SELECT ? AS x FROM t WHERE s = 'values'");
    REQUIRE(r11.params.size() == 1);

    // 绑定值就是字符串 "values"
    auto r12 = detail::render_query("INSERT INTO t (s) VALUES (:s)", { db::bind("s", std::string("values")) }, def);
    REQUIRE(r12.sql == "INSERT INTO t (s) VALUES (?)");
    REQUIRE(r12.params.size() == 1);

    // VALUES 组内字符串字面量 + 占位符（单行）：字面量保留，占位符原地展开
    auto r13 = detail::render_query("INSERT INTO t (s, n) VALUES ('values', :n)", { db::bind("n", 3) }, def);
    REQUIRE(r13.sql == "INSERT INTO t (s, n) VALUES ('values', ?)");
    REQUIRE(r13.params.size() == 1);
}

TEST_CASE("db(sqlite): busy_timeout config round-trips", "[db][sqlite]")
{
    db::sqlite_config cfg;
    cfg.busy_timeout = std::chrono::milliseconds(1500);
    auto s = cfg.to_connection_string();
    REQUIRE(s.find("busy_timeout=1500") != std::string::npos);
    auto parsed = db::options::parse(s);
    REQUIRE(parsed.as_int("busy_timeout").value_or(-1) == 1500);
}

TEST_CASE("db(sqlite): error message carries sqlite rc and expanded sql", "[db][sqlite]")
{
    net::io_context ioc;
    std::exception_ptr err;
    net::co_spawn(
        ioc,
        [&]() -> net::awaitable<void>
        {
            auto s = co_await db::session::connect(ioc.get_executor(), "sqlite", "db=:memory:");
            // 唯一约束冲突在 step 阶段报 SQLITE_CONSTRAINT（prepare 成功），错误消息应携带 rc 与展开参数后的 SQL
            co_await s.query("CREATE TABLE t (id INTEGER PRIMARY KEY, u TEXT UNIQUE)");
            co_await s.query("INSERT INTO t VALUES (1, 'x')");
            bool caught = false;
            try
            {
                co_await s.query("INSERT INTO t VALUES (:a, :u)", db::bind("a", 2), db::bind("u", std::string("x")));
            }
            catch (db::db_exception const& ex)
            {
                caught = true;
                auto what = std::string(ex.what());
                REQUIRE(what.find("[sqlite rc=") != std::string::npos);
                REQUIRE(what.find("expanded:") != std::string::npos);
                REQUIRE(what.find("'x'") != std::string::npos);
            }
            REQUIRE(caught);
        },
        [&](std::exception_ptr e) { err = e; });
    ioc.run();
    if (err)
    {
        std::rethrow_exception(err);
    }
}

TEST_CASE("db(sqlite): busy_timeout waits for a held write lock", "[db][sqlite]")
{
    auto path = (std::filesystem::temp_directory_path() / "httplib_busy.db").string();
    {
        std::error_code ec;
        std::filesystem::remove(path, ec);
    }

    std::atomic<bool> locked { false };
    std::atomic<bool> started { false };
    std::exception_ptr errA;
    std::exception_ptr errB;

    // 会话 A（独立线程 + 独立 io_context）：BEGIN EXCLUSIVE 立即持有最高级写锁，
    // 等主线程开始写入后稍候再 COMMIT。EXCLUSIVE 下 A 的 COMMIT 无需升级锁（直接释放），
    // 不会被 B 的 SHARED 锁阻塞（回滚模式下 B 的 SHARED 锁会挡住 deferred 事务的 COMMIT 升级）。
    std::thread th(
        [&]
        {
            net::io_context ioc2;
            net::co_spawn(
                ioc2,
                [&]() -> net::awaitable<void>
                {
                    auto a = co_await db::session::connect(ioc2.get_executor(), "sqlite", "db=" + path);
                    co_await a.query("CREATE TABLE t (id INTEGER PRIMARY KEY)");
                    co_await a.query("BEGIN EXCLUSIVE");
                    co_await a.query("INSERT INTO t VALUES (1)");
                    locked = true;
                    while (!started.load())
                    {
                        std::this_thread::sleep_for(std::chrono::milliseconds(1));
                    }
                    // 确保主线程的 INSERT 已进入忙等待后再释放锁
                    std::this_thread::sleep_for(std::chrono::milliseconds(150));
                    co_await a.query("COMMIT");
                },
                [&](std::exception_ptr e) { errA = e; });
            ioc2.run();
        });

    // 主线程：带 busy_timeout 连接，持锁期间写入应阻塞等待而非立即 SQLITE_BUSY
    net::io_context ioc1;
    net::co_spawn(
        ioc1,
        [&]() -> net::awaitable<void>
        {
            auto b = co_await db::session::connect(ioc1.get_executor(), "sqlite", "db=" + path + " busy_timeout=3000");
            while (!locked.load())
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            started = true;
            co_await b.query("INSERT INTO t VALUES (2)"); // 忙等待至会话 A 提交后成功
            auto r = co_await b.query("SELECT COUNT(*) AS n FROM t");
            REQUIRE(*r[0].as_int64("n") == 2);
        },
        [&](std::exception_ptr e) { errB = e; });
    ioc1.run();
    th.join();

    {
        std::error_code ec;
        std::filesystem::remove(path, ec);
    }
    if (errA)
    {
        std::rethrow_exception(errA);
    }
    if (errB)
    {
        std::rethrow_exception(errB);
    }
}
TEST_CASE("db(sqlite): blocking SQLite waits run off the io thread", "[db][sqlite]")
{
    auto path = (std::filesystem::temp_directory_path() / "httplib_sqlite_async_io.db").string();
    {
        std::error_code ec;
        std::filesystem::remove(path, ec);
    }

    net::io_context ioc;
    std::exception_ptr err;
    bool timer_fired = false;
    bool writer_failed_as_deadlock = false;
    bool writer_succeeded = false;
    auto timer_fired_at = std::chrono::steady_clock::time_point {};
    auto writer_done_at = std::chrono::steady_clock::time_point {};
    long long writer_elapsed_ms = 0;

    net::co_spawn(
        ioc,
        [&]() -> net::awaitable<void>
        {
            auto holder = co_await db::session::connect(ioc.get_executor(), "sqlite", "db=" + path);
            co_await holder.query("CREATE TABLE t (id INTEGER PRIMARY KEY)");
            co_await holder.query("BEGIN EXCLUSIVE");
            co_await holder.query("INSERT INTO t VALUES (1)");

            auto writer
                = co_await db::session::connect(ioc.get_executor(), "sqlite", "db=" + path + " busy_timeout=400");

            net::steady_timer timer(ioc);
            timer.expires_after(std::chrono::milliseconds(50));
            net::co_spawn(
                ioc,
                [&]() -> net::awaitable<void>
                {
                    co_await timer.async_wait(net::use_awaitable);
                    timer_fired_at = std::chrono::steady_clock::now();
                    timer_fired = true;
                },
                [](std::exception_ptr) {});

            auto const started = std::chrono::steady_clock::now();
            try
            {
                // 参数化 query 会走 prepare -> execute_statement -> close_statement 三段落，
                // 写锁冲突时忙等待发生在连接 strand（thread_pool）上，不应阻塞当前 io_context。
                co_await writer.query("INSERT INTO t VALUES (:id)", db::bind("id", 2));
                writer_succeeded = true;
            }
            catch (db::db_exception const& ex)
            {
                writer_failed_as_deadlock = ex.code() == db::make_error_code(db::error::deadlock);
            }
            writer_done_at = std::chrono::steady_clock::now();
            writer_elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(writer_done_at - started).count();

            // 再让出执行权一段时间：若忙等待阻塞了 io 线程，timer 只能在此刻之后才被调度，
            // timer_fired_at 就会晚于 writer_done_at。
            net::steady_timer settle(ioc);
            settle.expires_after(std::chrono::milliseconds(150));
            co_await settle.async_wait(net::use_awaitable);

            co_await holder.query("ROLLBACK");
        },
        [&](std::exception_ptr e) { err = e; });
    ioc.run();

    {
        std::error_code ec;
        std::filesystem::remove(path, ec);
    }
    if (err)
    {
        std::rethrow_exception(err);
    }
    REQUIRE_FALSE(writer_succeeded);
    REQUIRE(writer_failed_as_deadlock);
    REQUIRE(writer_elapsed_ms >= 250); // busy_timeout 确实等待了约 400ms
    REQUIRE(timer_fired);
    REQUIRE(timer_fired_at < writer_done_at); // io 线程在等待期间仍能调度定时器
}
#else
#include <catch2/catch_test_macros.hpp>
TEST_CASE("db(sqlite): skipped", "[db][sqlite]") { SKIP("requires HTTPLIB_ENABLED_DATABASE_SQLITE"); }
#endif
