#pragma once

#include "httplib/db/options.hpp"
#include <cstddef>
#include <string>

namespace httplib::db
{

    /**
     * \brief ODBC 连接配置（`"odbc"` 后端）。
     * \details
     * 通过连接串 `connect(ex, "odbc", "...")` / \ref make_pool 使用，
     * 也可用 \c to_connection_string() 把本结构转成等价连接串。连接串支持的键如下：
     * \n
     * - `connection_string`：完整 ODBC 连接串（`Driver={...};Server=...;...`），默认空；
     * - `dsn`：数据源名（与 `connection_string` 二选一，优先用连接串），默认空；
     * - `uid`：用户名（DSN 方式时可选），默认空；
     * - `pwd`：密码（DSN 方式时可选），默认空；
     * - `max_cached_statements`：prepared statement 缓存上限（由统一层 session 管理），默认 `64`。
     * \n
     * 例（SQL Server）：`"connection_string=Driver={ODBC Driver 17 for SQL
     * Server};Server=localhost;Database=test;Trusted_Connection=yes;"`
     */
    struct odbc_config
    {
        /// 完整 ODBC 连接串（`Driver={...};Server=...;Database=...;...`）。
        std::string connection_string;
        /// DSN 数据源名（与 connection_string 二选一）。
        std::string dsn;
        /// DSN 方式登录用户名（可为空）。
        std::string user;
        /// DSN 方式登录密码（可为空）。
        std::string password;
        /// prepared statement 缓存上限（0 表示不缓存）。
        size_t max_cached_statements = 64;

        /// 转成等价的后端连接选项（供字符串连接 API 复用）。
        options
        to_options() const
        {
            options o;
            if (!connection_string.empty())
            {
                o.set("connection_string", connection_string);
            }
            if (!dsn.empty())
            {
                o.set("dsn", dsn);
            }
            if (!user.empty())
            {
                o.set("uid", user);
            }
            if (!password.empty())
            {
                o.set("pwd", password);
            }
            o.set("max_cached_statements", std::to_string(max_cached_statements));
            return o;
        }

        /// 转成等价连接串（供字符串连接 API 复用）。
        std::string
        to_connection_string() const
        {
            return to_options().to_connection_string();
        }
    };

} // namespace httplib::db
