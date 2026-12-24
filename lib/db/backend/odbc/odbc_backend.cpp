#include "httplib/db/error.hpp"
#include "httplib/forward.hpp"
#ifdef HTTPLIB_ENABLED_DATABASE_ODBC
#include "db/dialect/registry.hpp"
#include "db/value/result_impl.hpp"
#include "error_classify.hpp"
#include "odbc_async.hpp"
#include "odbc_backend.hpp"
#include "odbc_convert.hpp"
#include "odbc_diag.hpp"
#include <sql.h>
#include <sqlext.h>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace httplib::db::detail
{

    static SQLHSTMT
    alloc_statement(SQLHDBC dbc)
    {
        SQLHSTMT stmt = nullptr;
        SQLRETURN rc = SQLAllocHandle(SQL_HANDLE_STMT, dbc, &stmt);
        check_ok(rc, dbc, SQL_HANDLE_DBC, "odbc alloc statement");
        return stmt;
    }

    void
    odbc_backend::check_ok(SQLRETURN rc, SQLHANDLE handle, SQLSMALLINT handle_type, std::string_view what)
    {
        if (rc == SQL_SUCCESS || rc == SQL_SUCCESS_WITH_INFO)
        {
            return;
        }

        // 诊断码 → 统一语义码：连接类标记失效，其余供调用点决定是否重试。
        auto const diag = odbc_first_diag(handle, handle_type);
        boost::system::error_code code;
        switch (odbc_classify(diag.state, diag.native, is_sql_server_))
        {
            case odbc_failure::connection_lost:
                live_ = false;
                code = make_error_code(error::connection_lost);
                break;
            case odbc_failure::lock_timeout:
                code = make_error_code(error::lock_timeout);
                break;
            case odbc_failure::deadlock:
                code = make_error_code(error::deadlock);
                break;
            case odbc_failure::none:
                break;
        }

        throw db_exception(code, "db: " + std::string(what) + ": " + odbc_error_text(handle, handle_type));
    }

    odbc_backend::odbc_backend(net::any_io_executor ex, odbc_config cfg) : ex_(std::move(ex)), cfg_(std::move(cfg))
    {
        conn_waiter_.open(ex_);
    }

    odbc_backend::~odbc_backend()
    {
        conn_waiter_.close();
        disconnect();
    }

    void
    odbc_backend::disconnect() noexcept
    {
        if (dbc_)
        {
            // 关闭连接级异步，使 SQLDisconnect 同步完成（析构/重连路径无法 co_await）。
            disable_dbc_async();
            SQLDisconnect(static_cast<SQLHDBC>(dbc_));
            SQLFreeHandle(SQL_HANDLE_DBC, dbc_);
            dbc_ = nullptr;
        }
        if (env_)
        {
            SQLFreeHandle(SQL_HANDLE_ENV, env_);
            env_ = nullptr;
        }
    }

    void
    odbc_backend::enable_dbc_async()
    {
#ifdef _WIN32
        if (!load_SQLCompleteAsync())
        {
            return;
        }
        SQLRETURN rc = SQLSetConnectAttr(dbc_,
                                         SQL_ATTR_ASYNC_DBC_FUNCTIONS_ENABLE,
                                         reinterpret_cast<SQLPOINTER>(SQL_ASYNC_ENABLE_ON),
                                         SQL_IS_INTEGER);
        check_ok(rc, dbc_, SQL_HANDLE_DBC, "odbc enable dbc async");
        rc = SQLSetConnectAttr(dbc_, SQL_ATTR_ASYNC_DBC_EVENT, conn_waiter_.native_event(), SQL_IS_POINTER);
        check_ok(rc, dbc_, SQL_HANDLE_DBC, "odbc set dbc event");
#endif
    }

    void
    odbc_backend::disable_dbc_async() noexcept
    {
#ifdef _WIN32
        if (!load_SQLCompleteAsync())
        {
            return;
        }
        SQLSetConnectAttr(dbc_,
                          SQL_ATTR_ASYNC_DBC_FUNCTIONS_ENABLE,
                          reinterpret_cast<SQLPOINTER>(SQL_ASYNC_ENABLE_OFF),
                          SQL_IS_INTEGER);
#endif
    }

    void
    odbc_backend::enable_stmt_async(odbc_stmt& s)
    {
#ifdef _WIN32
        if (!load_SQLCompleteAsync())
        {
            return;
        }
        SQLRETURN rc = SQLSetStmtAttr(s.stmt,
                                      SQL_ATTR_ASYNC_ENABLE,
                                      reinterpret_cast<SQLPOINTER>(SQL_ASYNC_ENABLE_ON),
                                      SQL_IS_INTEGER);
        check_ok(rc, s.stmt, SQL_HANDLE_STMT, "odbc enable stmt async");
        rc = SQLSetStmtAttr(s.stmt, SQL_ATTR_ASYNC_STMT_EVENT, s.waiter.native_event(), SQL_IS_POINTER);
        check_ok(rc, s.stmt, SQL_HANDLE_STMT, "odbc set stmt event");
#else
        (void)s;
#endif
    }

    void
    odbc_backend::free_stmt(odbc_stmt& s) noexcept
    {
        s.waiter.close();
        if (s.stmt)
        {
            SQLFreeHandle(SQL_HANDLE_STMT, s.stmt);
            s.stmt = nullptr;
        }
    }

    std::unique_ptr<odbc_backend::odbc_stmt>
    odbc_backend::new_stmt()
    {
        auto s = std::make_unique<odbc_stmt>();
        s->stmt = alloc_statement(static_cast<SQLHDBC>(dbc_));

        // 等待器始终创建：read_all/read_field 会无条件解引用 s.waiter。
        // 但仅 ODBC 3.8+ 才把异步属性（SQL_ATTR_ASYNC_ENABLE / SQL_ATTR_ASYNC_STMT_EVENT）挂上去；
        // 无 SQLCompleteAsync（Win7 / Unix）保持同步，SQLFetch/SQLExecute 直接阻塞返回，stmt_async 的 while 不会触发。
        try
        {
            s->waiter.open(ex_);
        }
        catch (...)
        {
            SQLFreeHandle(SQL_HANDLE_STMT, s->stmt);
            throw;
        }

        enable_stmt_async(*s);

        return s;
    }

    net::awaitable<SQLRETURN>
    odbc_backend::stmt_async(odbc_stmt& s, std::function<SQLRETURN()> fn)
    {
        SQLRETURN rc = fn();
        while (rc == SQL_STILL_EXECUTING)
        {
            co_await s.waiter.wait();
            SQLRETURN r = SQL_SUCCESS;
            call_SQLCompleteAsync(SQL_HANDLE_STMT, s.stmt, &r);
            rc = r;
        }
        co_return rc;
    }

    net::awaitable<SQLRETURN>
    odbc_backend::conn_async(std::function<SQLRETURN()> fn)
    {
        SQLRETURN rc = fn();
        while (rc == SQL_STILL_EXECUTING)
        {
            co_await conn_waiter_.wait();
            SQLRETURN r = SQL_SUCCESS;
            call_SQLCompleteAsync(SQL_HANDLE_DBC, static_cast<SQLHDBC>(dbc_), &r);
            rc = r;
        }
        co_return rc;
    }

    net::awaitable<void>
    odbc_backend::connect()
    {
        SQLRETURN rc = SQLAllocHandle(SQL_HANDLE_ENV, SQL_NULL_HANDLE, &env_);
        check_ok(rc, env_, SQL_HANDLE_ENV, "odbc alloc env");

        // Win7 的 odbc32.dll 是 ODBC 3.52：没有 SQLCompleteAsync 导出，也不认识 SQL_OV_ODBC3_80。
        // 据此判定能否走 3.8 异步通知：能 → 3.80 + 异步；不能 → 回退 3.52 同步执行（对齐 SOCI）。
        rc = SQLSetEnvAttr(env_,
                           SQL_ATTR_ODBC_VERSION,
                           reinterpret_cast<SQLPOINTER>(
                               static_cast<SQLULEN>(load_SQLCompleteAsync() ? SQL_OV_ODBC3_80 : SQL_OV_ODBC3)),
                           0);
        check_ok(rc, env_, SQL_HANDLE_ENV, "odbc set version");

        rc = SQLAllocHandle(SQL_HANDLE_DBC, env_, &dbc_);
        check_ok(rc, dbc_, SQL_HANDLE_DBC, "odbc alloc dbc");

        // 连接级异步通知：函数执行置 ON，事件关联连接（仅 ODBC 3.8+ 支持，否则 no-op）。
        enable_dbc_async();

        if (!cfg_.connection_string.empty())
        {
            SQLCHAR out[1024] = {};
            SQLSMALLINT out_len = 0;
            std::string cs(cfg_.connection_string);
            rc = co_await conn_async(
                [&]
                {
                    return SQLDriverConnect(dbc_,
                                            nullptr,
                                            reinterpret_cast<SQLCHAR*>(cs.data()),
                                            static_cast<SQLSMALLINT>(cs.size()),
                                            out,
                                            static_cast<SQLSMALLINT>(sizeof(out)),
                                            &out_len,
                                            SQL_DRIVER_NOPROMPT);
                });
            check_ok(rc, dbc_, SQL_HANDLE_DBC, "odbc connect (connection string)");
        }
        else
        {
            std::string dsn(cfg_.dsn);
            std::string user(cfg_.user);
            std::string pwd(cfg_.password);
            rc = co_await conn_async(
                [&]
                {
                    return SQLConnect(dbc_,
                                      reinterpret_cast<SQLCHAR*>(dsn.data()),
                                      static_cast<SQLSMALLINT>(dsn.size()),
                                      reinterpret_cast<SQLCHAR*>(user.data()),
                                      static_cast<SQLSMALLINT>(user.size()),
                                      reinterpret_cast<SQLCHAR*>(pwd.data()),
                                      static_cast<SQLSMALLINT>(pwd.size()));
                });
            check_ok(rc, dbc_, SQL_HANDLE_DBC, "odbc connect (dsn)");
        }
        // 检测目标 DBMS：决定 TIME 绑定用 SQL Server 专有的 SQL_SS_TIME2 还是通用 SQL_TYPE_TIME。
        SQLCHAR dbms[64] = {};
        SQLSMALLINT dbms_len = 0;
        rc = SQLGetInfo(dbc_, SQL_DBMS_NAME, dbms, static_cast<SQLSMALLINT>(sizeof(dbms)), &dbms_len);
        if (rc == SQL_SUCCESS || rc == SQL_SUCCESS_WITH_INFO)
        {
            std::string name(reinterpret_cast<char*>(dbms), static_cast<size_t>(dbms_len));
            is_sql_server_ = name.find("SQL Server") != std::string::npos;
        }
        live_ = true;
    }

    net::awaitable<void>
    odbc_backend::reconnect()
    {
        disconnect();
        co_await connect();
    }

    net::awaitable<bool>
    odbc_backend::ping()
    {
        if (!dbc_)
        {
            co_return false;
        }
        try
        {
            auto s = new_stmt();
            SQLRETURN rc = co_await stmt_async(*s,
                                               [&]
                                               {
                                                   SQLCHAR sql[] = "SELECT 1";
                                                   return SQLExecDirect(s->stmt, sql, SQL_NTS);
                                               });
            bool ok = rc == SQL_SUCCESS || rc == SQL_SUCCESS_WITH_INFO;
            free_stmt(*s);
            if (!ok)
            {
                live_ = false;
            }
            co_return ok;
        }
        catch (...)
        {
            live_ = false;
            co_return false;
        }
    }

    net::awaitable<result>
    odbc_backend::execute(std::string_view sql)
    {
        if (!dbc_)
        {
            throw db_exception(make_error_code(error::not_initialized), "db: odbc not connected");
        }
        auto s = new_stmt();
        std::string sql_str(sql);
        try
        {
            SQLRETURN rc = co_await stmt_async(*s,
                                               [&]
                                               {
                                                   return SQLExecDirect(s->stmt,
                                                                        reinterpret_cast<SQLCHAR*>(sql_str.data()),
                                                                        static_cast<SQLINTEGER>(sql_str.size()));
                                               });
            check_ok(rc, s->stmt, SQL_HANDLE_STMT, "odbc execute");
            result r = co_await read_all(*s);
            free_stmt(*s);
            co_return r;
        }
        catch (...)
        {
            free_stmt(*s);
            throw;
        }
    }

    net::awaitable<result>
    odbc_backend::read_all(odbc_stmt& s)
    {
        std::vector<resultset> sets;
        while (true)
        {
            resultset rs;
            SQLSMALLINT ncols = 0;
            SQLRETURN rc = SQLNumResultCols(s.stmt, &ncols);
            check_ok(rc, s.stmt, SQL_HANDLE_STMT, "odbc num result cols");

            SQLLEN affected = 0;
            rc = SQLRowCount(s.stmt, &affected);
            if (rc == SQL_SUCCESS || rc == SQL_SUCCESS_WITH_INFO)
            {
                rs.affected = affected > 0 ? static_cast<uint64_t>(affected) : 0;
            }

            if (ncols > 0)
            {
                rs.names.reserve(static_cast<size_t>(ncols));
                rs.types.reserve(static_cast<size_t>(ncols));
                std::vector<SQLSMALLINT> sqltypes;
                sqltypes.reserve(static_cast<size_t>(ncols));
                for (SQLSMALLINT i = 1; i <= ncols; ++i)
                {
                    SQLCHAR name[1024] = {};
                    SQLSMALLINT name_len = 0;
                    SQLSMALLINT sqltype = 0;
                    SQLULEN colsize = 0;
                    SQLSMALLINT dec = 0;
                    SQLSMALLINT nullable = 0;
                    rc = SQLDescribeCol(s.stmt,
                                        i,
                                        name,
                                        static_cast<SQLSMALLINT>(sizeof(name)),
                                        &name_len,
                                        &sqltype,
                                        &colsize,
                                        &dec,
                                        &nullable);
                    check_ok(rc, s.stmt, SQL_HANDLE_STMT, "odbc describe col");
                    // 列名超出固定缓冲：name_len 是完整长度（截断时驱动报 SQL_SUCCESS_WITH_INFO），
                    // 动态分配后重取，避免 std::string(name, name_len) 越界读或元数据丢失。
                    std::vector<SQLCHAR> big;
                    SQLCHAR* name_ptr = name;
                    if (name_len >= static_cast<SQLSMALLINT>(sizeof(name)))
                    {
                        big.resize(static_cast<size_t>(name_len) + 1);
                        name_ptr = big.data();
                        rc = SQLDescribeCol(s.stmt,
                                            i,
                                            name_ptr,
                                            static_cast<SQLSMALLINT>(big.size()),
                                            &name_len,
                                            &sqltype,
                                            &colsize,
                                            &dec,
                                            &nullable);
                        check_ok(rc, s.stmt, SQL_HANDLE_STMT, "odbc describe col (long name)");
                    }
                    rs.names.emplace_back(reinterpret_cast<char*>(name_ptr), static_cast<size_t>(name_len));

                    // 无符号整数列：SQL 整数类型无 unsigned 区分，查列描述符 SQL_DESC_UNSIGNED 判定。
                    SQLLEN unsigned_attr = 0;
                    bool is_unsigned = false;
                    if (sqltype == SQL_TINYINT || sqltype == SQL_SMALLINT || sqltype == SQL_INTEGER
                        || sqltype == SQL_BIGINT)
                    {
                        rc = SQLColAttribute(s.stmt, i, SQL_DESC_UNSIGNED, nullptr, 0, nullptr, &unsigned_attr);
                        is_unsigned = (rc == SQL_SUCCESS || rc == SQL_SUCCESS_WITH_INFO) && unsigned_attr == SQL_TRUE;
                    }
                    rs.types.push_back(map_sql_type(sqltype, is_unsigned));
                    sqltypes.push_back(sqltype);
                }

                while (true)
                {
                    rc = co_await stmt_async(s, [&] { return SQLFetch(s.stmt); });
                    if (rc == SQL_NO_DATA)
                    {
                        break;
                    }
                    check_ok(rc, s.stmt, SQL_HANDLE_STMT, "odbc fetch");
                    std::vector<field> values;
                    values.reserve(static_cast<size_t>(ncols));
                    for (SQLSMALLINT i = 1; i <= ncols; ++i)
                    {
                        values.push_back(co_await read_field(s.stmt,
                                                             s.waiter,
                                                             i,
                                                             rs.types[static_cast<size_t>(i - 1)],
                                                             sqltypes[static_cast<size_t>(i - 1)]));
                    }
                    rs.rows.push_back(std::move(values));
                }
            }
            sets.push_back(std::move(rs));

            rc = co_await stmt_async(s, [&] { return SQLMoreResults(s.stmt); });
            if (rc == SQL_NO_DATA)
            {
                break;
            }
            check_ok(rc, s.stmt, SQL_HANDLE_STMT, "odbc more results");
        }
        co_return make_result(std::move(sets));
    }

    net::awaitable<statement_handle>
    odbc_backend::prepare(std::string_view sql)
    {
        if (!dbc_)
        {
            throw db_exception(make_error_code(error::not_initialized), "db: odbc not connected");
        }
        auto s = new_stmt();
        std::string sql_str(sql);
        try
        {
            SQLRETURN rc = co_await stmt_async(*s,
                                               [&]
                                               {
                                                   return SQLPrepare(s->stmt,
                                                                     reinterpret_cast<SQLCHAR*>(sql_str.data()),
                                                                     static_cast<SQLINTEGER>(sql_str.size()));
                                               });
            check_ok(rc, s->stmt, SQL_HANDLE_STMT, "odbc prepare");
            co_return statement_handle { std::shared_ptr<odbc_stmt>(s.release(),
                                                                    [](odbc_stmt* p)
                                                                    {
                                                                        odbc_backend::free_stmt(*p);
                                                                        delete p;
                                                                    }) };
        }
        catch (...)
        {
            free_stmt(*s);
            throw;
        }
    }

    net::awaitable<result>
    odbc_backend::execute_statement(statement_handle h, std::vector<param> const& params)
    {
        auto* s = static_cast<odbc_stmt*>(h.state.get());
        if (!s || !s->stmt)
        {
            throw db_exception(make_error_code(error::not_initialized), "db: odbc statement not prepared");
        }

        // 复用语句：关闭游标并清除上一轮绑定。
        SQLFreeStmt(s->stmt, SQL_CLOSE);
        SQLFreeStmt(s->stmt, SQL_RESET_PARAMS);

        std::vector<odbc_bind> binds;
        binds.reserve(params.size());
        for (auto const& p : params)
        {
            binds.push_back(make_bind(p, is_sql_server_));
        }
        for (size_t i = 0; i < binds.size(); ++i)
        {
            SQLRETURN rc = SQLBindParameter(s->stmt,
                                            static_cast<SQLUSMALLINT>(i + 1),
                                            SQL_PARAM_INPUT,
                                            binds[i].ctype,
                                            binds[i].sqltype,
                                            binds[i].colsize,
                                            binds[i].dec,
                                            binds[i].ptr(),
                                            binds[i].len,
                                            &binds[i].ind);
            check_ok(rc, s->stmt, SQL_HANDLE_STMT, "odbc bind parameter");
        }
        SQLRETURN rc = co_await stmt_async(*s, [&] { return SQLExecute(s->stmt); });
        check_ok(rc, s->stmt, SQL_HANDLE_STMT, "odbc execute statement");
        co_return co_await read_all(*s);
    }

    net::awaitable<void>
    odbc_backend::close_statement(statement_handle h) noexcept
    {
        h.state.reset(); // 自定义 deleter：free_stmt + delete
        co_return;
    }

    net::awaitable<void>
    odbc_backend::begin()
    {
        SQLRETURN rc = co_await conn_async(
            [&]
            {
                return SQLSetConnectAttr(static_cast<SQLHDBC>(dbc_),
                                         SQL_ATTR_AUTOCOMMIT,
                                         reinterpret_cast<SQLPOINTER>(SQL_AUTOCOMMIT_OFF),
                                         SQL_IS_UINTEGER);
            });
        check_ok(rc, dbc_, SQL_HANDLE_DBC, "odbc begin");
    }

    net::awaitable<void>
    odbc_backend::commit()
    {
        SQLRETURN rc
            = co_await conn_async([&] { return SQLEndTran(SQL_HANDLE_DBC, static_cast<SQLHDBC>(dbc_), SQL_COMMIT); });
        check_ok(rc, dbc_, SQL_HANDLE_DBC, "odbc commit");
        rc = co_await conn_async(
            [&]
            {
                return SQLSetConnectAttr(static_cast<SQLHDBC>(dbc_),
                                         SQL_ATTR_AUTOCOMMIT,
                                         reinterpret_cast<SQLPOINTER>(SQL_AUTOCOMMIT_ON),
                                         SQL_IS_UINTEGER);
            });
        check_ok(rc, dbc_, SQL_HANDLE_DBC, "odbc autocommit restore");
    }

    net::awaitable<void>
    odbc_backend::rollback()
    {
        SQLRETURN rc
            = co_await conn_async([&] { return SQLEndTran(SQL_HANDLE_DBC, static_cast<SQLHDBC>(dbc_), SQL_ROLLBACK); });
        check_ok(rc, dbc_, SQL_HANDLE_DBC, "odbc rollback");
        rc = co_await conn_async(
            [&]
            {
                return SQLSetConnectAttr(static_cast<SQLHDBC>(dbc_),
                                         SQL_ATTR_AUTOCOMMIT,
                                         reinterpret_cast<SQLPOINTER>(SQL_AUTOCOMMIT_ON),
                                         SQL_IS_UINTEGER);
            });
        check_ok(rc, dbc_, SQL_HANDLE_DBC, "odbc autocommit restore");
    }

    void
    register_odbc_backend()
    {
        register_backend("odbc",
                         [](net::any_io_executor ex, options const& opts) -> std::unique_ptr<backend>
                         {
                             odbc_config cfg;
                             cfg.connection_string = opts.get_or("connection_string", cfg.connection_string);
                             cfg.dsn = opts.get_or("dsn", cfg.dsn);
                             cfg.user = opts.get_or("uid", cfg.user);
                             cfg.password = opts.get_or("pwd", cfg.password);
                             return std::make_unique<odbc_backend>(std::move(ex), std::move(cfg));
                         });
    }

} // namespace httplib::db::detail
#endif // HTTPLIB_ENABLED_DATABASE_ODBC
