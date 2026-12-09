#include "db/backend.hpp"
#include "db/registry.hpp"
#include "httplib/config.hpp"
#include "httplib/db/binder.hpp"
#include "httplib/db/error.hpp"
#include "httplib/db/exception.hpp"
#include "httplib/db/result.hpp"
#include "httplib/db/retry.hpp"
#include "httplib/db/session.hpp"
#ifdef HTTPLIB_ENABLED_DATABASE_ODBC
#include "db/odbc/error_classify.hpp"
#endif
#ifdef HTTPLIB_ENABLED_DATABASE_SQLITE
#include "db/sqlite/error_classify.hpp"
#endif
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/system/error_code.hpp>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <filesystem>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#ifdef HTTPLIB_ENABLED_DATABASE_MYSQL
#include <boost/mysql/common_server_errc.hpp>
#endif

namespace db = httplib::db;
namespace net = httplib::net;

namespace
{
    namespace detail = db::detail;

    /// 在单线程 io_context 上跑协程；异常重新抛到测试线程。
    template <typename Fn>
    void
    run_coro(Fn&& fn)
    {
        net::io_context ioc;
        std::exception_ptr err;
        net::co_spawn(
            ioc.get_executor(),
            [fn = std::forward<Fn>(fn), ex = ioc.get_executor()]() mutable -> net::awaitable<void> { co_await fn(ex); },
            [&](std::exception_ptr e) { err = e; });
        ioc.run();
        if (err)
        {
            std::rethrow_exception(err);
        }
    }

    /// 可编排的假后端：按调用序号返回预设错误，其余调用成功。
    /// 用于确定性地复现「死锁 / 断连 / 回滚失败」等序列，不需要真实数据库。
    struct retry_script
    {
        std::vector<boost::system::error_code> execute_errors;
        std::vector<boost::system::error_code> statement_errors;
        std::vector<boost::system::error_code> begin_errors;
        std::vector<boost::system::error_code> commit_errors;
        std::vector<boost::system::error_code> rollback_errors;

        bool alive = true;

        /// 让 commit 抛非 db_exception（模拟后端实现缺陷），验证事务标志仍会复位。
        bool commit_throws_std = false;

        int connect_calls = 0;
        int prepare_calls = 0;
        int execute_calls = 0;
        int statement_calls = 0;
        int begin_calls = 0;
        int commit_calls = 0;
        int rollback_calls = 0;

        /// 第 index 次调用对应的错误；未编排则返回空 code（成功）。
        static boost::system::error_code
        pick(std::vector<boost::system::error_code> const& v, int index)
        {
            return index < static_cast<int>(v.size()) ? v[static_cast<size_t>(index)] : boost::system::error_code {};
        }
    };

    struct scripted_backend : detail::backend
    {
        net::any_io_executor ex;
        std::shared_ptr<retry_script> s;

        scripted_backend(net::any_io_executor e, std::shared_ptr<retry_script> c) : ex(std::move(e)), s(std::move(c)) {}

        net::awaitable<void>
        connect() override
        {
            ++s->connect_calls;
            s->alive = true;
            co_return;
        }

        net::awaitable<void>
        reconnect() override
        {
            ++s->connect_calls;
            s->alive = true;
            co_return;
        }

        bool
        alive() const override
        {
            return s->alive;
        }

        net::awaitable<bool>
        ping() override
        {
            co_return s->alive;
        }

        net::awaitable<db::result>
        execute(std::string_view) override
        {
            auto ec = retry_script::pick(s->execute_errors, s->execute_calls++);
            if (ec)
            {
                if (ec == db::make_error_code(db::error::connection_lost))
                {
                    s->alive = false;
                }
                throw db::db_exception(ec, "fake: execute failed");
            }
            co_return db::result {};
        }

        net::awaitable<detail::statement_handle>
        prepare(std::string_view) override
        {
            ++s->prepare_calls;
            co_return detail::statement_handle { std::make_shared<int>(0) };
        }

        net::awaitable<db::result>
        execute_statement(detail::statement_handle, std::vector<db::param> const&) override
        {
            auto ec = retry_script::pick(s->statement_errors, s->statement_calls++);
            if (ec)
            {
                if (ec == db::make_error_code(db::error::connection_lost))
                {
                    s->alive = false;
                }
                throw db::db_exception(ec, "fake: execute_statement failed");
            }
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
            auto ec = retry_script::pick(s->begin_errors, s->begin_calls++);
            if (ec)
            {
                throw db::db_exception(ec, "fake: begin failed");
            }
            co_return;
        }

        net::awaitable<void>
        commit() override
        {
            auto ec = retry_script::pick(s->commit_errors, s->commit_calls++);
            if (s->commit_throws_std)
            {
                throw std::runtime_error("fake: commit blew up");
            }
            if (ec)
            {
                if (ec == db::make_error_code(db::error::connection_lost))
                {
                    s->alive = false;
                }
                throw db::db_exception(ec, "fake: commit failed");
            }
            co_return;
        }

        net::awaitable<void>
        rollback() override
        {
            auto ec = retry_script::pick(s->rollback_errors, s->rollback_calls++);
            if (ec)
            {
                throw db::db_exception(ec, "fake: rollback failed");
            }
            co_return;
        }
    };

    /// 注册假后端并建立会话（后端名必须在整个进程内唯一）。
    net::awaitable<db::session>
    connect_scripted(net::any_io_executor ex, char const* name, std::shared_ptr<retry_script> s)
    {
        bool const ok = detail::register_backend(
            name,
            [s](net::any_io_executor e, db::options const&) -> std::unique_ptr<detail::backend>
            { return std::make_unique<scripted_backend>(std::move(e), s); });
        REQUIRE(ok);
        co_return co_await db::session::connect(ex, name, "");
    }

    /// 完全关闭退避的策略：测试不等待真实时间。
    db::retry_policy
    instant_policy(int max_attempts)
    {
        db::retry_policy p = db::retry_deadlock(max_attempts);
        p.initial_backoff = std::chrono::milliseconds(0);
        p.max_backoff = std::chrono::milliseconds(0);
        p.max_elapsed = std::chrono::steady_clock::duration(0);
        return p;
    }

    boost::system::error_code
    deadlock()
    {
        return db::make_error_code(db::error::deadlock);
    }

    boost::system::error_code
    connection_lost()
    {
        return db::make_error_code(db::error::connection_lost);
    }
} // namespace

// ---- 策略预设 ----

TEST_CASE("db retry: policy defaults to no retry", "[db][retry]")
{
    db::retry_policy plain;
    REQUIRE(plain.max_attempts == 1);
    REQUIRE_FALSE(plain.retry_connection_lost);
    REQUIRE_FALSE(plain.retry_lock_timeout);

    REQUIRE(db::no_retry().max_attempts == 1);
    REQUIRE(db::retry_deadlock().max_attempts == 3);
    REQUIRE_FALSE(db::retry_deadlock().retry_connection_lost);
    REQUIRE(db::retry_transient(2).max_attempts == 2);
    REQUIRE(db::retry_transient(2).retry_connection_lost);
}

TEST_CASE("db retry: only the documented error codes are retryable", "[db][retry]")
{
    db::retry_policy p = db::retry_deadlock(3);
    REQUIRE(detail::retryable(deadlock(), p));
    REQUIRE_FALSE(detail::retryable(db::make_error_code(db::error::connection_lost), p));
    REQUIRE_FALSE(detail::retryable(db::make_error_code(db::error::lock_timeout), p));
    REQUIRE_FALSE(detail::retryable(db::make_error_code(db::error::type_mismatch), p));
    REQUIRE_FALSE(detail::retryable(boost::system::error_code {}, p));

    db::retry_policy transient = db::retry_transient(3);
    REQUIRE(detail::retryable(db::make_error_code(db::error::connection_lost), transient));

    db::retry_policy locks = db::retry_deadlock(3);
    locks.retry_lock_timeout = true;
    REQUIRE(detail::retryable(db::make_error_code(db::error::lock_timeout), locks));
}

#ifdef HTTPLIB_ENABLED_DATABASE_ODBC
TEST_CASE("db retry: odbc diagnostics map to retryable classes", "[db][retry]")
{
    // SQL Server：1205 = 死锁牺牲者，1222 = 锁等待超时（与 MySQL 的编号相反）。
    REQUIRE(detail::odbc_is_deadlock(1205));
    REQUIRE_FALSE(detail::odbc_is_deadlock(1222));
    REQUIRE(detail::odbc_is_lock_timeout(1222));
    REQUIRE_FALSE(detail::odbc_is_lock_timeout(1205));
    REQUIRE_FALSE(detail::odbc_is_lock_timeout(2627)); // 唯一键冲突

    // SQLSTATE 40001 = 序列化失败（快照隔离冲突等）。
    REQUIRE(detail::odbc_is_serialization_failure("40001"));
    REQUIRE_FALSE(detail::odbc_is_serialization_failure("40002"));

    REQUIRE(detail::odbc_is_transient_disconnect(40613));
    REQUIRE_FALSE(detail::odbc_is_transient_disconnect(208));

    // SQL Server 专有编号只在确认 DBMS 是 SQL Server 时才启用：
    // 同一编号（如 MySQL 的 1205=锁等待超时）在其它驱动下不能按 SQL Server 语义处理。
    using detail::odbc_failure;
    REQUIRE(detail::odbc_classify("40001", 0, false) == odbc_failure::deadlock);
    REQUIRE(detail::odbc_classify("08S01", 0, false) == odbc_failure::connection_lost);
    REQUIRE(detail::odbc_classify("", 1205, false) == odbc_failure::none);
    REQUIRE(detail::odbc_classify("", 1205, true) == odbc_failure::deadlock);
    REQUIRE(detail::odbc_classify("", 1222, true) == odbc_failure::lock_timeout);
    REQUIRE(detail::odbc_classify("", 40613, true) == odbc_failure::connection_lost);
    REQUIRE(detail::odbc_classify("", 2627, true) == odbc_failure::none); // 唯一键冲突
}
#endif

#ifdef HTTPLIB_ENABLED_DATABASE_SQLITE
TEST_CASE("db retry: sqlite codes map to retryable classes", "[db][retry]")
{
    // 扩展码必须掩码取主码：SQLITE_BUSY_SNAPSHOT = 517 → 5。
    REQUIRE(detail::sqlite_is_deadlock(5));         // SQLITE_BUSY
    REQUIRE(detail::sqlite_is_deadlock(6));         // SQLITE_LOCKED
    REQUIRE(detail::sqlite_is_deadlock(517));       // SQLITE_BUSY_SNAPSHOT
    REQUIRE_FALSE(detail::sqlite_is_deadlock(1));   // SQLITE_ERROR
    REQUIRE_FALSE(detail::sqlite_is_deadlock(101)); // SQLITE_DONE
}

TEST_CASE("db retry: sqlite write lock contention is classified as deadlock", "[db][retry]")
{
    auto const path = (std::filesystem::temp_directory_path() / "httplib_retry_busy.db").string();
    {
        std::error_code ec;
        std::filesystem::remove(path, ec);
    }

    run_coro(
        [&](net::any_io_executor ex) -> net::awaitable<void>
        {
            auto a = co_await db::session::connect(ex, "sqlite", "db=" + path);
            co_await a.query("CREATE TABLE IF NOT EXISTS t (id INTEGER PRIMARY KEY)");
            co_await a.query("DELETE FROM t");
            co_await a.begin_transaction();
            co_await a.query("INSERT INTO t VALUES (1)"); // 持有写锁，另一连接写入必然 BUSY

            auto b = co_await db::session::connect(ex, "sqlite", "db=" + path);

            std::vector<db::retry_event> events;
            auto policy = instant_policy(2);
            policy.observer = [&](db::retry_event const& ev) { events.push_back(ev); };

            boost::system::error_code code;
            try
            {
                co_await b.query("INSERT INTO t VALUES (2)", db::retry(policy));
            }
            catch (db::db_exception const& e)
            {
                code = e.code();
            }
            // SQLITE_BUSY 被归类为 deadlock（默认可重试），所以确实重试了一次才放弃。
            REQUIRE(code == deadlock());
            REQUIRE(events.size() == 1);

            co_await a.rollback();
        });

    std::error_code ec;
    std::filesystem::remove(path, ec);
}
#endif

// ---- 语句级重试 ----

TEST_CASE("db retry: deadlock on a statement is retried until success", "[db][retry]")
{
    auto s = std::make_shared<retry_script>();
    s->execute_errors = { deadlock(), deadlock() };

    run_coro(
        [s](net::any_io_executor ex) -> net::awaitable<void>
        {
            auto sess = co_await connect_scripted(ex, "retry_stmt_ok", s);
            co_await sess.query("UPDATE t SET v = 1", db::retry(instant_policy(3)));
            REQUIRE(s->execute_calls == 3);
        });
}

TEST_CASE("db retry: retries stop at max_attempts and report the attempt count", "[db][retry]")
{
    auto s = std::make_shared<retry_script>();
    s->execute_errors = { deadlock(), deadlock(), deadlock(), deadlock() };

    run_coro(
        [s](net::any_io_executor ex) -> net::awaitable<void>
        {
            auto sess = co_await connect_scripted(ex, "retry_stmt_exhausted", s);
            boost::system::error_code code;
            try
            {
                co_await sess.query("UPDATE t SET v = 1", db::retry(instant_policy(3)));
            }
            catch (db::db_exception const& e)
            {
                code = e.code();
                REQUIRE(std::string(e.what()).find("attempts: 3 of 3") != std::string::npos);
            }
            REQUIRE(code == deadlock());
            REQUIRE(s->execute_calls == 3);
        });
}

TEST_CASE("db retry: non-retryable errors run exactly once", "[db][retry]")
{
    auto s = std::make_shared<retry_script>();
    s->execute_errors = { db::make_error_code(db::error::type_mismatch) };

    run_coro(
        [s](net::any_io_executor ex) -> net::awaitable<void>
        {
            auto sess = co_await connect_scripted(ex, "retry_stmt_nonretry", s);
            boost::system::error_code code;
            try
            {
                co_await sess.query("UPDATE t SET v = 1", db::retry(instant_policy(3)));
            }
            catch (db::db_exception const& e)
            {
                code = e.code();
            }
            REQUIRE(code == db::make_error_code(db::error::type_mismatch));
            REQUIRE(s->execute_calls == 1);
        });
}

TEST_CASE("db retry: without the marker nothing is retried", "[db][retry]")
{
    auto s = std::make_shared<retry_script>();
    s->execute_errors = { deadlock(), deadlock() };

    run_coro(
        [s](net::any_io_executor ex) -> net::awaitable<void>
        {
            auto sess = co_await connect_scripted(ex, "retry_stmt_implicit", s);
            REQUIRE_THROWS_AS(co_await sess.query("UPDATE t SET v = 1"), db::db_exception);
            REQUIRE(s->execute_calls == 1);
        });
}

TEST_CASE("db retry: statement-level retry inside a transaction is rejected", "[db][retry]")
{
    auto s = std::make_shared<retry_script>();

    run_coro(
        [s](net::any_io_executor ex) -> net::awaitable<void>
        {
            auto sess = co_await connect_scripted(ex, "retry_stmt_in_tx", s);
            co_await sess.begin_transaction();
            boost::system::error_code code;
            try
            {
                co_await sess.query("UPDATE t SET v = 1", db::retry(instant_policy(3)));
            }
            catch (db::db_exception const& e)
            {
                code = e.code();
            }
            REQUIRE(code == db::make_error_code(db::error::invalid_retry_scope));
            REQUIRE(s->execute_calls == 0); // 错误在访问后端前抛出
            co_await sess.rollback();
        });
}

TEST_CASE("db retry: multi-statement text is never replayed", "[db][retry]")
{
    auto s = std::make_shared<retry_script>();
    s->execute_errors = { deadlock(), deadlock() };

    run_coro(
        [s](net::any_io_executor ex) -> net::awaitable<void>
        {
            auto sess = co_await connect_scripted(ex, "retry_stmt_multi", s);
            REQUIRE_THROWS_AS(
                co_await sess.query("UPDATE a SET x = 1; UPDATE b SET x = 1", db::retry(instant_policy(3))),
                db::db_exception);
            REQUIRE(s->execute_calls == 1);
        });
}

TEST_CASE("db retry: connection loss needs opt-in and reconnects first", "[db][retry]")
{
    SECTION("default policy does not retry a lost connection")
    {
        auto s = std::make_shared<retry_script>();
        s->execute_errors = { connection_lost() };

        run_coro(
            [s](net::any_io_executor ex) -> net::awaitable<void>
            {
                auto sess = co_await connect_scripted(ex, "retry_conn_off", s);
                boost::system::error_code code;
                try
                {
                    co_await sess.query("UPDATE t SET v = 1", db::retry(instant_policy(3)));
                }
                catch (db::db_exception const& e)
                {
                    code = e.code();
                }
                REQUIRE(code == connection_lost());
                REQUIRE(s->execute_calls == 1);
                REQUIRE(s->connect_calls == 1); // 只有最初的建连
            });
    }

    SECTION("retry_transient reconnects before the next attempt")
    {
        auto s = std::make_shared<retry_script>();
        s->execute_errors = { connection_lost() };

        run_coro(
            [s](net::any_io_executor ex) -> net::awaitable<void>
            {
                auto sess = co_await connect_scripted(ex, "retry_conn_on", s);
                auto policy = instant_policy(3);
                policy.retry_connection_lost = true;
                co_await sess.query("UPDATE t SET v = 1", db::retry(policy));
                REQUIRE(s->execute_calls == 2);
                REQUIRE(s->connect_calls == 2); // 首次建连 + 重连
            });
    }
}

TEST_CASE("db retry: lock timeout needs its own opt-in", "[db][retry]")
{
    auto s = std::make_shared<retry_script>();
    s->execute_errors = { db::make_error_code(db::error::lock_timeout) };

    run_coro(
        [s](net::any_io_executor ex) -> net::awaitable<void>
        {
            auto sess = co_await connect_scripted(ex, "retry_locktimeout", s);

            // 死锁策略不覆盖锁等待超时。
            REQUIRE_THROWS_AS(co_await sess.query("UPDATE t SET v = 1", db::retry(instant_policy(3))),
                              db::db_exception);
            REQUIRE(s->execute_calls == 1);

            s->execute_calls = 0;
            auto policy = instant_policy(3);
            policy.retry_lock_timeout = true;
            co_await sess.query("UPDATE t SET v = 1", db::retry(policy));
            REQUIRE(s->execute_calls == 2);
        });
}

TEST_CASE("db retry: prepared statement keeps its cached handle across retries", "[db][retry]")
{
    auto s = std::make_shared<retry_script>();
    s->statement_errors = { deadlock() };

    run_coro(
        [s](net::any_io_executor ex) -> net::awaitable<void>
        {
            auto sess = co_await connect_scripted(ex, "retry_prepared", s);
            auto st = sess.stmt("UPDATE t SET v = :v");
            co_await st.execute(db::bind("v", 1), db::retry(instant_policy(3)));
            REQUIRE(s->prepare_calls == 1); // 重试复用缓存，不重新 prepare
            REQUIRE(s->statement_calls == 2);
        });
}

TEST_CASE("db retry: connection loss drops the cached statement before the next attempt", "[db][retry]")
{
    auto s = std::make_shared<retry_script>();
    s->statement_errors = { connection_lost() };

    run_coro(
        [s](net::any_io_executor ex) -> net::awaitable<void>
        {
            auto sess = co_await connect_scripted(ex, "retry_prepared_conn_lost", s);
            auto st = sess.stmt("UPDATE t SET v = :v");
            auto policy = instant_policy(3);
            policy.retry_connection_lost = true;
            co_await st.execute(db::bind("v", 1), db::retry(policy));
            REQUIRE(s->prepare_calls == 2); // 重连后旧句柄作废，必须重新 prepare
            REQUIRE(s->statement_calls == 2);
            REQUIRE(s->connect_calls == 2); // 首次建连 + 重连
        });
}

TEST_CASE("db retry: observer sees every backoff", "[db][retry]")
{
    auto s = std::make_shared<retry_script>();
    s->execute_errors = { deadlock(), deadlock() };

    run_coro(
        [s](net::any_io_executor ex) -> net::awaitable<void>
        {
            auto sess = co_await connect_scripted(ex, "retry_observer", s);
            std::vector<db::retry_event> events;
            auto policy = instant_policy(3);
            policy.observer = [&](db::retry_event const& ev) { events.push_back(ev); };
            co_await sess.query("UPDATE t SET v = 1", db::retry(policy));

            REQUIRE(events.size() == 2);
            REQUIRE(events[0].attempt == 1);
            REQUIRE(events[1].attempt == 2);
            REQUIRE(events[0].cause == deadlock());
            REQUIRE_FALSE(events[0].in_transaction);
        });
}

TEST_CASE("db retry: the total time budget stops further attempts", "[db][retry]")
{
    auto s = std::make_shared<retry_script>();
    s->execute_errors = { deadlock(), deadlock() };

    run_coro(
        [s](net::any_io_executor ex) -> net::awaitable<void>
        {
            auto sess = co_await connect_scripted(ex, "retry_budget", s);
            db::retry_policy p = db::retry_deadlock(5);
            p.initial_backoff = std::chrono::milliseconds(50);
            p.max_backoff = std::chrono::milliseconds(50);
            p.max_elapsed = std::chrono::milliseconds(1); // 预算小于第一次退避
            REQUIRE_THROWS_AS(co_await sess.query("UPDATE t SET v = 1", db::retry(p)), db::db_exception);
            REQUIRE(s->execute_calls == 1);
        });
}

// ---- 事务级重试 ----

TEST_CASE("db retry: with_transaction reruns the whole callback", "[db][retry]")
{
    auto s = std::make_shared<retry_script>();
    s->execute_errors = { deadlock() }; // 第一次事务里的 UPDATE 死锁

    run_coro(
        [s](net::any_io_executor ex) -> net::awaitable<void>
        {
            auto sess = co_await connect_scripted(ex, "retry_tx_ok", s);
            int runs = 0;
            std::vector<db::retry_event> events;
            auto policy = instant_policy(3);
            policy.observer = [&](db::retry_event const& ev) { events.push_back(ev); };
            co_await sess.with_transaction(
                [&](db::session& tx) -> net::awaitable<void>
                {
                    ++runs;
                    co_await tx.query("UPDATE t SET v = 1");
                },
                db::retry(policy));

            REQUIRE(runs == 2);
            REQUIRE(events.size() == 1);
            REQUIRE(events[0].in_transaction);
            REQUIRE(s->begin_calls == 2);
            REQUIRE(s->rollback_calls == 1);
            REQUIRE(s->commit_calls == 1);
            REQUIRE(s->execute_calls == 2);
            REQUIRE_FALSE(sess.in_transaction());
        });
}

TEST_CASE("db retry: with_transaction reconnects before re-running after connection loss", "[db][retry]")
{
    auto s = std::make_shared<retry_script>();
    s->execute_errors = { connection_lost() };

    run_coro(
        [s](net::any_io_executor ex) -> net::awaitable<void>
        {
            auto sess = co_await connect_scripted(ex, "retry_tx_conn_lost", s);
            int runs = 0;
            auto policy = instant_policy(3);
            policy.retry_connection_lost = true;
            co_await sess.with_transaction(
                [&](db::session& tx) -> net::awaitable<void>
                {
                    ++runs;
                    co_await tx.query("UPDATE t SET v = 1");
                },
                db::retry(policy));

            REQUIRE(runs == 2);
            REQUIRE(s->begin_calls == 2);
            REQUIRE(s->connect_calls == 2); // 首次建连 + 断连后重连
            REQUIRE(s->commit_calls == 1);
            REQUIRE_FALSE(sess.in_transaction());
        });
}

TEST_CASE("db retry: with_transaction without a policy does not retry", "[db][retry]")
{
    auto s = std::make_shared<retry_script>();
    s->execute_errors = { deadlock() };

    run_coro(
        [s](net::any_io_executor ex) -> net::awaitable<void>
        {
            auto sess = co_await connect_scripted(ex, "retry_tx_plain", s);
            int runs = 0;
            REQUIRE_THROWS_AS(co_await sess.with_transaction(
                                  [&](db::session& tx) -> net::awaitable<void>
                                  {
                                      ++runs;
                                      co_await tx.query("UPDATE t SET v = 1");
                                  }),
                              db::db_exception);
            REQUIRE(runs == 1);
            REQUIRE(s->rollback_calls == 1);
            REQUIRE_FALSE(sess.in_transaction());
        });
}

TEST_CASE("db retry: with_transaction stops on a non-retryable error", "[db][retry]")
{
    auto s = std::make_shared<retry_script>();

    run_coro(
        [s](net::any_io_executor ex) -> net::awaitable<void>
        {
            auto sess = co_await connect_scripted(ex, "retry_tx_nonretry", s);
            int runs = 0;
            REQUIRE_THROWS_AS(co_await sess.with_transaction(
                                  [&](db::session&) -> net::awaitable<void>
                                  {
                                      ++runs;
                                      throw std::runtime_error("application bug");
                                  },
                                  db::retry(instant_policy(5))),
                              std::runtime_error);
            REQUIRE(runs == 1);
            REQUIRE(s->rollback_calls == 1);
        });
}

TEST_CASE("db retry: with_transaction survives a failing rollback", "[db][retry]")
{
    auto s = std::make_shared<retry_script>();
    s->execute_errors = { deadlock() };
    s->rollback_errors = { db::make_error_code(db::error::not_initialized) }; // 服务端已回滚

    run_coro(
        [s](net::any_io_executor ex) -> net::awaitable<void>
        {
            auto sess = co_await connect_scripted(ex, "retry_tx_rollback_fail", s);
            int runs = 0;
            co_await sess.with_transaction(
                [&](db::session& tx) -> net::awaitable<void>
                {
                    ++runs;
                    co_await tx.query("UPDATE t SET v = 1");
                },
                db::retry(instant_policy(3)));
            REQUIRE(runs == 2);
            REQUIRE(s->commit_calls == 1);
            REQUIRE_FALSE(sess.in_transaction());
        });
}

TEST_CASE("db retry: commit-phase disconnect is reported as outcome_unknown", "[db][retry]")
{
    auto s = std::make_shared<retry_script>();
    s->commit_errors = { connection_lost() };

    run_coro(
        [s](net::any_io_executor ex) -> net::awaitable<void>
        {
            auto sess = co_await connect_scripted(ex, "retry_tx_commit_lost", s);
            auto policy = instant_policy(3);
            policy.retry_connection_lost = true; // 即使打开断连重试，commit 也不许重试

            boost::system::error_code code;
            try
            {
                co_await sess.with_transaction([](db::session& tx) -> net::awaitable<void>
                                               { co_await tx.query("UPDATE t SET v = 1"); },
                                               db::retry(policy));
            }
            catch (db::db_exception const& e)
            {
                code = e.code();
            }
            REQUIRE(code == db::make_error_code(db::error::outcome_unknown));
            REQUIRE(s->commit_calls == 1);
            REQUIRE_FALSE(sess.in_transaction());
        });
}

TEST_CASE("db retry: a failed commit still clears the transaction flag", "[db][retry]")
{
    auto s = std::make_shared<retry_script>();
    s->commit_errors = { deadlock() };

    run_coro(
        [s](net::any_io_executor ex) -> net::awaitable<void>
        {
            auto sess = co_await connect_scripted(ex, "retry_tx_commit_flag_reset", s);
            co_await sess.begin_transaction();
            REQUIRE_THROWS_AS(co_await sess.commit(), db::db_exception);
            REQUIRE_FALSE(sess.in_transaction());
        });
}

TEST_CASE("db retry: a commit failing with a non-db error still clears the transaction flag", "[db][retry]")
{
    auto s = std::make_shared<retry_script>();
    s->commit_throws_std = true;

    run_coro(
        [s](net::any_io_executor ex) -> net::awaitable<void>
        {
            auto sess = co_await connect_scripted(ex, "retry_tx_commit_std", s);
            co_await sess.begin_transaction();
            REQUIRE_THROWS_AS(co_await sess.commit(), std::runtime_error);
            REQUIRE_FALSE(sess.in_transaction());
        });
}

TEST_CASE("db retry: a failed rollback still clears the transaction flag", "[db][retry]")
{
    auto s = std::make_shared<retry_script>();
    s->rollback_errors = { deadlock() };

    run_coro(
        [s](net::any_io_executor ex) -> net::awaitable<void>
        {
            auto sess = co_await connect_scripted(ex, "retry_tx_flag_reset", s);
            co_await sess.begin_transaction();
            REQUIRE(sess.in_transaction());
            REQUIRE_THROWS_AS(co_await sess.rollback(), db::db_exception);
            REQUIRE_FALSE(sess.in_transaction());
        });
}

// ---- MySQL 错误号常量（只在该后端启用时参与编译） ----

#ifdef HTTPLIB_ENABLED_DATABASE_MYSQL
TEST_CASE("db retry: mysql deadlock error number is 1213", "[db][retry]")
{
    auto const ec = boost::mysql::make_error_code(boost::mysql::common_server_errc::er_lock_deadlock);
    REQUIRE(ec.value() == 1213);
    REQUIRE(ec == boost::mysql::common_server_errc::er_lock_deadlock);
    REQUIRE(boost::mysql::common_server_errc::er_lock_wait_timeout == boost::mysql::common_server_errc(1205));
}
#endif
