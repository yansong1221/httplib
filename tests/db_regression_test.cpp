#include "db/dialect/backend.hpp"
#include "db/backend/mysql/mysql_lex.hpp"
#include "db/backend/odbc/odbc_lex.hpp"
#include "db/dialect/registry.hpp"
#include "db/sql/render.hpp"
#include "db/sql/split.hpp"
#include "db/value/result_impl.hpp"
#include "httplib/db/error.hpp"
#include "httplib/db/options.hpp"
#include "httplib/db/runtime/pool.hpp"
#include "httplib/db/runtime/session.hpp"
#include "httplib/db/sql/bind.hpp"
#include "httplib/db/value/into.hpp"
#include "httplib/db/value/result.hpp"
#include "httplib/forward.hpp"
#include <atomic>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/system/errc.hpp>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace db = httplib::db;
namespace net = httplib::net;

namespace
{
    namespace detail = db::detail;

    // ---- 工具 ----

    /// 在单线程 io_context 上运行协程；协程抛出的异常重新抛到测试线程。
    template <typename Fn>
    void
    run_on_io_context(Fn&& fn)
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

    net::awaitable<void>
    co_sleep(net::any_io_executor ex, std::chrono::milliseconds ms)
    {
        net::steady_timer t(std::move(ex));
        t.expires_after(ms);
        co_await t.async_wait(net::use_awaitable);
    }

    net::awaitable<bool>
    co_wait_for(net::any_io_executor ex, std::chrono::milliseconds ms, std::function<bool()> pred)
    {
        auto const deadline = std::chrono::steady_clock::now() + ms;
        while (!pred())
        {
            if (std::chrono::steady_clock::now() >= deadline)
            {
                co_return false;
            }
            co_await co_sleep(ex, std::chrono::milliseconds(20));
        }
        co_return true;
    }

    // ---- 纯渲染测试用最小后端（同 sqlite_test.cpp 的 stub） ----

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

    /// 可配置词法规则的 stub（验证规则由后端提供）。
    struct rules_stub_backend : stub_backend
    {
        detail::sql_lex_rules rules;
        std::string ident_style = "standard";

        detail::sql_lex_rules
        lex_rules() const override
        {
            return rules;
        }

        std::string
        quote_identifier(std::string_view id) const override
        {
            char const open = ident_style == "mysql" ? '`' : ident_style == "odbc" ? '[' : '"';
            char const close = ident_style == "odbc" ? ']' : open;
            std::string out { open };
            for (char c : id)
            {
                if (c == close)
                {
                    out.push_back(close);
                }
                out.push_back(c);
            }
            out.push_back(close);
            return out;
        }
    };

    // ---- 连接池 / 会话测试用假后端 ----

    struct fake_ctrl
    {
        std::atomic_bool block_ping { false }; ///< ping 挂起（模拟慢健康检查）
        std::atomic_bool ping_ok { true };     ///< ping 返回值（false → 连接判死）
        std::atomic<int> connect_calls { 0 };
        std::atomic<int> prepare_calls { 0 };
        int fail_connect_at = -1; ///< 第几次 connect 抛异常；-1 = 从不
    };

    struct fake_backend : detail::backend
    {
        net::any_io_executor ex;
        std::shared_ptr<fake_ctrl> ctrl;

        fake_backend(net::any_io_executor e, std::shared_ptr<fake_ctrl> c) : ex(std::move(e)), ctrl(std::move(c)) {}

        net::awaitable<void>
        connect() override
        {
            if (ctrl->fail_connect_at > 0 && ++ctrl->connect_calls == ctrl->fail_connect_at)
            {
                throw db::db_exception(boost::system::error_code {}, "fake: connect failed");
            }
            co_return;
        }
        net::awaitable<bool>
        ping() override
        {
            while (ctrl->block_ping.load())
            {
                co_await co_sleep(ex, std::chrono::milliseconds(10));
            }
            co_return ctrl->ping_ok.load();
        }
        net::awaitable<db::result>
        execute(std::string_view) override
        {
            co_return db::result {};
        }
        net::awaitable<detail::statement_handle>
        prepare(std::string_view) override
        {
            ++ctrl->prepare_calls;
            co_return detail::statement_handle { std::make_shared<int>(0) };
        }
        net::awaitable<db::result>
        execute_statement(detail::statement_handle, std::vector<db::param> const&) override
        {
            co_return db::result {};
        }
        net::awaitable<void>
        close_statement(detail::statement_handle h) noexcept override
        {
            h.state.reset();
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

    bool
    register_fake(char const* name, std::shared_ptr<fake_ctrl> ctrl)
    {
        return detail::register_backend(
            name,
            [ctrl](net::any_io_executor ex, db::options const&) -> std::unique_ptr<detail::backend>
            { return std::make_unique<fake_backend>(std::move(ex), ctrl); });
    }
} // namespace

// ---- bug 4（中）：into(vector) 在空结果时不清空已有数据 ----

TEST_CASE("db: into(vector) is cleared on empty result", "[db][regression]")
{
    // 修复前：row_count()==0 时 apply_extractors 提前 return，不清空已有 vector。
    std::vector<int64_t> ids { 1, 2, 3 };
    db::result empty = db::detail::make_result({});
    db::detail::apply_extractors(empty, db::into(ids));
    REQUIRE(ids.empty());

    // sanity：非空结果先 clear 再填充。
    db::result one = db::detail::make_result({
        db::detail::resultset { { { db::field { static_cast<int64_t>(9) } } }, { "v" }, { db::column_type::int64 } }
    });
    std::vector<int64_t> vals { 1 };
    db::detail::apply_extractors(one, db::into(vals));
    REQUIRE(vals == std::vector<int64_t> { 9 });
}

// ---- 增强：列名只在 resolve 阶段解析一次，空结果也能报出拼错的列名 ----

TEST_CASE("db: into resolves a named column once at resolve stage", "[db][regression]")
{
    // 两列同类型，以便用列名 / 下标 / 位置三种寻址各取一列，互不干扰。
    db::result two = db::detail::make_result({ db::detail::resultset {
        { { db::field { static_cast<int64_t>(10) }, db::field { static_cast<int64_t>(20) } } },
        { "a", "b" },
        { db::column_type::int64, db::column_type::int64 } } });

    std::optional<int64_t> by_index;
    std::optional<int64_t> by_name;
    std::optional<int64_t> by_seq;
    auto named = db::into(by_name, "b");
    db::detail::apply_extractors(two, db::into(by_index, 1), named, db::into(by_seq));

    REQUIRE(by_index == 20);
    REQUIRE(by_name == 20);
    REQUIRE(by_seq == 10); // 位置式独立计数：第一个 sequential 取第 0 列
    // 列名在 resolve 阶段解析成列号；修复前 named 版绕过 resolve，每行都按名字再查一次。
    REQUIRE(named.col == 1);

    // 空结果 + 不存在的列名：resolve 阶段即报 column_not_found。
    // 修复前逐行查名，没有行就静默通过，拼错的列名发现不了。
    std::optional<int64_t> untouched = 7;
    db::result empty = db::detail::make_result({});
    try
    {
        db::detail::apply_extractors(empty, db::into(untouched, "nope"));
        FAIL("expected column_not_found for a misspelled column on an empty result");
    }
    catch (db::db_exception const& e)
    {
        CHECK(e.code() == db::make_error_code(db::error::column_not_found));
    }
    CHECK(untouched == 7); // 报错发生在写入之前
}

// ---- 成员指针映射：row::to / into(vector, ...) ----

namespace
{
    struct mapped_panel
    {
        int64_t id = 0;
        std::string name;
        std::optional<int64_t> score;
        int64_t level = 7; // 非 optional 的「默认值」样本：NULL 时不应被覆盖。
        std::string tag;   // 列名与成员名不同：靠显式列名映射。
    };

    db::result
    make_mapped_rows()
    {
        using ct = db::column_type;

        db::detail::resultset set;
        set.names = { "id", "name", "score", "level", "tag_name" };
        set.types = { ct::int64, ct::string, ct::int64, ct::int64, ct::string };
        std::vector<db::field> row0 { db::field { int64_t { 1 } },
                                      db::field { std::string("alpha") },
                                      db::field { int64_t { 10 } },
                                      db::field { int64_t { 3 } },
                                      db::field { std::string("t1") } };
        std::vector<db::field> row1(5); // 除 id 外全 NULL
        row1[0] = db::field { int64_t { 2 } };
        set.rows = { std::move(row0), std::move(row1) };
        return db::detail::make_result({ std::move(set) });
    }
} // namespace

TEST_CASE("db: member mapping reads a DTO with NULL tolerance", "[db][regression]")
{
    auto rows = make_mapped_rows();

    // 列名一律显式给出（不做成员名推导）。
    auto const m = db::map_columns(db::map_column<&mapped_panel::id>("id"),
                                   db::map_column<&mapped_panel::name>("name"),
                                   db::map_column<&mapped_panel::score>("score"),
                                   db::map_column<&mapped_panel::level>("level"),
                                   db::map_column<&mapped_panel::tag>("tag_name"));

    // 单行：optional 成员 NULL → nullopt；普通成员 NULL → 保留默认值。
    auto a = rows[0].to<mapped_panel>(m);
    REQUIRE(a.id == 1);
    REQUIRE(a.name == "alpha");
    REQUIRE(a.score == 10);
    REQUIRE(a.level == 3);
    REQUIRE(a.tag == "t1");

    auto b = rows[1].to<mapped_panel>(m);
    REQUIRE(b.id == 2);
    REQUIRE(b.name.empty());
    REQUIRE_FALSE(b.score.has_value());
    REQUIRE(b.level == 7);
    REQUIRE(b.tag.empty());

    // 整批：含 NULL 不抛异常，且先清空已有元素。
    std::vector<mapped_panel> panels(3);
    db::detail::apply_extractors(rows, db::into(panels, m));
    REQUIRE(panels.size() == 2);
    REQUIRE(panels[0].name == "alpha");
    REQUIRE(panels[1].level == 7);

    // 零行但列元数据齐全：清空输出，不因没有行而残留上一批结果。
    db::detail::resultset empty_set;
    empty_set.names = { "id", "name", "score", "level", "tag_name" };
    empty_set.types = { db::column_type::int64,
                        db::column_type::string,
                        db::column_type::int64,
                        db::column_type::int64,
                        db::column_type::string };
    db::result empty = db::detail::make_result({ std::move(empty_set) });
    db::detail::apply_extractors(empty, db::into(panels, m));
    REQUIRE(panels.empty());

    // 拼错的列名：resolve 阶段即报 column_not_found（零行时也不静默通过）。
    try
    {
        db::detail::apply_extractors(empty, db::into(panels, db::map_columns(db::map_column<&mapped_panel::id>("nope"))));
        FAIL("expected column_not_found for a misspelled mapped column");
    }
    catch (db::db_exception const& e)
    {
        CHECK(e.code() == db::make_error_code(db::error::column_not_found));
    }
}

// ---- bug 6（低）：to_connection_string 未对含换行的值加引号，round-trip 截断 ----

TEST_CASE("db: to_connection_string quotes newline values", "[db][regression]")
{
    db::options o;
    o.set("note", "line1\nline2");
    auto s = o.to_connection_string();

    // 修复前：换行不在引用判定集合里，序列化不带引号，解析时在换行处截断。
    REQUIRE(s.find('"') != std::string::npos);
    auto parsed = db::options::parse(s);
    REQUIRE(parsed.get_or("note") == "line1\nline2");
}

TEST_CASE("db: options copy/move value semantics survive pimpl", "[db][regression]")
{
    db::options original;
    original.set("host", "127.0.0.1");

    db::options copy(original);
    REQUIRE(copy.get_or("host") == "127.0.0.1");
    copy.set("host", "db.local");
    REQUIRE(original.get_or("host") == "127.0.0.1");
    REQUIRE(copy.get_or("host") == "db.local");

    db::options assigned;
    assigned = original;
    REQUIRE(assigned.get_or("host") == "127.0.0.1");

    db::options moved(std::move(original));
    REQUIRE(moved.get_or("host") == "127.0.0.1");
    REQUIRE_FALSE(original.has("host"));
    REQUIRE(original.to_connection_string().empty());

    // 移动后的对象仍可复用。
    original.set("port", "3306");
    REQUIRE(original.get_or("port") == "3306");
}

TEST_CASE("db: result moved-from stays usable as empty result", "[db][regression]")
{
    using ct = db::column_type;
    db::result r = db::detail::make_result({
        db::detail::resultset { { { db::field { int64_t { 1 } } } }, { "v" }, { ct::int64 } }
    });
    REQUIRE(r.row_count() == 1);

    db::result moved(std::move(r));
    REQUIRE(moved.row_count() == 1);
    REQUIRE(r.empty());
    REQUIRE(r.resultset_count() == 0);
    REQUIRE(r.row_count() == 0);
    REQUIRE_FALSE(r.next_resultset());
    REQUIRE_THROWS_AS(r[0].as_int64(0), std::out_of_range);

    // 移动后的对象可重新接收结果。
    r = db::detail::make_result({
        db::detail::resultset { { { db::field { int64_t { 2 } } } }, { "v" }, { ct::int64 } }
    });
    REQUIRE(r[0].as_int64(0) == 2);
}

// ---- bug 3（高）：连接创建失败时未唤醒其他等待者，后者睡到超时 ----

TEST_CASE("db: pool wakes waiters when connection creation fails", "[db][regression]")
{
    auto ctrl = std::make_shared<fake_ctrl>();
    ctrl->fail_connect_at = 3; // 第 1、2 次成功（h1/h2），第 3 次失败（被唤醒的 c3）

    constexpr char const* backend_name = "fake_wake_waiter";
    REQUIRE(register_fake(backend_name, ctrl));

    run_on_io_context(
        [ctrl, backend_name](net::any_io_executor ex) -> net::awaitable<void>
        {
            db::pool_params cfg;
            cfg.min_connections = 0;
            cfg.max_connections = 2;
            cfg.idle_check_interval = std::chrono::seconds(10);  // 维护协程不干扰本用例
            cfg.health_check_interval = std::chrono::seconds(0); // 禁用健康检查
            cfg.idle_timeout = std::chrono::seconds(0);

            db::connection_pool pool = db::make_pool(ex, backend_name, "", cfg);

            auto h1 = co_await pool.async_acquire();
            auto h2 = co_await pool.async_acquire(); // 池满：active=2

            struct waiter_result
            {
                bool completed = false;
                bool success = false;
            };
            auto r3 = std::make_shared<waiter_result>();
            auto r4 = std::make_shared<waiter_result>();
            net::co_spawn(
                ex,
                [&pool, r3]() -> net::awaitable<void>
                {
                    try
                    {
                        auto h = co_await pool.async_acquire(std::chrono::milliseconds(800));
                        (void)h;
                        r3->success = true;
                    }
                    catch (...)
                    {
                    }
                    r3->completed = true;
                },
                [](std::exception_ptr) {});
            net::co_spawn(
                ex,
                [&pool, r4]() -> net::awaitable<void>
                {
                    try
                    {
                        auto h = co_await pool.async_acquire(std::chrono::milliseconds(800));
                        (void)h;
                        r4->success = true;
                    }
                    catch (...)
                    {
                    }
                    r4->completed = true;
                },
                [](std::exception_ptr) {});

            // 让两个等待者都注册进 waiters_。
            co_await co_sleep(ex, std::chrono::milliseconds(150));

            // 令 h1 连接失效并释放 → 唤醒一个等待者（c3）→ c3 新建连接失败。
            ctrl->ping_ok = false;
            co_await h1->ping(); // live = false
            h1.release();

            bool done
                = co_await co_wait_for(ex, std::chrono::seconds(3), [&] { return r3->completed && r4->completed; });
            REQUIRE(done);

            // 修复前：c3 失败时没有唤醒其他等待者，c4 一直睡到 800ms 超时（acquire 抛）。
            REQUIRE_FALSE(r3->success);
            REQUIRE(r4->success);

            pool.stop();
        });
}

// ---- bug 2（高）：健康检查期间待 ping 连接不占槽位，池可短暂超过 max_connections，total_count 少报 ----
// 修复：验证中的连接计入容量（validating_）。验证窗口内池满时借出方必须等待（或超时），
// 不得超建连接；total_count 全程如实反映物理连接数。

TEST_CASE("db: pool stays within max_connections during health checks", "[db][regression]")
{
    auto ctrl = std::make_shared<fake_ctrl>();
    constexpr char const* backend_name = "fake_health_check";
    REQUIRE(register_fake(backend_name, ctrl));

    run_on_io_context(
        [ctrl, backend_name](net::any_io_executor ex) -> net::awaitable<void>
        {
            db::pool_params cfg;
            cfg.min_connections = 2;
            cfg.max_connections = 2;
            cfg.idle_check_interval = std::chrono::seconds(1);
            cfg.health_check_interval = std::chrono::seconds(10); // 首次拉取后长时间不重拉，保证断言稳定
            cfg.idle_timeout = std::chrono::seconds(0);

            db::connection_pool pool = db::make_pool(ex, backend_name, "", cfg);

            // 1) 预建 min 条连接。
            bool pre = co_await co_wait_for(ex, std::chrono::seconds(3), [&] { return pool.total_count() == 2; });
            REQUIRE(pre);
            REQUIRE(pool.idle_count() == 2);

            // 2) 阻塞 ping → 维护协程把空闲连接全部拉去健康检查。
            //    修复后：被验证的连接经 validating_ 占容量，total 保持 2（修复前少报为 0）。
            ctrl->block_ping = true;
            bool pulled = co_await co_wait_for(ex, std::chrono::seconds(3), [&] { return pool.idle_count() == 0; });
            REQUIRE(pulled);
            REQUIRE(pool.total_count() == 2);

            // 3) 借出：池已满（2 条在验证）→ 必须等待；修复前此处会超建第 3 条。
            std::optional<db::connection_pool::session_handle> bg;
            std::atomic_bool bg_done = false;
            net::co_spawn(
                ex,
                [&]() -> net::awaitable<void>
                {
                    try
                    {
                        bg.emplace(co_await pool.async_acquire(std::chrono::milliseconds(500)));
                    }
                    catch (...)
                    {
                    }
                    bg_done.store(true);
                },
                [](std::exception_ptr) {});
            bool acq = co_await co_wait_for(ex, std::chrono::seconds(3), [&] { return bg_done.load(); });
            REQUIRE(acq);
            REQUIRE_FALSE(bg.has_value());    // 等待 500ms 超时，未超建
            REQUIRE(pool.total_count() == 2); // 物理连接仍只有 2 条

            // 4) 放开 ping → 健康检查完成、连接回填，随后借出正常。
            ctrl->block_ping = false;
            bool back = co_await co_wait_for(ex, std::chrono::seconds(3), [&] { return pool.idle_count() == 2; });
            REQUIRE(back);
            auto bg2 = co_await pool.async_acquire(std::chrono::seconds(3));
            CHECK(pool.total_count() == 2);
            bg2.release();
            REQUIRE(pool.total_count() <= cfg.max_connections);

            pool.stop();
        });
}

// ---- 增强：健康检查剔除死连接释放槽位时必须唤醒等待者（修复前等待者睡到超时）----

TEST_CASE("db: pool wakes waiter when health check discards a connection", "[db][regression]")
{
    auto ctrl = std::make_shared<fake_ctrl>();
    constexpr char const* backend_name = "fake_discard_wake";
    REQUIRE(register_fake(backend_name, ctrl));

    run_on_io_context(
        [ctrl, backend_name](net::any_io_executor ex) -> net::awaitable<void>
        {
            db::pool_params cfg;
            cfg.min_connections = 0;
            cfg.max_connections = 1;
            cfg.idle_check_interval = std::chrono::milliseconds(50);
            cfg.health_check_interval = std::chrono::seconds(300); // 首 tick 靠 since_ping=∞ 触发，之后测试期内不再拉
            cfg.idle_timeout = std::chrono::seconds(0);

            db::connection_pool pool = db::make_pool(ex, backend_name, "", cfg);

            // 1) 借出再归还，得到一条空闲连接。
            {
                auto h = co_await pool.async_acquire();
            }
            REQUIRE(pool.total_count() == 1);
            REQUIRE(pool.idle_count() == 1);

            // 2) 阻塞 ping → 维护协程把该连接拉去健康检查（占容量 → 池视为满）。
            ctrl->block_ping = true;
            bool pulled = co_await co_wait_for(ex, std::chrono::seconds(3), [&] { return pool.idle_count() == 0; });
            REQUIRE(pulled);
            REQUIRE(pool.total_count() == 1);

            // 3) 此时借出必须等待，不得超建（修复前会误判池空而直接新建）。
            struct waiter_result
            {
                bool completed = false;
                bool success = false;
                std::chrono::milliseconds elapsed { 0 };
            };
            auto r = std::make_shared<waiter_result>();
            auto start = std::chrono::steady_clock::now();
            net::co_spawn(
                ex,
                [r, start, &pool]() -> net::awaitable<void>
                {
                    try
                    {
                        auto h = co_await pool.async_acquire(std::chrono::milliseconds(2000));
                        (void)h;
                        r->success = true;
                    }
                    catch (...)
                    {
                    }
                    r->elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now()
                                                                                       - start);
                    r->completed = true;
                },
                [](std::exception_ptr) {});

            // 让等待者进入队列；池满状态下它应仍在等待。
            co_await co_sleep(ex, std::chrono::milliseconds(100));
            REQUIRE_FALSE(r->completed);

            // 4) 放开 ping 且判死 → 连接被剔除、槽位释放，应立刻唤醒等待者。
            ctrl->ping_ok = false;
            ctrl->block_ping = false;

            bool done = co_await co_wait_for(ex, std::chrono::seconds(3), [&] { return r->completed; });
            REQUIRE(done);
            REQUIRE(r->success);                                   // 被唤醒后新建连接借出成功
            REQUIRE(r->elapsed < std::chrono::milliseconds(1500)); // 靠剔除唤醒，而非睡满 2s 超时
            REQUIRE(pool.total_count() == 1);                      // 池中只剩新连接

            pool.stop();
        });
}

// ---- 增强：acquire 失败按 db_exception::code 分类（acquire_timeout / operation_canceled）----

TEST_CASE("db: pool acquire errors are typed db_exceptions", "[db][regression]")
{
    auto ctrl = std::make_shared<fake_ctrl>();
    constexpr char const* backend_name = "fake_pool_errors";
    REQUIRE(register_fake(backend_name, ctrl));

    run_on_io_context(
        [ctrl, backend_name](net::any_io_executor ex) -> net::awaitable<void>
        {
            db::pool_params cfg;
            cfg.min_connections = 0;
            cfg.max_connections = 1;
            cfg.idle_check_interval = std::chrono::seconds(10);
            cfg.health_check_interval = std::chrono::seconds(0);
            cfg.idle_timeout = std::chrono::seconds(0);

            db::connection_pool pool = db::make_pool(ex, backend_name, "", cfg);

            // 池满 + 等待超时 → acquire_timeout。
            {
                auto h1 = co_await pool.async_acquire();
                try
                {
                    auto h = co_await pool.async_acquire(std::chrono::milliseconds(100));
                    (void)h;
                    FAIL("expected timeout");
                }
                catch (db::db_exception const& e)
                {
                    CHECK(e.code() == db::make_error_code(db::error::acquire_timeout));
                }
                h1.release();
            }

            // fail fast（wait_timeout=0）→ 同样 acquire_timeout。
            {
                auto h2 = co_await pool.async_acquire();
                try
                {
                    auto h = co_await pool.async_acquire(std::chrono::steady_clock::duration::zero());
                    (void)h;
                    FAIL("expected fail-fast timeout");
                }
                catch (db::db_exception const& e)
                {
                    CHECK(e.code() == db::make_error_code(db::error::acquire_timeout));
                }
                h2.release();
            }

            // 已停止 → pool_closed。
            pool.stop();
            try
            {
                auto h = co_await pool.async_acquire(std::chrono::milliseconds(50));
                (void)h;
                FAIL("expected pool_closed");
            }
            catch (db::db_exception const& e)
            {
                CHECK(e.code() == db::make_error_code(db::error::pool_closed));
            }
        });
}

TEST_CASE("db: pool reports connection_failed when factory returns empty session", "[db][regression]")
{
    run_on_io_context(
        [](net::any_io_executor ex) -> net::awaitable<void>
        {
            db::pool_params cfg;
            cfg.min_connections = 0;
            cfg.max_connections = 1;
            cfg.idle_check_interval = std::chrono::seconds(10);
            cfg.health_check_interval = std::chrono::seconds(0);
            cfg.idle_timeout = std::chrono::seconds(0);

            db::connection_pool pool(ex,
                                     cfg,
                                     [](net::any_io_executor) -> net::awaitable<std::unique_ptr<db::session>>
                                     { co_return nullptr; });

            try
            {
                auto h = co_await pool.async_acquire();
                (void)h;
                FAIL("expected connection_failed");
            }
            catch (db::db_exception const& e)
            {
                CHECK(e.code() == db::make_error_code(db::error::connection_failed));
            }
        });
}

// ---- bug 5（中）：max_cached_statements 传负值被 cast 成 SIZE_MAX，语句缓存无上限 ----

TEST_CASE("db: negative max_cached_statements disables statement cache", "[db][regression]")
{
    auto ctrl = std::make_shared<fake_ctrl>();
    constexpr char const* backend_name = "fake_neg_cache";
    REQUIRE(register_fake(backend_name, ctrl));

    run_on_io_context(
        [ctrl, backend_name](net::any_io_executor ex) -> net::awaitable<void>
        {
            auto sess = co_await db::session::connect(ex, backend_name, "max_cached_statements=-1");
            co_await sess.stmt("SELECT :a AS x").bind(1).execute();
            co_await sess.stmt("SELECT :a AS x").bind(2).execute();

            // 修复前：-1 → SIZE_MAX，第二条语句复用缓存句柄，prepare 只调一次。
            REQUIRE(ctrl->prepare_calls.load() == 2);
        });
}

// ---- 异常统一：渲染/访问层错误统一抛 db_exception（此前部分为 std::runtime_error，绕过 session 错误管道） ----

TEST_CASE("db: render errors are typed db_exception", "[db][regression]")
{
    stub_backend def;

    // SQL 有 :a 占位符但未提供任何绑定 → 未绑定命名参数
    REQUIRE_THROWS_AS(detail::render_query("SELECT :a AS x", {}, def), db::db_exception);

    // 位置绑定与命名绑定混用 → 禁止
    REQUIRE_THROWS_AS(detail::render_query("SELECT :a AS x", { db::bind(1), db::bind("a", 2) }, def), db::db_exception);
}

TEST_CASE("db: enriched error keeps only a short SQL / parameter preview", "[db][regression]")
{
    // 预览固定保留前 256 个字符，超长时截断并补省略号。
    std::string const long_text(512, 'x');
    REQUIRE(detail::preview_text(long_text) == std::string(256, 'x') + "...");

    db::db_exception const base(boost::system::error_code {}, "backend failed");
    auto ex = detail::enrich_error(base, long_text, {}, {});
    REQUIRE(ex.code() == base.code());
    // 完整 SQL 不会原样出现在消息里。
    REQUIRE(std::string(ex.what()).find(long_text) == std::string::npos);
    REQUIRE(std::string(ex.what()).find("...") != std::string::npos);

    // 参数（大文本 / BLOB）同样截断：完整参数不会原样出现在消息里。
    std::string const long_param(512, 'b');
    auto ex2 = detail::enrich_error(base, "SELECT 1", { "p" }, { db::param { db::text(long_param) } });
    REQUIRE(std::string(ex2.what()).find(long_param) == std::string::npos);
}

TEST_CASE("db: row/result access errors are typed db_exception, bounds keep std::out_of_range", "[db][regression]")
{
    db::result r = db::detail::make_result({
        db::detail::resultset { { { db::field { std::string("hello") } } }, { "v" }, { db::column_type::string } }
    });

    // 类型不匹配 → db_exception（此前为 std::runtime_error）
    REQUIRE_THROWS_AS(r[0].as_int64(0), db::db_exception);
    REQUIRE_THROWS_AS(r[0].as_blob(0), db::db_exception);

    // field{std::string} 走 text 拥有型构造（非借用无锚点），值可读且不悬垂
    REQUIRE(r[0].as_string(0) == "hello");

    // 列名不存在 → db_exception（此前为 std::runtime_error）
    REQUIRE_THROWS_AS(r.column_index("nope"), db::db_exception);

    // 下标越界 → 保留标准容器语义 std::out_of_range
    REQUIRE_THROWS_AS(r[1].as_int64(0), std::out_of_range);
    REQUIRE_THROWS_AS(r[0].as_int64(999), std::out_of_range);
}

// ---- 多语句：参数化语句统一在 session 层拒绝（此前仅 SQLite 后端检测，ODBC 有静默截断风险） ----

TEST_CASE("db: split_statements splits on statement-level semicolons", "[db][regression]")
{
    using detail::split_statements;

    // 单语句（无分号）
    {
        auto v = split_statements("SELECT 1");
        REQUIRE(v.size() == 1);
        REQUIRE(v[0] == "SELECT 1");
    }
    // 末尾分号不产生空语句
    {
        auto v = split_statements("SELECT 1;");
        REQUIRE(v.size() == 1);
        REQUIRE(v[0] == "SELECT 1");
    }
    // 多语句按顺序拆分
    {
        auto v = split_statements("SELECT 1; SELECT 2; SELECT 3");
        REQUIRE(v.size() == 3);
        REQUIRE(v[0] == "SELECT 1");
        REQUIRE(v[1] == "SELECT 2");
        REQUIRE(v[2] == "SELECT 3");
    }
    // 字符串内的分号不拆
    {
        auto v = split_statements("SELECT 'a;b' AS x");
        REQUIRE(v.size() == 1);
        REQUIRE(v[0] == "SELECT 'a;b' AS x");
    }
    // 双引号引用内的分号不拆
    {
        auto v = split_statements("SELECT \"a;b\" AS x");
        REQUIRE(v.size() == 1);
        REQUIRE(v[0] == "SELECT \"a;b\" AS x");
    }
    // 反引号引用（MySQL 标识符）内的分号不拆
    {
        auto v = split_statements("SELECT `a;b` FROM t");
        REQUIRE(v.size() == 1);
        REQUIRE(v[0] == "SELECT `a;b` FROM t");
    }
    // 引号内转义的双引号（'' 表示单引号字面量）
    {
        auto v = split_statements("SELECT 'it''s;fine'");
        REQUIRE(v.size() == 1);
    }
    // 行注释内的分号不拆
    {
        auto v = split_statements("SELECT 1 -- ; still comment\n; SELECT 2");
        REQUIRE(v.size() == 2);
        REQUIRE(v[0] == "SELECT 1 -- ; still comment");
        REQUIRE(v[1] == "SELECT 2");
    }
    // 块注释内的分号不拆
    {
        auto v = split_statements("SELECT 1 /* ; ; */ ; SELECT 2");
        REQUIRE(v.size() == 2);
    }
    // 空语句（连续/首尾分号）跳过
    {
        auto v = split_statements(";; SELECT 1 ;;");
        REQUIRE(v.size() == 1);
        REQUIRE(v[0] == "SELECT 1");
    }
    // 只有注释的段不是语句：末尾 `; -- done` / `; /* done */` 不算多语句
    {
        auto v = split_statements("SELECT 1; -- done\n");
        REQUIRE(v.size() == 1);
        REQUIRE(v[0] == "SELECT 1");
    }
    {
        auto v = split_statements("SELECT 1; /* done */");
        REQUIRE(v.size() == 1);
        REQUIRE(v[0] == "SELECT 1");
    }
    {
        auto v = split_statements("-- header\nSELECT 1; /* mid */ SELECT 2");
        REQUIRE(v.size() == 2);
        REQUIRE(v[0] == "-- header\nSELECT 1");
        REQUIRE(v[1] == "/* mid */ SELECT 2");
    }
}

TEST_CASE("db: double colon is not a placeholder", "[db][regression]")
{
    stub_backend def;

    // SQL Server 静态方法 / 类型限定符：`geography::Point` 不能被当成占位符。
    auto r = detail::render_query("SELECT geography::Point(1, 2, 0) AS p", {}, def);
    REQUIRE(r.sql == "SELECT geography::Point(1, 2, 0) AS p");
    REQUIRE(r.params.empty());

    // `::` 之后的单个 `:x` 仍然是占位符。
    auto r2 = detail::render_query("SELECT geography::Point(:x, 2, 0) AS p", { db::bind("x", 1) }, def);
    REQUIRE(r2.sql == "SELECT geography::Point(?, 2, 0) AS p");
    REQUIRE(r2.names.size() == 1);
    REQUIRE(r2.names[0] == "x");
}

TEST_CASE("db: lex rules come from the backend", "[db][regression]")
{
    auto const mysql = detail::mysql_lex_rules();

    stub_backend standard;
    rules_stub_backend mysql_db;
    mysql_db.rules = mysql;

    // `#` 只在 MySQL 里是行注释；标准 SQL 下 `#temp` 是标识符。
    auto sql = std::string_view("SELECT 1 # ; SELECT 2\n; SELECT 3");
    REQUIRE(detail::split_statements(sql, mysql).size() == 2);
    REQUIRE(detail::split_statements(sql).size() == 3);

    // `--` 后无空白：MySQL 视为减号，标准 SQL 视为注释（注释内的分号不分句）。
    REQUIRE(detail::split_statements("SELECT 1--x ; SELECT 2", mysql).size() == 2);
    REQUIRE(detail::split_statements("SELECT 1--x ; SELECT 2").size() == 1);

    // 注释里的 `:name` 按后端规则决定是否解析。
    auto r1 = detail::render_query("SELECT * FROM #temp WHERE id = :id", { db::bind("id", 1) }, standard);
    REQUIRE(r1.sql == "SELECT * FROM #temp WHERE id = ?");
    REQUIRE(r1.names.size() == 1);

    auto r2 = detail::render_query("SELECT :a # :b\n", { db::bind("a", 1) }, mysql_db);
    REQUIRE(r2.sql == "SELECT ? # :b\n");
    REQUIRE(r2.names.size() == 1);

    // `--` 后可跟任意空白/控制字符：`--\t` 在 MySQL 下也是注释，`:b` 不解析。
    auto r3 = detail::render_query("SELECT :a --\t:b", { db::bind("a", 1) }, mysql_db);
    REQUIRE(r3.sql == "SELECT ? --\t:b");
    REQUIRE(r3.names.size() == 1);

    // 非空白表的控制字符也满足 MySQL 规则（`--\x01`），不是手工枚举能覆盖的。
    auto r4 = detail::render_query("SELECT :a --\x01:b", { db::bind("a", 1) }, mysql_db);
    REQUIRE(r4.sql == "SELECT ? --\x01:b");
    REQUIRE(r4.names.size() == 1);

    // MySQL 行注释在 `\r` 处结束，之后的 `:b` 回到普通文本并被解析。
    auto r5 = detail::render_query("SELECT :a --\r:b", { db::bind("a", 1), db::bind("b", 2) }, mysql_db);
    REQUIRE(r5.sql == "SELECT ? --\r?");
    REQUIRE(r5.names.size() == 2);

    // 反引号标识符里反斜杠不是转义，闭合后的 `:b` 仍是占位符。
    auto r6 = detail::render_query(R"(SELECT `a\`, :b)", { db::bind("b", 3) }, mysql_db);
    REQUIRE(r6.sql == R"(SELECT `a\`, ?)");
    REQUIRE(r6.names.size() == 1);

    // MySQL 字符串：`''` 双写与 `\'` 反斜杠转义都让 `:b` 留在字面量内。
    auto r7 = detail::render_query("SELECT 'it''s:name' AS x", {}, mysql_db);
    REQUIRE(r7.sql == "SELECT 'it''s:name' AS x");
    REQUIRE(r7.params.empty());

    auto r8 = detail::render_query(R"(SELECT 'a\' :b' AS x)", {}, mysql_db);
    REQUIRE(r8.sql == R"(SELECT 'a\' :b' AS x)");
    REQUIRE(r8.params.empty());

    // `--` 在文本末尾没有后续空白/控制字符，MySQL 按减号处理，不是注释。
    auto r9 = detail::render_query("SELECT :a --", { db::bind("a", 4) }, mysql_db);
    REQUIRE(r9.sql == "SELECT ? --");
    REQUIRE(r9.names.size() == 1);

    // 分句与占位符扫描共用同一套 MySQL 词法规则。
    REQUIRE(detail::split_statements("SELECT 1 --\x01 comment\n; SELECT 2", mysql).size() == 2);
}

TEST_CASE("db: lex rules accept capturing callables", "[db][regression]")
{
    std::string const marker = "//";
    detail::sql_lex_rules rules;
    rules.is_line_comment = [marker](std::string_view sql, size_t i) { return sql.substr(i).starts_with(marker); };

    auto v = detail::split_statements("SELECT 1 // ;\n; SELECT 2", rules);
    REQUIRE(v.size() == 2);
    REQUIRE(v[0] == "SELECT 1 // ;");
    REQUIRE(v[1] == "SELECT 2");
}

TEST_CASE("db: fragment identifiers are quoted per backend", "[db][regression]")
{
    // `{name}` 是命名标识符占位，`:name` 是值占位；两者词法隔离。
    // 一个 {name} 对应一次 bind_ident，多个参数表示限定名（"main", "users" → "main"."users"）。
    db::fragment q { "SELECT {id} FROM {tbl} WHERE {col} = :name" };
    q.bind_ident("id", db::identifier_parts{"id"});
    q.bind_ident("tbl", db::identifier_parts{"main", "users"});
    q.bind_ident("col", db::identifier_parts{"users", "name"});
    q.bind("name", "alice");

    auto render_with = [&](std::string style)
    {
        rules_stub_backend backend;
        backend.ident_style = std::move(style);
        std::vector<db::param_arg> param_args(q.binds().begin(), q.binds().end());
        return detail::render_query(q.text(), param_args, backend, q.identifiers());
    };

    auto standard = render_with("standard");
    REQUIRE(standard.sql == "SELECT \"id\" FROM \"main\".\"users\" WHERE \"users\".\"name\" = ?");
    REQUIRE(standard.params.size() == 1);
    REQUIRE(standard.names.size() == 1);

    auto mysql = render_with("mysql");
    REQUIRE(mysql.sql == "SELECT `id` FROM `main`.`users` WHERE `users`.`name` = ?");

    auto odbc = render_with("odbc");
    REQUIRE(odbc.sql == "SELECT [id] FROM [main].[users] WHERE [users].[name] = ?");

    // 标识符不参与值绑定的位置/命名混用判断，也不进入绑定参数。
    db::fragment positional { "SELECT {id} = :v" };
    positional.bind_ident("id", db::identifier_parts{"id"});
    positional.bind(1);
    rules_stub_backend def;
    std::vector<db::param_arg> positional_param_args(positional.binds().begin(), positional.binds().end());
    auto rp = detail::render_query(positional.text(), positional_param_args, def, positional.identifiers());
    REQUIRE(rp.sql == "SELECT \"id\" = ?");
    REQUIRE(rp.params.size() == 1);

    // 片段合并保留两个不同标识符占位。
    db::fragment a { "SELECT {c}" };
    a.bind_ident("c", db::identifier_parts{"id"});
    db::fragment b { " FROM {t}" };
    b.bind_ident("t", db::identifier_parts{"users"});
    auto joined = a + b;
    std::vector<db::param_arg> joined_param_args(joined.binds().begin(), joined.binds().end());
    auto rj = detail::render_query(joined.text(), joined_param_args, def, joined.identifiers());
    REQUIRE(rj.sql == "SELECT \"id\" FROM \"users\"");
    REQUIRE(rj.params.empty());

    // 非法标识符在片段构造期就拒绝。
    db::fragment bad;
    REQUIRE_THROWS_AS(bad.bind_ident("c", db::identifier_parts{"bad name"}), db::db_exception);
    try
    {
        bad.bind_ident("c", db::identifier_parts{"id; DROP TABLE users"});
        FAIL("expected db_exception");
    }
    catch (db::db_exception const& e)
    {
        REQUIRE(e.code() == db::make_error_code(db::error::invalid_identifier));
    }
}

TEST_CASE("db: {name} identifiers are bound by name", "[db][regression]")
{
    rules_stub_backend backend;

    db::fragment q { "SELECT {col}, {tcol} FROM {tbl} WHERE {col} = :v" };
    q.bind_ident("col", db::identifier_parts{"id"});
    q.bind_ident("tcol", db::identifier_parts{"t", "col"});
    q.bind_ident("tbl", db::identifier_parts{"users"});
    q.bind("v", 7);

    std::vector<db::param_arg> param_args(q.binds().begin(), q.binds().end());
    auto r = detail::render_query(q.text(), param_args, backend, q.identifiers());
    REQUIRE(r.sql == "SELECT \"id\", \"t\".\"col\" FROM \"users\" WHERE \"id\" = ?");
    REQUIRE(r.params.size() == 1);

    // 字符串/注释里的 `{name}` 不是占位符。
    auto r2 = detail::render_query("SELECT '{x}' -- {y}\nFROM {t}",
                                   {
    },
                                   backend,
                                   std::vector<db::identifier_arg> { { "t", { "tbl" } } });
    REQUIRE(r2.sql == "SELECT '{x}' -- {y}\nFROM \"tbl\"");

    // 未绑定的命名标识符 → 报错。
    try
    {
        detail::render_query("SELECT {missing}", {}, backend, q.identifiers());
        FAIL("expected db_exception");
    }
    catch (db::db_exception const& e)
    {
        REQUIRE(e.code() == db::make_error_code(db::error::unbound_identifier));
    }

    // {name} 与 :name 词法隔离：名字相同的普通值绑定不受影响。
    auto r3 = detail::render_query("SELECT {v} = :v",
                                   {
                                       db::bind("v", 9)
    },
                                   backend,
                                   std::vector<db::identifier_arg> { { "v", { "col" } } });
    REQUIRE(r3.sql == "SELECT \"col\" = ?");
    REQUIRE(r3.params.size() == 1);

    // 同一个 {c} 出现两次 → 复用同一份绑定。
    auto r4 = detail::render_query("SELECT {c}, {c} FROM t",
                                   {
    },
                                   backend,
                                   std::vector<db::identifier_arg> { { "c", { "col" } } });
    REQUIRE(r4.sql == "SELECT \"col\", \"col\" FROM t");

    // 同名绑定重复登记 → 后者覆盖（与 bind_named 片段内语义一致）。
    std::vector<db::identifier_arg> const dup {
        { "c", { "a" } },
        { "c", { "b" } }
    };
    auto r5 = detail::render_query("SELECT {c}", {}, backend, dup);
    REQUIRE(r5.sql == "SELECT \"b\"");

    // `{}` 与未闭合的 `{` 不是占位符，原样保留。
    auto r6 = detail::render_query("SELECT {}, {x", {}, backend, std::vector<db::identifier_arg> {});
    REQUIRE(r6.sql == "SELECT {}, {x");

    // 块注释里的 {name} 不是占位符。
    auto r7 = detail::render_query("SELECT /* {x} */ {c}",
                                   {
    },
                                   backend,
                                   std::vector<db::identifier_arg> { { "c", { "col" } } });
    REQUIRE(r7.sql == "SELECT /* {x} */ \"col\"");

    // 有标识符绑定但值 :missing 没绑定 → unbound_parameter（标识符不影响值绑定校验）。
    try
    {
        detail::render_query("SELECT {c} = :missing",
                             {
        },
                             backend,
                             std::vector<db::identifier_arg> { { "c", { "col" } } });
        FAIL("expected db_exception");
    }
    catch (db::db_exception const& e)
    {
        REQUIRE(e.code() == db::make_error_code(db::error::unbound_parameter));
    }

    // 标识符共存时，值绑定的命名/位置混用仍被拒绝。
    try
    {
        detail::render_query("SELECT {c} = :a, :b",
                             {
                                 db::bind(1),
                                 db::bind("a", 2)
        },
                             backend,
                             std::vector<db::identifier_arg> { { "c", { "col" } } });
        FAIL("expected db_exception");
    }
    catch (db::db_exception const& e)
    {
        REQUIRE(e.code() == db::make_error_code(db::error::mixed_parameters));
    }
}

TEST_CASE("db: ODBC escape braces are not identifier placeholders", "[db][regression]")
{
    rules_stub_backend backend;
    backend.ident_style = "odbc";

    // `{}` 里不是标识符形态 → 原样交给驱动（ODBC 转义序列不能被当成占位符）。
    for (std::string_view sql : { "SELECT {fn NOW()}",
                                  "SELECT {d '2024-01-01'}",
                                  "SELECT {ts '2024-01-01 00:00:00'}",
                                  "SELECT {? = call p(?)}",
                                  "SELECT {oj t1 JOIN t2 ON t1.id = t2.id}",
                                  "SELECT { a }, {}, {x" })
    {
        auto r = detail::render_query(sql, {}, backend);
        REQUIRE(r.sql == sql);
        REQUIRE(r.params.empty());
    }

    // 标识符形态的内容仍然是占位符。
    auto r = detail::render_query("SELECT {col} FROM t",
                                  {
    },
                                  backend,
                                  std::vector<db::identifier_arg> { { "col", { "v" } } });
    REQUIRE(r.sql == "SELECT [v] FROM t");

    // 未绑定的 `{name}` 仍然报错，不会被静默当文本。
    try
    {
        detail::render_query("SELECT {missing} FROM t", {}, backend);
        FAIL("expected db_exception");
    }
    catch (db::db_exception const& e)
    {
        REQUIRE(e.code() == db::make_error_code(db::error::unbound_identifier));
    }
}

TEST_CASE("db: bind_ident supports positional and named forms", "[db][regression]")
{
    rules_stub_backend backend;

    // 位置式：bind_ident(part) 按 {name} 出现顺序消费。
    db::fragment pos { "SELECT {c} FROM {t} WHERE {k} = :v" };
    pos.bind_ident(db::identifier_parts{"col"});
    pos.bind_ident(db::identifier_parts{"users"});
    pos.bind_ident(db::identifier_parts{"key"});
    pos.bind("v", 7);
    std::vector<db::param_arg> param_args(pos.binds().begin(), pos.binds().end());
    auto r = detail::render_query(pos.text(), param_args, backend, pos.identifiers());
    REQUIRE(r.sql == "SELECT \"col\" FROM \"users\" WHERE \"key\" = ?");
    REQUIRE(r.params.size() == 1);

    // 位置式：多参数表示限定名（多段）。
    db::fragment pos2 { "SELECT {c}" };
    pos2.bind_ident(db::identifier_parts{"users", "name"});
    auto r2 = detail::render_query(pos2.text(), {}, backend, pos2.identifiers());
    REQUIRE(r2.sql == "SELECT \"users\".\"name\"");

    // 混用位置式与命名式 → 构造期就报错（与值绑定的 bind 混用策略一致）。
    db::fragment mixed { "SELECT {a}, {b}" };
    mixed.bind_ident(db::identifier_parts{"col"});
    REQUIRE_THROWS_AS(mixed.bind_ident("n", db::identifier_parts{"other"}), db::db_exception);

    // 片段合并时两份标识符模式不同 → 报错。
    db::fragment m1 { "SELECT {a}" };
    m1.bind_ident(db::identifier_parts{"col"});
    db::fragment m2 { ", {b}" };
    m2.bind_ident("n", db::identifier_parts{"other"});
    REQUIRE_THROWS_AS(m1 + m2, db::db_exception);

    // 位置式个数与占位符不一致 → 报错。
    db::fragment too_few { "SELECT {a}, {b}" };
    too_few.bind_ident(db::identifier_parts{"col"});
    try
    {
        detail::render_query(too_few.text(), {}, backend, too_few.identifiers());
        FAIL("expected db_exception");
    }
    catch (db::db_exception const& e)
    {
        REQUIRE(e.code() == db::make_error_code(db::error::identifier_count_mismatch));
    }
    db::fragment too_many { "SELECT {a}" };
    too_many.bind_ident(db::identifier_parts{"x"});
    too_many.bind_ident(db::identifier_parts{"y"});
    REQUIRE_THROWS_AS(detail::render_query(too_many.text(), {}, backend, too_many.identifiers()), db::db_exception);
}

TEST_CASE("db: identifier quote rules come from the backend", "[db][regression]")
{
    stub_backend standard;
    auto const odbc = detail::odbc_lex_rules();
    rules_stub_backend odbc_db;
    odbc_db.rules = odbc;

    // 标准规则认反引号；ODBC 不认，反引号里的 :name 回到普通文本被解析。
    auto r1 = detail::render_query("SELECT `:name`", { db::bind("name", 1) }, standard);
    REQUIRE(r1.sql == "SELECT `:name`");
    REQUIRE(r1.params.empty());

    auto r2 = detail::render_query("SELECT `:name`", { db::bind("name", 1) }, odbc_db);
    REQUIRE(r2.sql == "SELECT `?`");
    REQUIRE(r2.names.size() == 1);

    // ODBC 认 `[identifier]`；标准规则不认。
    auto r3 = detail::render_query("SELECT [id:name] AS x", { db::bind("name", 1) }, odbc_db);
    REQUIRE(r3.sql == "SELECT [id:name] AS x");
    REQUIRE(r3.params.empty());

    auto r4 = detail::render_query("SELECT [id:name] AS x", { db::bind("name", 1) }, standard);
    REQUIRE(r4.sql == "SELECT [id?] AS x");
    REQUIRE(r4.names.size() == 1);

    // 括号内双写 ]] 转义，:name 仍在标识符内。
    auto r5 = detail::render_query("SELECT [a]]:name] AS x", { db::bind("name", 1) }, odbc_db);
    REQUIRE(r5.sql == "SELECT [a]]:name] AS x");
    REQUIRE(r5.params.empty());

    // 分句同样按后端引号规则跳过分隔符。
    REQUIRE(detail::split_statements("SELECT 1 [x;y] ; SELECT 2", odbc).size() == 2);
}

TEST_CASE("db: render keeps ''-escaped strings intact", "[db][regression]")
{
    stub_backend def;
    // 字符串内（'' 转义后）的 :name 是字面量，不应被当作占位符
    auto r = detail::render_query("SELECT 'it''s:name' AS x", {}, def);
    REQUIRE(r.sql == "SELECT 'it''s:name' AS x");
    REQUIRE(r.params.empty());

    // 标准 SQL 反斜杠不是转义：'a\' 在第二个引号闭合，后面的 :b 是占位符。
    auto r2 = detail::render_query(R"(SELECT 'a\', :b)", { db::bind("b", 1) }, def);
    REQUIRE(r2.sql == R"(SELECT 'a\', ?)");
    REQUIRE(r2.names.size() == 1);
}

TEST_CASE("db: block comments are preserved and unclosed ones are not truncated", "[db][regression]")
{
    stub_backend def;

    // 普通块注释原样保留，注释里的 :b 不是占位符。
    {
        auto r = detail::render_query("SELECT :a /* :b ; */", { db::bind("a", 1) }, def);
        REQUIRE(r.sql == "SELECT ? /* :b ; */");
        REQUIRE(r.params.size() == 1);
        REQUIRE(r.names.size() == 1);
        REQUIRE(r.names[0] == "a");
    }

    // MySQL 可执行注释 / 优化器提示有语义，不能当空白丢掉。
    {
        auto r = detail::render_query("SELECT /*! STRAIGHT_JOIN */ :a /*+ hint */", { db::bind("a", 1) }, def);
        REQUIRE(r.sql == "SELECT /*! STRAIGHT_JOIN */ ? /*+ hint */");
        REQUIRE(r.params.size() == 1);
    }

    // 未闭合块注释：尾部原样交回，不能把畸形 SQL 悄悄改成 "SELECT ?"。
    {
        auto r = detail::render_query("SELECT :a /* unterminated :b ; SELECT 2", { db::bind("a", 1) }, def);
        REQUIRE(r.sql == "SELECT ? /* unterminated :b ; SELECT 2");
        REQUIRE(r.params.size() == 1);
        REQUIRE(r.names.size() == 1);
    }

    // 与扫描器一致：未闭合注释里的分号不分句，且文本不丢。
    {
        auto v = detail::split_statements("SELECT 1 /* ; SELECT 2");
        REQUIRE(v.size() == 1);
        REQUIRE(v[0] == "SELECT 1 /* ; SELECT 2");
    }
}

TEST_CASE("db: parameterized multi-statement is rejected at session layer", "[db][regression]")
{
    auto ctrl = std::make_shared<fake_ctrl>();
    constexpr char const* backend_name = "fake_multi_stmt";
    REQUIRE(register_fake(backend_name, ctrl));

    run_on_io_context(
        [ctrl, backend_name](net::any_io_executor ex) -> net::awaitable<void>
        {
            auto sess = co_await db::session::connect(ex, backend_name, "");

            // fake 后端不解析 SQL，纯靠 session 层统一检测拒绝参数化多语句
            try
            {
                co_await sess.stmt("SELECT :a AS x; SELECT :b AS y").bind("a", 1).bind("b", 2).execute();
                FAIL("expected db_exception");
            }
            catch (db::db_exception const& e)
            {
                REQUIRE(e.code() == db::make_error_code(db::error::multi_statement_not_supported));
            }

            // 末尾注释不算第二条语句：参数化查询不应因此被误拒。
            ctrl->prepare_calls.store(0);
            co_await sess.stmt("SELECT :a AS x; -- done\n").bind("a", 1).execute();
            REQUIRE(ctrl->prepare_calls.load() == 1);

            // 单语句参数化正常（prepare 只调一次）
            ctrl->prepare_calls.store(0);
            co_await sess.stmt("SELECT :a AS x").bind("a", 1).execute();
            REQUIRE(ctrl->prepare_calls.load() == 1);
        });
}
