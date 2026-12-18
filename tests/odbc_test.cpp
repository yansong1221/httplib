#include "httplib/db/error.hpp"
#include "httplib/db/retry.hpp"
#include "httplib/db/runtime/session.hpp"
#include "httplib/db/sql/bind.hpp"
#include "httplib/db/sql/builder.hpp"
#include "httplib/db/sql/dsl.hpp"
#include "httplib/db/value/temporal.hpp"
#include "httplib/forward.hpp"
#ifdef HTTPLIB_ENABLED_DATABASE_ODBC
#include <atomic>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/thread_pool.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/asio/use_future.hpp>
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <string>
#include <tuple>
#include <vector>

using Catch::Approx;
using namespace std::chrono_literals;

namespace db = httplib::db;
namespace net = httplib::net;

namespace
{
    // 本地 SQL Server（通过 ODBC Driver 17）测试库；连接失败时用例 SKIP。
    // 可用环境变量 ODBC_TEST_CONNSTR 覆盖连接串（Linux 需 SQL 认证，Windows 默认集成认证）。
    db::odbc_config
    odbc_test_config()
    {
        db::odbc_config cfg;
        if (char const* cs = std::getenv("ODBC_TEST_CONNSTR"); cs && *cs)
        {
            cfg.connection_string = cs;
        }
        else
        {
            cfg.connection_string
                = "Driver={ODBC Driver 17 for SQL Server};Server=localhost;Database=master;Trusted_Connection=yes;";
        }
        return cfg;
    }

    void
    rethrow_or_skip(std::exception_ptr err)
    {
        if (!err)
        {
            return;
        }
        try
        {
            std::rethrow_exception(err);
        }
        catch (db::db_exception const& ex)
        {
            if (std::string(ex.what()).find("odbc connect") != std::string::npos)
            {
                SKIP("no local SQL Server ODBC data source");
            }
            throw;
        }
    }

    net::awaitable<void>
    setup_database(db::session& sess)
    {
        co_await sess.query("IF DB_ID('httplib_odbc_test') IS NULL CREATE DATABASE httplib_odbc_test");
        co_await sess.query("USE httplib_odbc_test");
        co_await sess.query("IF OBJECT_ID('httplib_odbc_t', 'U') IS NOT NULL DROP TABLE httplib_odbc_t");
        co_await sess.query(
            "CREATE TABLE httplib_odbc_t (id INT IDENTITY(1,1) PRIMARY KEY, a BIGINT NULL, b VARCHAR(200) NULL, "
            "c DECIMAL(18,4) NULL, d VARBINARY(64) NULL, e DATE NULL, f DATETIME2(6) NULL, g TIME(6) NULL, "
            "h DATETIMEOFFSET(6) NULL)");
        co_await sess.query("IF OBJECT_ID('httplib_odbc_i', 'U') IS NOT NULL DROP TABLE httplib_odbc_i");
        co_await sess.query("CREATE TABLE httplib_odbc_i (id INT IDENTITY(1,1) PRIMARY KEY, v INT NOT NULL)");
    }
} // namespace

TEST_CASE("db(odbc): query and bindings", "[db][odbc]")
{
    net::io_context ioc;
    std::exception_ptr err;
    net::co_spawn(
        ioc,
        [&]() -> net::awaitable<void>
        {
            auto sess
                = co_await db::session::connect(ioc.get_executor(), "odbc", odbc_test_config().to_connection_string());
            co_await setup_database(sess);

            // 纯文本查询
            auto one = co_await sess.query("SELECT 1 AS x, 'hi' AS s, NULL AS n");
            REQUIRE(one.row_count() == 1);
            REQUIRE(*one[0].as_int64("x") == 1);
            REQUIRE(*one[0].as_string("s") == "hi");
            REQUIRE(!one[0].as_int64("n").has_value());

            // 命名标量绑定（各类型）
            auto ins = co_await sess.query(
                "INSERT INTO httplib_odbc_t (a, b, c, d, e, f, g) VALUES (:a, :b, :c, :d, :e, :f, :g)",
                db::bind("a", int64_t { -42 }),
                db::bind("b", std::string("hello odbc")),
                db::bind("c", std::string("123.4567")),
                db::bind("d", std::span<std::byte const> { reinterpret_cast<std::byte const*>("blob123"), 7 }),
                db::bind("e", db::date { 2024, 3, 5 }),
                db::bind("f", db::datetime { 2024, 3, 5, 10, 20, 30, 600000 }),
                db::bind("g", db::time { 10, 20, 30, 0 }));
            REQUIRE(ins.affected_rows() == 1);

            auto r = co_await sess.query("SELECT TOP 1 a, b, c, d, e, f, g FROM httplib_odbc_t ORDER BY id DESC");
            REQUIRE(r.row_count() == 1);
            REQUIRE(*r[0].as_int64("a") == -42);
            REQUIRE(*r[0].as_string("b") == "hello odbc");
            REQUIRE(Approx(*r[0].as_double("c")) == 123.4567);
            auto blob = r[0].as_blob("d");
            REQUIRE(blob.has_value());
            REQUIRE(blob->size() == 7);
            REQUIRE(std::string(reinterpret_cast<char const*>(blob->data()), blob->size()) == "blob123");
            REQUIRE(*r[0].as_date("e") == db::date { 2024, 3, 5 });
            REQUIRE(*r[0].as_datetime("f") == db::datetime { 2024, 3, 5, 10, 20, 30, 600000 });
            REQUIRE(*r[0].as_time("g") == db::time { 10, 20, 30, 0 });

            // uint64 / double / bool 绑定
            co_await sess.query("INSERT INTO httplib_odbc_t (a, c) VALUES (:a, :c)",
                                db::bind("a", uint64_t { 999 }),
                                db::bind("c", std::string("1.5")));
            auto r2 = co_await sess.query("SELECT a, c FROM httplib_odbc_t WHERE a = 999");
            REQUIRE(*r2[0].as_uint64("a") == 999);
            REQUIRE(Approx(*r2[0].as_double("c")) == 1.5);

            // NULL 绑定（optional nullopt）
            co_await sess.query("INSERT INTO httplib_odbc_t (a, b) VALUES (:a, :b)",
                                db::bind("a", std::optional<int64_t> {}),
                                db::bind("b", std::optional<std::string> { std::string("nn") }));
            auto r3 = co_await sess.query("SELECT a, b FROM httplib_odbc_t WHERE b = 'nn'");
            REQUIRE(!r3[0].as_int64("a").has_value());
            REQUIRE(*r3[0].as_string("b") == "nn");

            // 位置绑定
            auto r4 = co_await sess.query("SELECT :x + :y AS s", db::bind(40), db::bind(2));
            REQUIRE(*r4[0].as_int64("s") == 42);

            // 大 blob（>4096B，触发 read_blob 的 SQLGetData 分块读取路径）
            co_await sess.query(
                "IF OBJECT_ID('httplib_odbc_bigblob', 'U') IS NOT NULL DROP TABLE httplib_odbc_bigblob");
            co_await sess.query(
                "CREATE TABLE httplib_odbc_bigblob (id INT IDENTITY(1,1) PRIMARY KEY, b VARBINARY(MAX) NOT NULL)");
            std::vector<std::byte> big(10000);
            for (size_t i = 0; i < big.size(); ++i)
            {
                big[i] = std::byte { static_cast<uint8_t>(i * 31) };
            }
            co_await sess.query("INSERT INTO httplib_odbc_bigblob (b) VALUES (:b)",
                                db::bind("b", std::span<std::byte const>(big)));
            auto rbig = co_await sess.query("SELECT TOP 1 b FROM httplib_odbc_bigblob ORDER BY id DESC");
            REQUIRE(rbig.row_count() == 1);
            auto got = rbig[0].as_blob("b");
            REQUIRE(got.has_value());
            REQUIRE(got->size() == big.size());
            REQUIRE(std::equal(big.begin(), big.end(), got->begin(), got->end()));

            // datetime（墙上时钟）绑定：往返一致
            co_await sess.query("INSERT INTO httplib_odbc_t (f) VALUES (:f)",
                                db::bind("f", db::datetime { 2024, 3, 5, 10, 20, 30, 600000 }));
            auto r5 = co_await sess.query(
                "SELECT f FROM httplib_odbc_t WHERE f >= '2000-01-01' AND f IS NOT NULL ORDER BY id DESC");
            REQUIRE(r5.row_count() >= 1);
            REQUIRE(*r5[0].as_datetime("f") == db::datetime { 2024, 3, 5, 10, 20, 30, 600000 });

            // timestamp（绝对时间点）绑定：SQL Server DATETIMEOFFSET 按 UTC 存，读回还原绝对时间点
            auto tp = std::chrono::system_clock::time_point { std::chrono::milliseconds { 1709629230000 } };
            co_await sess.query("INSERT INTO httplib_odbc_t (h) VALUES (:h)", db::bind("h", tp));
            auto r6 = co_await sess.query("SELECT TOP 1 h FROM httplib_odbc_t WHERE h IS NOT NULL ORDER BY id DESC");
            REQUIRE(r6.row_count() == 1);
            REQUIRE(r6.column_type(0) == db::column_type::timestamp);
            REQUIRE(*r6[0].as_timestamp("h") == tp);
            // as_datetime 读 timestamp 字段走 from_local_time_point（本地墙上时钟），再转回时间点应还原
            REQUIRE(r6[0].as_datetime("h")->to_local_time_point() == tp);

            // prepared_statement：命名 + 位置 + into
            co_await sess.stmt("INSERT INTO httplib_odbc_i (v) VALUES (:v)").execute(db::bind("v", 7));
            auto ps
                = co_await sess.stmt("SELECT COUNT(*) AS c FROM httplib_odbc_i WHERE v = :v").execute(db::bind("v", 7));
            REQUIRE(*ps[0].as_int64("c") == 1);

            std::optional<int64_t> into_v;
            co_await sess.stmt("SELECT :a AS x").execute(db::bind("a", 42), db::into(into_v, 0));
            REQUIRE(*into_v == 42);

            // 未绑定命名参数 → 抛
            REQUIRE_THROWS_AS(co_await sess.query("SELECT :nope AS x"), std::runtime_error);
            REQUIRE_THROWS_AS(co_await sess.stmt("SELECT :nope AS x").execute(db::bind("a", 1)), std::runtime_error);

            // 非法 SQL → db_exception
            REQUIRE_THROWS_AS(co_await sess.query("SELECT * FROM no_such_table_xyz"), db::db_exception);
        },
        [&](std::exception_ptr e) { err = e; });
    ioc.run();
    rethrow_or_skip(err);
}

TEST_CASE("db(odbc): values_clause bulk insert", "[db][odbc]")
{
    net::io_context ioc;
    std::exception_ptr err;
    net::co_spawn(
        ioc,
        [&]() -> net::awaitable<void>
        {
            auto sess
                = co_await db::session::connect(ioc.get_executor(), "odbc", odbc_test_config().to_connection_string());
            co_await setup_database(sess);

            using row = std::tuple<int64_t, std::string>;
            std::vector<row> rows { { 1, "alice" }, { 2, "o'reilly" } };
            auto values = db::sql::values_clause(
                rows, db::identifier_parts{"a"}, db::identifier_parts{"b"});
            auto ins = db::fragment { "INSERT INTO httplib_odbc_t" } + values;

            auto inserted = co_await sess.query(ins);
            REQUIRE(inserted.affected_rows() == 2);

            auto r = co_await sess.query("SELECT a, b FROM httplib_odbc_t ORDER BY a");
            REQUIRE(r.row_count() == 2);
            REQUIRE(*r[0].as_int64("a") == 1);
            REQUIRE(*r[0].as_string("b") == "alice");
            REQUIRE(*r[1].as_int64("a") == 2);
            REQUIRE(*r[1].as_string("b") == "o'reilly");
        },
        [&](std::exception_ptr e) { err = e; });
    ioc.run();
    rethrow_or_skip(err);
}

TEST_CASE("db(odbc): transaction", "[db][odbc]")
{
    net::io_context ioc;
    std::exception_ptr err;
    net::co_spawn(
        ioc,
        [&]() -> net::awaitable<void>
        {
            auto sess
                = co_await db::session::connect(ioc.get_executor(), "odbc", odbc_test_config().to_connection_string());
            co_await setup_database(sess);

            co_await sess.begin_transaction();
            co_await sess.query("INSERT INTO httplib_odbc_i (v) VALUES (:v)", db::bind("v", 1));
            co_await sess.rollback();
            auto after_rb = co_await sess.query("SELECT COUNT(*) AS c FROM httplib_odbc_i");
            REQUIRE(*after_rb[0].as_int64("c") == 0);

            co_await sess.begin_transaction();
            co_await sess.query("INSERT INTO httplib_odbc_i (v) VALUES (:v)", db::bind("v", 2));
            co_await sess.commit();
            auto after_cm = co_await sess.query("SELECT COUNT(*) AS c FROM httplib_odbc_i");
            REQUIRE(*after_cm[0].as_int64("c") == 1);
        },
        [&](std::exception_ptr e) { err = e; });
    ioc.run();
    rethrow_or_skip(err);
}

TEST_CASE("db(odbc): reconnect", "[db][odbc]")
{
    net::io_context ioc;
    std::exception_ptr err;
    net::co_spawn(
        ioc,
        [&]() -> net::awaitable<void>
        {
            auto sess
                = co_await db::session::connect(ioc.get_executor(), "odbc", odbc_test_config().to_connection_string());
            co_await setup_database(sess);

            co_await sess.query("INSERT INTO httplib_odbc_i (v) VALUES (:v)", db::bind("v", 5));
            co_await sess.reconnect();
            // ODBC 的 USE 是会话级状态，reconnect 后回到连接串默认库（master），需重新切换。
            co_await sess.query("USE httplib_odbc_test");
            auto r = co_await sess.query("SELECT COUNT(*) AS c FROM httplib_odbc_i WHERE v = 5");
            REQUIRE(*r[0].as_int64("c") == 1);

            // reconnect 后 prepared 语句仍可用（统一层重建）
            auto ps = co_await sess.stmt("SELECT :a AS x").execute(db::bind("a", 11));
            REQUIRE(*ps[0].as_int64("x") == 11);
        },
        [&](std::exception_ptr e) { err = e; });
    ioc.run();
    rethrow_or_skip(err);
}

TEST_CASE("db(odbc): uniqueidentifier", "[db][odbc]")
{
    net::io_context ioc;
    std::exception_ptr err;
    net::co_spawn(
        ioc,
        [&]() -> net::awaitable<void>
        {
            auto sess
                = co_await db::session::connect(ioc.get_executor(), "odbc", odbc_test_config().to_connection_string());
            co_await sess.query("IF OBJECT_ID('httplib_odbc_u', 'U') IS NOT NULL DROP TABLE httplib_odbc_u");
            co_await sess.query(
                "CREATE TABLE httplib_odbc_u (id INT IDENTITY(1,1) PRIMARY KEY, g UNIQUEIDENTIFIER NULL)");

            // 字符串绑定 GUID → SQL Server 隐式转换
            co_await sess.query("INSERT INTO httplib_odbc_u (g) VALUES (:g)",
                                db::bind("g", std::string("6F9619FF-8B86-D011-B42D-00C04FC964FF")));
            auto r = co_await sess.query("SELECT g FROM httplib_odbc_u");
            REQUIRE(r.row_count() == 1);
            REQUIRE(*r[0].as_string("g") == "6F9619FF-8B86-D011-B42D-00C04FC964FF");

            // NULL GUID（optional nullopt → NULL 绑定）
            co_await sess.query("INSERT INTO httplib_odbc_u (g) VALUES (:g)",
                                db::bind("g", std::optional<std::string> {}));
            auto rn = co_await sess.query("SELECT g FROM httplib_odbc_u WHERE g IS NULL");
            REQUIRE(rn.row_count() == 1);
            REQUIRE(!rn[0].as_string("g").has_value());
        },
        [&](std::exception_ptr e) { err = e; });
    ioc.run();
    rethrow_or_skip(err);
}

TEST_CASE("db(odbc): async notification (slow query does not block io thread)", "[db][odbc]")
{
    net::io_context ioc;
    std::exception_ptr err;
    std::atomic_bool query_done { false };
    bool timer_fired_while_pending = false;

    // 慢查询协程：WAITFOR DELAY 强制驱动走 SQL_STILL_EXECUTING → 事件通知 → SQLCompleteAsync。
    net::co_spawn(
        ioc,
        [&]() -> net::awaitable<void>
        {
            auto sess
                = co_await db::session::connect(ioc.get_executor(), "odbc", odbc_test_config().to_connection_string());
            co_await sess.query("WAITFOR DELAY '00:00:02'");
            query_done.store(true);
        },
        [&](std::exception_ptr e) { err = e; });

    // 定时器协程：300ms 后检查慢查询是否仍在执行。若 ODBC 调用阻塞了 io 线程，
    // 该定时器要等慢查询结束（2s）后才能触发，timer_fired_while_pending 为 false。
    net::co_spawn(
        ioc,
        [&]() -> net::awaitable<void>
        {
            net::steady_timer timer(ioc.get_executor(), std::chrono::milliseconds { 300 });
            co_await timer.async_wait(net::use_awaitable);
            timer_fired_while_pending = !query_done.load();
        },
        [&](std::exception_ptr e) { err = e; });

    ioc.run();
    rethrow_or_skip(err);
    REQUIRE(timer_fired_while_pending);
}

TEST_CASE("db(odbc): multiple result sets", "[db][odbc]")
{
    net::io_context ioc;
    std::exception_ptr err;
    net::co_spawn(
        ioc,
        [&]() -> net::awaitable<void>
        {
            auto sess
                = co_await db::session::connect(ioc.get_executor(), "odbc", odbc_test_config().to_connection_string());
            auto r = co_await sess.query("SELECT 1 AS a; SELECT 'x' AS b");
            REQUIRE(r.resultset_count() == 2);
            REQUIRE(*r[0].as_int64("a") == 1);
            REQUIRE(r.next_resultset());
            REQUIRE(*r[0].as_string("b") == "x");
        },
        [&](std::exception_ptr e) { err = e; });
    ioc.run();
    rethrow_or_skip(err);
}

TEST_CASE("db(odbc): big text VARCHAR(MAX) chunked read", "[db][odbc]")
{
    net::io_context ioc;
    std::exception_ptr err;
    net::co_spawn(
        ioc,
        [&]() -> net::awaitable<void>
        {
            auto sess
                = co_await db::session::connect(ioc.get_executor(), "odbc", odbc_test_config().to_connection_string());
            co_await sess.query(
                "IF OBJECT_ID('httplib_odbc_bigtext', 'U') IS NOT NULL DROP TABLE httplib_odbc_bigtext");
            co_await sess.query(
                "CREATE TABLE httplib_odbc_bigtext (id INT IDENTITY(1,1) PRIMARY KEY, t VARCHAR(MAX) NOT NULL)");

            // 12000 字节文本：触发 SQL_LONGVARCHAR 绑定 + read_text 的 SQL_SUCCESS_WITH_INFO 分块路径。
            std::string txt;
            txt.reserve(12000);
            for (int i = 0; i < 12000; ++i)
            {
                txt.push_back(static_cast<char>('a' + (i % 26)));
            }
            co_await sess.query("INSERT INTO httplib_odbc_bigtext (t) VALUES (:t)", db::bind("t", txt));
            auto r = co_await sess.query("SELECT TOP 1 t FROM httplib_odbc_bigtext ORDER BY id DESC");
            REQUIRE(r.row_count() == 1);
            REQUIRE(*r[0].as_string("t") == txt);
        },
        [&](std::exception_ptr e) { err = e; });
    ioc.run();
    rethrow_or_skip(err);
}

TEST_CASE("db(odbc): datetimeoffset / time2 type mapping", "[db][odbc]")
{
    net::io_context ioc;
    std::exception_ptr err;
    net::co_spawn(
        ioc,
        [&]() -> net::awaitable<void>
        {
            auto sess
                = co_await db::session::connect(ioc.get_executor(), "odbc", odbc_test_config().to_connection_string());
            co_await sess.query("IF OBJECT_ID('httplib_odbc_map', 'U') IS NOT NULL DROP TABLE httplib_odbc_map");
            co_await sess.query("CREATE TABLE httplib_odbc_map (id INT IDENTITY(1,1) PRIMARY KEY, "
                                "o DATETIMEOFFSET(6) NULL, t TIME(3) NULL, ts DATETIME2(7) NULL)");

            co_await sess.query("INSERT INTO httplib_odbc_map (o, t, ts) VALUES "
                                "(CAST('2024-03-05 10:20:30.123456' AS DATETIME2), "
                                "CAST('10:20:30.123' AS TIME(3)), "
                                "CAST('2024-03-05 10:20:30.1234567' AS DATETIME2(7)))");
            // DATETIMEOFFSET 列读回换算成绝对时间点（UTC）：
            // datetime2 → datetimeoffset 的隐式转换偏移固定为 +00:00，即 UTC 时间点。
            db::timestamp o_expected = db::datetime { 2024, 3, 5, 10, 20, 30, 123456 }.to_utc_time_point();
            auto r = co_await sess.query("SELECT TOP 1 o, t, ts FROM httplib_odbc_map ORDER BY id DESC");
            REQUIRE(r.row_count() == 1);
            // DATETIMEOFFSET → SQL_SS_TIMESTAMPOFFSET → timestamp
            REQUIRE(r.column_type(0) == db::column_type::timestamp);
            REQUIRE(*r[0].as_timestamp("o") == o_expected);
            // TIME(3) → SQL_SS_TIME2 → time（小数秒须保留，修复前恒为 0）
            REQUIRE(r.column_type(1) == db::column_type::time);
            REQUIRE(*r[0].as_time("t") == db::time { 10, 20, 30, 123000 });
            // DATETIME2(7) → SQL_SS_TIMESTAMP2 → datetime
            REQUIRE(r.column_type(2) == db::column_type::datetime);
            REQUIRE(*r[0].as_datetime("ts") == db::datetime { 2024, 3, 5, 10, 20, 30, 123456 });

            // TIME 参数绑定也须保留小数秒（SQL_SS_TIME2 + SQL_C_BINARY）。
            co_await sess.query("INSERT INTO httplib_odbc_map (t) VALUES (:t)",
                                db::bind("t", db::time { 11, 22, 33, 456000 }));
            auto r2 = co_await sess.query("SELECT TOP 1 t FROM httplib_odbc_map ORDER BY id DESC");
            REQUIRE(*r2[0].as_time("t") == db::time { 11, 22, 33, 456000 });
        },
        [&](std::exception_ptr e) { err = e; });
    ioc.run();
    rethrow_or_skip(err);
}

TEST_CASE("db(odbc): long error message is clamped", "[db][odbc]")
{
    net::io_context ioc;
    std::exception_ptr err;
    net::co_spawn(
        ioc,
        [&]() -> net::awaitable<void>
        {
            auto sess
                = co_await db::session::connect(ioc.get_executor(), "odbc", odbc_test_config().to_connection_string());

            // RAISERROR 消息上限 2047 字节；此处 1500+，足以越过 odbc_error_text 的 1024 栈缓冲。
            std::string msg;
            msg.reserve(1500);
            while (msg.size() < 1500)
            {
                msg += "httplib_odbc_longerr_";
            }

            bool threw = false;
            std::string what;
            try
            {
                co_await sess.query("RAISERROR('" + msg + "', 16, 1)");
            }
            catch (db::db_exception const& ex)
            {
                threw = true;
                what = ex.what();
            }
            REQUIRE(threw);
            // SQL Server 驱动会把诊断消息截到 1023 字节，本用例是防御性钳制守卫：
            // odbc_error_text 内部必须把 msg_len 钳到缓冲大小，否则其他驱动
            // 报告完整长度时会栈越界读。
            // enrich_error 附带的原始 SQL / 参数也只保留短预览：完整的长 SQL 不会
            // 原样出现在 what() 里，整条消息比它描述的 SQL 还短。
            REQUIRE(what.find("httplib_odbc_longerr_") != std::string::npos);
            REQUIRE(what.find(msg) == std::string::npos);
            REQUIRE(what.find("...") != std::string::npos); // SQL 预览被截断
            REQUIRE(what.size() < msg.size());
        },
        [&](std::exception_ptr e) { err = e; });
    ioc.run();
    rethrow_or_skip(err);
}

TEST_CASE("db(odbc): ping and close_statement lifecycle", "[db][odbc]")
{
    net::io_context ioc;
    std::exception_ptr err;
    net::co_spawn(
        ioc,
        [&]() -> net::awaitable<void>
        {
            auto sess
                = co_await db::session::connect(ioc.get_executor(), "odbc", odbc_test_config().to_connection_string());
            REQUIRE(co_await sess.ping());

            // 反复创建/销毁 prepared statement，触发 close_statement 资源释放路径。
            for (int i = 0; i < 10; ++i)
            {
                auto r = co_await sess.stmt("SELECT :a AS x").execute(db::bind("a", i));
                REQUIRE(*r[0].as_int64("x") == i);
            }
            // 销毁后连接仍可正常使用，且 prepared 语句可重建。
            REQUIRE(co_await sess.ping());
            auto r = co_await sess.stmt("SELECT :a AS x").execute(db::bind("a", 99));
            REQUIRE(*r[0].as_int64("x") == 99);
        },
        [&](std::exception_ptr e) { err = e; });
    ioc.run();
    rethrow_or_skip(err);
}
TEST_CASE("db(odbc): error paths", "[db][odbc]")
{
    net::io_context ioc;
    std::exception_ptr err;
    net::co_spawn(
        ioc,
        [&]() -> net::awaitable<void>
        {
            auto sess
                = co_await db::session::connect(ioc.get_executor(), "odbc", odbc_test_config().to_connection_string());
            co_await setup_database(sess);

            // 主键冲突 → SQL Server 原生错误 2627 → db_exception（含诊断文本）
            co_await sess.query("IF OBJECT_ID('httplib_odbc_pk', 'U') IS NOT NULL DROP TABLE httplib_odbc_pk");
            co_await sess.query("CREATE TABLE httplib_odbc_pk (id INT PRIMARY KEY, v INT NOT NULL)");
            co_await sess.query("INSERT INTO httplib_odbc_pk (id, v) VALUES (1, 10)");
            REQUIRE_THROWS_AS(co_await sess.query("INSERT INTO httplib_odbc_pk (id, v) VALUES (1, 20)"),
                              db::db_exception);

            // 类型转换失败 → SQL Server 原生错误 245 → db_exception
            co_await sess.query("IF OBJECT_ID('httplib_odbc_conv', 'U') IS NOT NULL DROP TABLE httplib_odbc_conv");
            co_await sess.query("CREATE TABLE httplib_odbc_conv (id INT IDENTITY(1,1) PRIMARY KEY, v INT NULL)");
            REQUIRE_THROWS_AS(co_await sess.query("INSERT INTO httplib_odbc_conv (v) VALUES (:v)",
                                                  db::bind("v", std::string("not_a_number"))),
                              db::db_exception);

            // 数值越界（超出 INT 范围）→ SQL Server 原生错误 220/2628 → db_exception
            co_await sess.query("IF OBJECT_ID('httplib_odbc_range', 'U') IS NOT NULL DROP TABLE httplib_odbc_range");
            co_await sess.query("CREATE TABLE httplib_odbc_range (id INT IDENTITY(1,1) PRIMARY KEY, v SMALLINT NULL)");
            REQUIRE_THROWS_AS(co_await sess.query("INSERT INTO httplib_odbc_range (v) VALUES (:v)",
                                                  db::bind("v", int64_t { 99999999 })),
                              db::db_exception);

            // 唯一约束冲突 → db_exception
            co_await sess.query("IF OBJECT_ID('httplib_odbc_uniq', 'U') IS NOT NULL DROP TABLE httplib_odbc_uniq");
            co_await sess.query(
                "CREATE TABLE httplib_odbc_uniq (id INT IDENTITY(1,1) PRIMARY KEY, v INT UNIQUE NOT NULL)");
            co_await sess.query("INSERT INTO httplib_odbc_uniq (v) VALUES (:v)", db::bind("v", 7));
            REQUIRE_THROWS_AS(co_await sess.query("INSERT INTO httplib_odbc_uniq (v) VALUES (:v)", db::bind("v", 7)),
                              db::db_exception);

            // 绑定位置/命名混用 → 通用层抛 runtime_error
            REQUIRE_THROWS_AS(co_await sess.stmt("SELECT :a AS x").bind(1).bind("a", 2).execute(), std::runtime_error);
            REQUIRE_THROWS_AS(co_await sess.stmt("SELECT :a AS x").bind("a", 2).bind(1).execute(), std::runtime_error);

            // 同名重复绑定 → 后者生效（不抛）
            auto dup = co_await sess.stmt("SELECT :v AS x").bind("v", 1).bind("v", 2).execute();
            REQUIRE(*dup[0].as_int64("x") == 2);

            // 位置绑定数量多于占位符 → db_exception（后端参数不匹配）
            REQUIRE_THROWS_AS(co_await sess.stmt("SELECT :a AS x").bind(1).bind(2).execute(), db::db_exception);

            // 事务内出错 → with_transaction 自动回滚，数据不落库
            REQUIRE_THROWS_AS(co_await sess.with_transaction(
                                  [&](db::session& s) -> net::awaitable<void>
                                  {
                                      co_await s.query("INSERT INTO httplib_odbc_i (v) VALUES (:v)", db::bind("v", 99));
                                      co_await s.query("INSERT INTO httplib_odbc_pk (id, v) VALUES (1, 99)");
                                  }),
                              db::db_exception);
            auto after = co_await sess.query("SELECT COUNT(*) AS c FROM httplib_odbc_i WHERE v = 99");
            REQUIRE(*after[0].as_int64("c") == 0);

            // NULL 读回：字符串/二进制 NULL 列 → as_string / as_blob 返回 nullopt
            // （NULL 绑定走 VARCHAR 类型，插不进 VARBINARY 列，故用 SQL 字面 NULL）
            co_await sess.query("INSERT INTO httplib_odbc_t (b, d) VALUES (NULL, NULL)");
            auto rn = co_await sess.query("SELECT TOP 1 b, d FROM httplib_odbc_t WHERE b IS NULL ORDER BY id DESC");
            REQUIRE(rn.row_count() == 1);
            REQUIRE(!rn[0].as_string("b").has_value());
            REQUIRE(!rn[0].as_blob("d").has_value());
        },
        [&](std::exception_ptr e) { err = e; });
    ioc.run();
    rethrow_or_skip(err);
}
TEST_CASE("db(odbc): lock timeout is classified and opt-in retryable", "[db][odbc][retry]")
{
    net::io_context ioc;
    std::exception_ptr err;
    net::co_spawn(
        ioc,
        [&]() -> net::awaitable<void>
        {
            auto a
                = co_await db::session::connect(ioc.get_executor(), "odbc", odbc_test_config().to_connection_string());
            co_await setup_database(a);
            co_await a.query("INSERT INTO httplib_odbc_i (v) VALUES (1)");

            auto b
                = co_await db::session::connect(ioc.get_executor(), "odbc", odbc_test_config().to_connection_string());
            co_await b.query("USE httplib_odbc_test");

            // A 持有该行的排他锁，B 的扫描会等锁；LOCK_TIMEOUT 100ms 后报 SQL Server 1222。
            co_await a.begin_transaction();
            co_await a.query("UPDATE httplib_odbc_i SET v = 2 WHERE v = 1");
            co_await b.query("SET LOCK_TIMEOUT 100");

            std::vector<db::retry_event> events;
            auto policy = db::retry_deadlock(2); // 只重试死锁：锁等待超时默认一次都不重试
            policy.initial_backoff = 0ms;
            policy.max_backoff = 0ms;
            policy.max_elapsed = std::chrono::steady_clock::duration::zero();
            policy.observer = [&](db::retry_event const& ev) { events.push_back(ev); };

            boost::system::error_code code;
            try
            {
                co_await b.query("UPDATE httplib_odbc_i SET v = v + 10 WHERE v = 1", policy);
            }
            catch (db::db_exception const& ex)
            {
                code = ex.code();
            }
            // 1222 → lock_timeout（不是 deadlock），死锁策略下不重试。
            REQUIRE(code == db::make_error_code(db::error::lock_timeout));
            REQUIRE(events.empty());

            // 显式打开锁超时重试后才会重跑；A 仍持锁，第二次同样超时后放弃。
            policy.retry_lock_timeout = true;
            try
            {
                co_await b.query("UPDATE httplib_odbc_i SET v = v + 10 WHERE v = 1", policy);
            }
            catch (db::db_exception const& ex)
            {
                code = ex.code();
            }
            REQUIRE(code == db::make_error_code(db::error::lock_timeout));
            REQUIRE(events.size() == 1);

            co_await a.rollback();
        },
        [&](std::exception_ptr e) { err = e; });
    ioc.run();
    rethrow_or_skip(err);
}

TEST_CASE("db(odbc): circular lock is reported as error::deadlock", "[db][odbc][retry]")
{
    net::io_context ioc;
    std::exception_ptr err;
    net::co_spawn(
        ioc,
        [&]() -> net::awaitable<void>
        {
            auto ex = ioc.get_executor();
            auto a = co_await db::session::connect(ex, "odbc", odbc_test_config().to_connection_string());
            co_await setup_database(a);
            auto b = co_await db::session::connect(ex, "odbc", odbc_test_config().to_connection_string());
            co_await b.query("USE httplib_odbc_test");

            co_await a.query("IF OBJECT_ID('httplib_odbc_dl', 'U') IS NOT NULL DROP TABLE httplib_odbc_dl");
            co_await a.query("CREATE TABLE httplib_odbc_dl (id INT PRIMARY KEY, v INT NOT NULL)");
            co_await a.query("INSERT INTO httplib_odbc_dl (id, v) VALUES (1, 0), (2, 0)");

            // 兜底：万一没构成环，8 秒后以 1222 失败，而不是等到默认的无限等待。
            // 必须明显大于 SQL Server 的死锁检测周期（约 5 秒），否则可能先撞上锁等待
            // 超时而看不到 1205，用例就退化成「两个都是 lock_timeout」。
            co_await a.query("SET LOCK_TIMEOUT 8000");
            co_await b.query("SET LOCK_TIMEOUT 8000");

            // 两个事务各自先锁住一行（SQL Server 用 WITH (UPDLOCK) 取并保持更新锁），
            // 再交叉更新对方持有的行 → 循环等待。
            co_await a.begin_transaction();
            co_await b.begin_transaction();
            co_await a.query("SELECT * FROM httplib_odbc_dl WITH (UPDLOCK, ROWLOCK) WHERE id = 1");
            co_await b.query("SELECT * FROM httplib_odbc_dl WITH (UPDLOCK, ROWLOCK) WHERE id = 2");

            std::atomic_bool done_a { false };
            std::atomic_bool done_b { false };
            boost::system::error_code code_a;
            boost::system::error_code code_b;
            std::exception_ptr unexpected_a;
            std::exception_ptr unexpected_b;

            // 必须并发发起两条 UPDATE：单协程顺序执行时第一条会一直等到锁超时。
            net::co_spawn(
                ex,
                [&]() -> net::awaitable<void>
                {
                    try
                    {
                        co_await a.query("UPDATE httplib_odbc_dl SET v = v + 1 WHERE id = 2");
                    }
                    catch (db::db_exception const& e)
                    {
                        code_a = e.code();
                    }
                    done_a.store(true);
                },
                [&](std::exception_ptr e)
                {
                    unexpected_a = e;
                    done_a.store(true);
                });
            net::co_spawn(
                ex,
                [&]() -> net::awaitable<void>
                {
                    try
                    {
                        co_await b.query("UPDATE httplib_odbc_dl SET v = v + 1 WHERE id = 1");
                    }
                    catch (db::db_exception const& e)
                    {
                        code_b = e.code();
                    }
                    done_b.store(true);
                },
                [&](std::exception_ptr e)
                {
                    unexpected_b = e;
                    done_b.store(true);
                });

            auto const deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
            while ((!done_a.load() || !done_b.load()) && std::chrono::steady_clock::now() < deadline)
            {
                net::steady_timer poll(ex);
                poll.expires_after(std::chrono::milliseconds(20));
                co_await poll.async_wait(net::use_awaitable);
            }
            REQUIRE(done_a.load());
            REQUIRE(done_b.load());
            REQUIRE(unexpected_a == nullptr);
            REQUIRE(unexpected_b == nullptr);

            // SQL Server 挑一方作为牺牲者回滚该事务（1205 → deadlock），另一方拿到锁继续。
            auto const deadlock = db::make_error_code(db::error::deadlock);
            CAPTURE(code_a.value(), code_b.value());
            REQUIRE((code_a == deadlock) != (code_b == deadlock));
            // 不应退化成锁等待超时：说明确实是死锁检测生效，而不是等到超时。
            REQUIRE(code_a != db::make_error_code(db::error::lock_timeout));
            REQUIRE(code_b != db::make_error_code(db::error::lock_timeout));

            // 清理：牺牲者的事务已被服务端回滚，ROLLBACK 可能是空操作。
            try
            {
                co_await a.rollback();
            }
            catch (...)
            {
            }
            try
            {
                co_await b.rollback();
            }
            catch (...)
            {
            }
            co_await a.query("IF OBJECT_ID('httplib_odbc_dl', 'U') IS NOT NULL DROP TABLE httplib_odbc_dl");
        },
        [&](std::exception_ptr e) { err = e; });
    ioc.run();
    rethrow_or_skip(err);
}

TEST_CASE("db(odbc): SQL Server MERGE / OUTPUT / row-lock hints / aliased DML", "[db][odbc]")
{
    net::io_context ioc;
    std::exception_ptr err;
    net::co_spawn(
        ioc,
        [&]() -> net::awaitable<void>
        {
            auto sess
                = co_await db::session::connect(ioc.get_executor(), "odbc", odbc_test_config().to_connection_string());
            co_await setup_database(sess);

            co_await sess.query("IF OBJECT_ID('httplib_odbc_dm', 'U') IS NOT NULL DROP TABLE httplib_odbc_dm");
            co_await sess.query(
                "CREATE TABLE httplib_odbc_dm (id INT PRIMARY KEY, n INT NULL, name VARCHAR(50) NULL)");
            co_await sess.query("IF OBJECT_ID('httplib_odbc_du', 'U') IS NOT NULL DROP TABLE httplib_odbc_du");
            co_await sess.query("CREATE TABLE httplib_odbc_du (id INT PRIMARY KEY, n INT NULL)");

            using row = std::tuple<int, int, std::string>;
            std::vector<row> initial { { 1, 11, "a" }, { 2, 22, "b" } };
            co_await sess.query(db::sql::insert_into("httplib_odbc_dm")
                                    .values(initial,
                                            db::identifier_parts{"id"},
                                            db::identifier_parts{"n"},
                                            db::identifier_parts{"name"}));

            // MERGE upsert: update existing row 1 and insert new row 3.
            std::vector<row> upsert_rows { { 1, 12, "a2" }, { 2, 22, "b" }, { 3, 33, "c" } };
            co_await sess.query(
                db::sql::insert_into("httplib_odbc_dm")
                    .values(upsert_rows,
                            db::identifier_parts{"id"},
                            db::identifier_parts{"n"},
                            db::identifier_parts{"name"})
                    .on_conflict_update({ db::identifier_parts{"id"} },
                                        { db::identifier_parts{"n"}, db::identifier_parts{"name"} }));
            auto merged = co_await sess.query("SELECT id, n, name FROM httplib_odbc_dm ORDER BY id");
            REQUIRE(merged.row_count() == 3);
            REQUIRE(*merged[0].as_int64("n") == 12);
            REQUIRE(*merged[0].as_string("name") == "a2");
            REQUIRE(*merged[2].as_int64("n") == 33);

            // MERGE ... OUTPUT inserted.* returns the updated / inserted row.
            std::vector<row> merge_ret { { 1, 13, "a3" } };
            auto merge_out = co_await sess.query(
                db::sql::insert_into("httplib_odbc_dm")
                    .values(merge_ret,
                            db::identifier_parts{"id"},
                            db::identifier_parts{"n"},
                            db::identifier_parts{"name"})
                    .on_conflict_update({ db::identifier_parts{"id"} },
                                        { db::identifier_parts{"n"}, db::identifier_parts{"name"} })
                    .returning({ db::identifier_parts{"id"}, db::identifier_parts{"n"} }));
            REQUIRE(merge_out.row_count() == 1);
            REQUIRE(*merge_out[0].as_int64("id") == 1);
            REQUIRE(*merge_out[0].as_int64("n") == 13);

            // OUTPUT: INSERT / UPDATE / DELETE 都返回受影响行的列。
            std::vector<row> r4 { { 4, 44, "d" } };
            auto inserted = co_await sess.query(
                db::sql::insert_into("httplib_odbc_dm")
                    .values(r4, db::identifier_parts{"id"}, db::identifier_parts{"n"}, db::identifier_parts{"name"})
                    .returning({ db::identifier_parts{"id"}, db::identifier_parts{"n"} }));
            REQUIRE(inserted.row_count() == 1);
            REQUIRE(*inserted[0].as_int64("id") == 4);
            REQUIRE(*inserted[0].as_int64("n") == 44);

            auto updated = co_await sess.query(
                db::sql::update("httplib_odbc_dm")
                    .set("n", 45)
                    .where(db::sql::eq(4, db::identifier_parts{"id"}))
                    .returning({ db::identifier_parts{"n"} }));
            REQUIRE(updated.row_count() == 1);
            REQUIRE(*updated[0].as_int64("n") == 45);

            auto deleted = co_await sess.query(
                db::sql::delete_from("httplib_odbc_dm")
                    .where(db::sql::eq(4, db::identifier_parts{"id"}))
                    .returning({ db::identifier_parts{"id"} }));
            REQUIRE(deleted.row_count() == 1);
            REQUIRE(*deleted[0].as_int64("id") == 4);

            // Row-lock table hints: FOR UPDATE / FOR SHARE + SKIP LOCKED / NOWAIT rejection.
            auto locked = co_await sess.query(db::sql::select()
                                                  .column(db::identifier_parts{"id"})
                                                  .from("httplib_odbc_dm")
                                                  .where(db::sql::eq(1, db::identifier_parts{"id"}))
                                                  .for_update());
            REQUIRE(locked.row_count() == 1);
            auto locked_share = co_await sess.query(db::sql::select()
                                                        .column(db::identifier_parts{"id"})
                                                        .from("httplib_odbc_dm")
                                                        .where(db::sql::eq(1, db::identifier_parts{"id"}))
                                                        .for_share());
            REQUIRE(locked_share.row_count() == 1);
            auto locked_skip = co_await sess.query(db::sql::select()
                                                       .column(db::identifier_parts{"id"})
                                                       .from("httplib_odbc_dm")
                                                       .where(db::sql::eq(1, db::identifier_parts{"id"}))
                                                       .for_update(false, true));
            REQUIRE(locked_skip.row_count() == 1);
            auto share_skip = db::sql::select()
                                  .column(db::identifier_parts{"id"})
                                  .from("httplib_odbc_dm")
                                  .for_share(false, true)
                                  .build();
            REQUIRE_THROWS_AS(sess.render(share_skip), std::invalid_argument);
            auto nowait = db::sql::select()
                              .column(db::identifier_parts{"id"})
                              .from("httplib_odbc_dm")
                              .for_update(true)
                              .build();
            REQUIRE_THROWS_AS(sess.render(nowait), std::invalid_argument);

            // Aliased UPDATE: UPDATE x SET ... FROM dm AS x WHERE x.id = 1.
            co_await sess.query(db::sql::update("httplib_odbc_dm", "x")
                                    .set("n", 1000)
                                    .where(db::sql::eq(1, db::identifier_parts{"x", "id"})));
            auto after_alias_upd = co_await sess.query("SELECT n FROM httplib_odbc_dm WHERE id = 1");
            REQUIRE(*after_alias_upd[0].as_int64("n") == 1000);

            // Multi-table UPDATE without alias: UPDATE dm SET n = u.n FROM dm, du AS u WHERE ...
            co_await sess.query("INSERT INTO httplib_odbc_du VALUES (1, 100), (2, 200)");
            co_await sess.query(
                db::sql::update("httplib_odbc_dm")
                    .set(db::sql::assign(db::identifier_parts{"n"},
                                         db::sql::col(db::identifier_parts{"u", "n"})))
                    .from("httplib_odbc_du", "u")
                    .where(db::sql::eq(db::sql::col(db::identifier_parts{"httplib_odbc_dm", "id"}),
                                       db::sql::col(db::identifier_parts{"u", "id"}))));
            auto after_multi_upd
                = co_await sess.query("SELECT id, n FROM httplib_odbc_dm WHERE id IN (1, 2) ORDER BY id");
            REQUIRE(*after_multi_upd[0].as_int64("n") == 100);
            REQUIRE(*after_multi_upd[1].as_int64("n") == 200);

            // Aliased DELETE with OUTPUT: DELETE x OUTPUT deleted.id FROM dm AS x WHERE ...
            co_await sess.query("INSERT INTO httplib_odbc_dm VALUES (5, 55, 'e')");
            auto alias_deleted = co_await sess.query(
                db::sql::delete_from("httplib_odbc_dm", "x")
                    .where(db::sql::eq(5, db::identifier_parts{"x", "id"}))
                    .returning({ db::identifier_parts{"id"} }));
            REQUIRE(alias_deleted.row_count() == 1);
            REQUIRE(*alias_deleted[0].as_int64("id") == 5);

            // Multi-table DELETE without alias: DELETE dm FROM dm, du AS u WHERE ...
            co_await sess.query("INSERT INTO httplib_odbc_dm VALUES (6, 66, 'f')");
            co_await sess.query("INSERT INTO httplib_odbc_du VALUES (6, 600)");
            co_await sess.query(
                db::sql::delete_from("httplib_odbc_dm")
                    .using_("httplib_odbc_du", "u")
                    .where(db::sql::eq(db::sql::col(db::identifier_parts{"httplib_odbc_dm", "id"}),
                                       db::sql::col(db::identifier_parts{"u", "id"})))
                    .where(db::sql::eq(6, db::identifier_parts{"httplib_odbc_dm", "id"})));
            auto remaining = co_await sess.query("SELECT id FROM httplib_odbc_dm ORDER BY id");
            REQUIRE(remaining.row_count() == 3);
            REQUIRE(*remaining[0].as_int64("id") == 1);
            REQUIRE(*remaining[1].as_int64("id") == 2);
            REQUIRE(*remaining[2].as_int64("id") == 3);

            // MERGE ... DO NOTHING: existing row is untouched, missing row is inserted.
            std::vector<row> do_nothing_rows { { 1, 999, "z" }, { 8, 88, "h" } };
            co_await sess.query(
                db::sql::insert_into("httplib_odbc_dm")
                    .values(do_nothing_rows,
                            db::identifier_parts{"id"},
                            db::identifier_parts{"n"},
                            db::identifier_parts{"name"})
                    .on_conflict_do_nothing({ db::identifier_parts{"id"} }));
            auto after_do_nothing = co_await sess.query("SELECT id, n, name FROM httplib_odbc_dm ORDER BY id");
            REQUIRE(after_do_nothing.row_count() == 4);
            REQUIRE(*after_do_nothing[0].as_int64("n") == 100);
            REQUIRE(*after_do_nothing[0].as_string("name") == "a3");
            REQUIRE(*after_do_nothing[3].as_int64("id") == 8);
            REQUIRE(*after_do_nothing[3].as_int64("n") == 88);
            REQUIRE(*after_do_nothing[3].as_string("name") == "h");

            co_await sess.query("IF OBJECT_ID('httplib_odbc_dm', 'U') IS NOT NULL DROP TABLE httplib_odbc_dm");
            co_await sess.query("IF OBJECT_ID('httplib_odbc_du', 'U') IS NOT NULL DROP TABLE httplib_odbc_du");
        },
        [&](std::exception_ptr e) { err = e; });
    ioc.run();
    rethrow_or_skip(err);
}
#else
#include <catch2/catch_test_macros.hpp>
TEST_CASE("db(odbc): skipped", "[db][odbc]") { SKIP("requires HTTPLIB_ENABLED_DATABASE_ODBC"); }
#endif // HTTPLIB_ENABLED_DATABASE_ODBC
