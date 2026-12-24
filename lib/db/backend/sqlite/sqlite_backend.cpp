#include "httplib/db/error.hpp"
#include "httplib/forward.hpp"
#ifdef HTTPLIB_ENABLED_DATABASE_SQLITE
#include "db/dialect/registry.hpp"
#include "db/value/result_impl.hpp"
#include "error_classify.hpp"
#include "sqlite_async.h"
#include "sqlite_backend.hpp"
#include "sqlite_convert.h"
#include <atomic>
#include <boost/asio/post.hpp>
#include <memory>
#include <sqlite3.h>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace httplib::db::detail
{
    // 分类器用主返回码 (rc & 0xFF)，这里钉住常量，sqlite 版本改动时会立刻暴露。
    static_assert(sqlite_is_deadlock(SQLITE_BUSY) && sqlite_is_deadlock(SQLITE_LOCKED)
                      && !sqlite_is_deadlock(SQLITE_ERROR) && !sqlite_is_deadlock(SQLITE_DONE),
                  "sqlite retryable primary codes drifted");

    struct sqlite_backend_state
    {
        sqlite_config cfg;
        /// 连接专属 strand（挂在共享 net::thread_pool 上）：
        /// 同一连接的所有 sqlite3 调用、语句 finalize 与连接关闭都按提交顺序在此串行执行。
        net::any_io_executor serial;
        /// sqlite3 连接：unique_ptr + sqlite3_deleter（close_v2 僵尸化，见 deleter 注释）。
        std::unique_ptr<sqlite3, sqlite3_deleter> db;
        /// 供任意线程无锁读取的存活标志（仅在 worker 或析构路径更新）。
        std::atomic<bool> alive { false };

        sqlite_backend_state(sqlite_config c, net::any_io_executor ex)
            : cfg(std::move(c))
            , serial(std::move(ex))
        {
        }
    };

    namespace
    {
        // RAII 语句 owner：析构自动 finalize（借鉴 SQLiteCpp Statement::prepareStatement）。
        std::shared_ptr<sqlite3_stmt>
        own_stmt(sqlite3_stmt* stmt)
        {
            return std::shared_ptr<sqlite3_stmt>(stmt, [](sqlite3_stmt* p) { sqlite3_finalize(p); });
        }

        // 数据库级故障（文件损坏/不是数据库/磁盘错误/被删）：连接本身已不可信，应标记失效；
        // SQL 语法错误（SQLITE_ERROR）等不影响连接可用性。
        bool
        is_db_fault(int rc)
        {
            switch (rc)
            {
                case SQLITE_CORRUPT:
                case SQLITE_NOTADB:
                case SQLITE_FULL:
                case SQLITE_CANTOPEN:
                case SQLITE_IOERR:
                case SQLITE_NOLFS:
                case SQLITE_READONLY:
                    return true;
                default:
                    return false;
            }
        }

        /// 抛 db_exception；数据库级故障（文件损坏等）时 reset 连接并标记失效。
        /// \p stmt 非空时错误消息附带展开绑定参数后的 SQL。
        [[noreturn]] void
        fail_state(sqlite_backend_state& st, std::string_view what, int rc, sqlite3_stmt* stmt = nullptr)
        {
            auto msg = sqlite_error_msg(st.db.get(), rc, what, stmt);
            if (is_db_fault(rc))
            {
                // 数据库级故障：reset 触发 close_v2 僵尸化，让仍被缓存持有的语句 finalize 后自动释放；
                // 直接丢指针会泄漏连接（fd/内存/WAL 锁）。
                st.alive.store(false, std::memory_order_release);
                st.db.reset();
            }
            // BUSY / LOCKED 是并发写冲突（服务端未执行或可重跑），归类为可重试的死锁类错误。
            auto code = sqlite_is_deadlock(rc) ? make_error_code(error::deadlock) : boost::system::error_code {};
            throw db_exception(code, std::move(msg));
        }

        /// 逐条 prepare → 执行，收集全部结果集（多语句 SQL 与 MySQL multi_queries 对齐）。
        /// 只能在连接所属 worker 上调用。
        result
        exec_all(sqlite_backend_state& st, std::string const& sql)
        {
            std::vector<resultset> sets;
            std::vector<std::shared_ptr<sqlite3_stmt>> live;
            size_t tail = 0;
            while (tail < sql.size())
            {
                auto const* start = sql.data() + tail;
                sqlite3_stmt* raw = nullptr;
                auto const* next = start;
                int rc = sqlite3_prepare_v2(st.db.get(), start, -1, &raw, &next);
                if (rc != SQLITE_OK)
                {
                    fail_state(st, "sqlite prepare failed", rc);
                }
                if (!raw)
                {
                    // 空语句（多余分号等）不产生 stmt：跳到其后继续
                    tail = static_cast<size_t>(next - sql.data());
                    if (tail <= static_cast<size_t>(start - sql.data()))
                    {
                        break; // 防御：无进展时退出
                    }
                    continue;
                }
                auto owner = own_stmt(raw); // RAII：异常路径由 live 析构统一 finalize
                live.push_back(owner);
                resultset s;
                int rc2 = collect_statement(st.db.get(), raw, s);
                if (rc2 != 0)
                {
                    fail_state(st, "sqlite step failed", rc2, raw);
                }
                sets.push_back(std::move(s));
                tail = static_cast<size_t>(next - sql.data());
            }
            return make_result(std::move(sets));
        }

        /// 执行纯文本 SQL（无参数）。只能在连接所属 worker 上调用。
        result
        exec_one(sqlite_backend_state& st, std::string_view sql)
        {
            if (!st.db)
            {
                throw db_exception(make_error_code(error::not_initialized), "db: sqlite not connected");
            }
            return exec_all(st, std::string(sql));
        }

        /// 打开（或重开）连接并应用 busy_timeout。只能在连接所属 worker 上调用。
        void
        open_db(sqlite_backend_state& st)
        {
            st.alive.store(false, std::memory_order_release);
            st.db.reset();

            sqlite3* raw = nullptr;
            int rc = sqlite3_open(st.cfg.path.c_str(), &raw);
            st.db.reset(raw);
            if (rc != SQLITE_OK)
            {
                auto msg = sqlite_error_msg(raw, rc, "sqlite open failed");
                st.db.reset();
                throw db_exception(boost::system::error_code {}, std::move(msg));
            }
            if (st.cfg.busy_timeout.count() > 0)
            {
                // 忙等待超时：写锁冲突时等待重试而非立即 SQLITE_BUSY（借鉴 SQLiteCpp setBusyTimeout）。
                int rc2 = sqlite3_busy_timeout(st.db.get(), static_cast<int>(st.cfg.busy_timeout.count()));
                if (rc2 != SQLITE_OK)
                {
                    auto msg = sqlite_error_msg(st.db.get(), rc2, "sqlite set busy timeout failed");
                    st.db.reset();
                    throw db_exception(boost::system::error_code {}, std::move(msg));
                }
            }
            st.alive.store(true, std::memory_order_release);
        }
    } // namespace

    void
    sqlite3_deleter::operator()(sqlite3* p) const noexcept
    {
        // close_v2 僵尸化连接：即使仍有未 finalize 语句也不会失败，
        // 连接在最后一条语句 finalize 后自动释放（sqlite3_close 此时会返回 BUSY 且连接泄漏）。
        sqlite3_close_v2(p);
    }

    sqlite_backend::sqlite_backend(sqlite_config cfg)
    {
        auto serial = sqlite_make_serial();
        state_ = std::make_shared<sqlite_backend_state>(std::move(cfg), std::move(serial));
    }

    // 析构把释放投递到连接所属串行执行器：排在已提交的操作之后执行 sqlite3_close_v2，
    // 不阻塞调用线程；close_v2 保证晚于后端析构 finalize 的缓存语句仍安全。
    sqlite_backend::~sqlite_backend()
    {
        if (!state_)
        {
            return;
        }
        auto st = std::move(state_);
        st->alive.store(false, std::memory_order_release);
        auto serial = st->serial;
        try
        {
            // 捕获 shared_ptr 副本，保证即使 post 抛异常本地 st 仍有效。
            net::post(serial, [st] { st->db.reset(); });
        }
        catch (...)
        {
            st->db.reset();
        }
    }

    bool
    sqlite_backend::alive() const
    {
        return state_ && state_->alive.load(std::memory_order_acquire);
    }

    net::awaitable<void>
    sqlite_backend::connect()
    {
        auto st = state_;
        co_await run_on_worker(st->serial, [st]() { open_db(*st); });
        co_return;
    }

    net::awaitable<void>
    sqlite_backend::reconnect()
    {
        // 重连后会话层已先释放所有缓存语句句柄，这里在 worker 上关闭并重新打开连接。
        auto st = state_;
        co_await run_on_worker(st->serial, [st]() { open_db(*st); });
        co_return;
    }

    net::awaitable<bool>
    sqlite_backend::ping()
    {
        auto st = state_;
        co_return co_await run_on_worker(st->serial,
                                         [st]() -> bool
                                         {
                                             if (!st->db)
                                             {
                                                 return false;
                                             }
                                             try
                                             {
                                                 // 执行真实 SQL 探测：文件被删/损坏/只读等故障时 report false，
                                                 // 供连接池 validate_on_borrow / 健康检查剔除（仅判 db_ 指针会漏报）。
                                                 return exec_all(*st, "SELECT 1").row_count() == 1;
                                             }
                                             catch (...)
                                             {
                                                 return false;
                                             }
                                         });
    }

    net::awaitable<result>
    sqlite_backend::execute(std::string_view sql)
    {
        auto st = state_;
        std::string sql_owned(sql);
        co_return co_await run_on_worker(st->serial,
                                         [st, sql = std::move(sql_owned)]() -> result
                                         { return exec_one(*st, sql); });
    }

    net::awaitable<statement_handle>
    sqlite_backend::prepare(std::string_view sql)
    {
        auto st = state_;
        std::string sql_owned(sql);
        co_return co_await run_on_worker(
            st->serial,
            [st, sql = std::move(sql_owned)]() -> statement_handle
            {
                if (!st->db)
                {
                    throw db_exception(make_error_code(error::not_initialized), "db: sqlite not connected");
                }
                sqlite3_stmt* stmt = nullptr;
                int rc = sqlite3_prepare_v2(st->db.get(), sql.c_str(), -1, &stmt, nullptr);
                if (rc != SQLITE_OK)
                {
                    if (stmt)
                    {
                        sqlite3_finalize(stmt);
                    }
                    fail_state(*st, "sqlite prepare failed", rc);
                }
                return statement_handle { std::make_shared<sqlite_statement>(stmt, st->serial) };
            });
    }

    net::awaitable<result>
    sqlite_backend::execute_statement(statement_handle h, std::vector<param> const& params)
    {
        auto st = state_;
        co_return co_await run_on_worker(
            st->serial,
            [st, h, &params]() -> result
            {
                if (!st->db)
                {
                    throw db_exception(make_error_code(error::not_initialized), "db: sqlite not connected");
                }
                auto* ws = static_cast<sqlite_statement*>(h.state.get());
                auto* stmt = ws ? ws->stmt : nullptr;
                if (!stmt)
                {
                    throw db_exception(make_error_code(error::not_initialized),
                                       "db: sqlite statement not prepared");
                }

                // 复用语句：先 reset 再清残留绑定（上一次参数多于本次时会残留 NULL 以外的值）。
                int rc = sqlite3_reset(stmt);
                if (rc == SQLITE_OK)
                {
                    rc = sqlite3_clear_bindings(stmt);
                }
                if (rc != SQLITE_OK)
                {
                    fail_state(*st, "sqlite reset failed", rc, stmt);
                }
                bind_params(st->db.get(), stmt, params);

                resultset s;
                rc = collect_statement(st->db.get(), stmt, s);
                if (rc != 0)
                {
                    // 不在此 finalize：句柄归统一层缓存 / close_statement 管理，避免双重释放
                    fail_state(*st, "sqlite step failed", rc, stmt);
                }

                std::vector<resultset> sets;
                sets.push_back(std::move(s));
                return make_result(std::move(sets));
            });
    }

    net::awaitable<void>
    sqlite_backend::close_statement(statement_handle h) noexcept
    {
        if (!h.state)
        {
            co_return;
        }
        // 持有句柄副本，保证投递期间（即使调用方取消）语句对象存活。
        auto state = h.state;
        auto* ws = static_cast<sqlite_statement*>(state.get());
        auto serial = ws->serial;
        try
        {
            co_await run_on_worker(serial,
                                   [state]()
                                   {
                                       auto* holder = static_cast<sqlite_statement*>(state.get());
                                       if (auto* raw = holder->release())
                                       {
                                           sqlite3_finalize(raw);
                                       }
                                   });
        }
        catch (...)
        {
            // co_spawn 取消等异常路径：保留给句柄析构器投递 finalize。
        }
        h.state.reset();
        co_return;
    }

    net::awaitable<void>
    sqlite_backend::begin()
    {
        co_await execute("BEGIN");
        co_return;
    }

    net::awaitable<void>
    sqlite_backend::commit()
    {
        co_await execute("COMMIT");
        co_return;
    }

    net::awaitable<void>
    sqlite_backend::rollback()
    {
        co_await execute("ROLLBACK");
        co_return;
    }

    void
    register_sqlite_backend()
    {
        register_backend("sqlite",
                         [](net::any_io_executor ex, options const& opts) -> std::unique_ptr<backend>
                         {
                             (void)ex;
                             sqlite_config cfg;
                             cfg.path = opts.get_or("db", opts.get_or("path", cfg.path));
                             if (auto bt = opts.as_int("busy_timeout"))
                             {
                                 cfg.busy_timeout = std::chrono::milliseconds(*bt < 0 ? 0 : *bt);
                             }
                             return std::make_unique<sqlite_backend>(std::move(cfg));
                         });
    }

} // namespace httplib::db::detail
#endif // HTTPLIB_ENABLED_DATABASE_SQLITE
