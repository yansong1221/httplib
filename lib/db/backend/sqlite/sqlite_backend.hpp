#pragma once
#include "httplib/db/config.hpp"
#include "httplib/forward.hpp"
#ifdef HTTPLIB_ENABLED_DATABASE_SQLITE

#include "db/dialect/backend.hpp"
#include <memory>
#include <string>

struct sqlite3;
struct sqlite3_stmt;

namespace httplib::db::detail
{

    /// SQLite 方言：`LIMIT ? OFFSET ?` 分页、`ON CONFLICT DO UPDATE` upsert。
    dialect const& sqlite_sql_dialect();

    /// sqlite3 连接句柄释放器：close_v2 僵尸化（有未 finalize 语句也不失败，
    /// 连接在最后一条语句 finalize 后自动释放）。operator() 定义在实现文件（依赖 sqlite3.h）。
    struct sqlite3_deleter
    {
        void operator()(sqlite3* p) const noexcept;
    };

    struct sqlite_backend_state;

    /// SQLite 后端：连接绑定到共享 net::thread_pool 上的独立 strand，
    /// 所有 sqlite3 调用和语句 finalize 都在该 strand 上串行执行，不阻塞调用方 io 线程。
    class sqlite_backend : public backend
    {
      public:
        explicit sqlite_backend(sqlite_config cfg);
        ~sqlite_backend() override;

        net::awaitable<void> connect() override;
        net::awaitable<void> reconnect() override;
        net::awaitable<bool> ping() override;
        bool alive() const override;

        dialect const&
        sql_dialect() const override
        {
            return sqlite_sql_dialect();
        }

        net::awaitable<result> execute(std::string_view sql) override;
        net::awaitable<statement_handle> prepare(std::string_view sql) override;
        net::awaitable<result> execute_statement(statement_handle h, std::vector<param> const& params) override;
        net::awaitable<void> close_statement(statement_handle h) noexcept override;

        net::awaitable<void> begin() override;
        net::awaitable<void> commit() override;
        net::awaitable<void> rollback() override;

      private:
        std::shared_ptr<sqlite_backend_state> state_;
    };

} // namespace httplib::db::detail
#endif // HTTPLIB_ENABLED_DATABASE_SQLITE
