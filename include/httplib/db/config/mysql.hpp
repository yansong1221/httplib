#pragma once

#include "httplib/db/options.hpp"
#include <cstddef>
#include <cstdint>
#include <string>

namespace httplib::db
{

    /**
     * \brief MySQL 连接配置（`"mysql"` 后端）。
     * \details
     * 通过连接串 `connect(ex, "mysql", "...")` / \ref make_pool 使用，
     * 也可用 \c to_connection_string() 把本结构转成等价连接串。连接串支持的键如下：
     * \n
     * - `host`：服务器地址，默认 `127.0.0.1`；
     * - `port`：端口，默认 `3306`；
     * - `user`：用户名，默认空；
     * - `password`：密码，默认空；
     * - `db` / `database`：连接后默认使用的数据库（可为空），默认空；
     * - `charset`：连接字符集（连接后执行 `SET NAMES`），默认 `utf8mb4`；
     * - `time_zone`：会话时区（连接后执行 `SET time_zone`），固定偏移如 `+08:00`；
     *   为空表示不覆盖，沿用服务器默认会话时区（与 mysql 客户端行为一致），默认空；
     * - `ssl`：是否使用 SSL，`1/true/yes/on` 或 `0/false/no/off`，默认 `0`；
     * - `max_cached_statements`：prepared statement 缓存上限（由统一层 session 管理），`0` 表示不缓存，默认 `64`。
     * \n
     * 例：`"host=127.0.0.1 port=3306 user=root password=123456 db=main time_zone=+08:00"`
     */
    struct mysql_config
    {
        std::string host = "127.0.0.1";
        uint16_t port = 3306;
        std::string user;
        std::string password;
        /// 连接后默认使用的数据库（可为空）。
        std::string database;
        /// 连接字符集（连接后执行 `SET NAMES`）。
        std::string charset = "utf8mb4";
        /// 会话时区（连接后执行 `SET time_zone`），固定偏移如 `"+08:00"`。
        /// 为空表示不覆盖，沿用服务器默认会话时区（与 mysql 客户端行为一致）。
        std::string time_zone;
        /// 是否使用 SSL。
        bool ssl = false;
        /// prepared statement 缓存上限（0 表示不缓存）。
        size_t max_cached_statements = 64;

        /// 转成等价的后端连接选项（供字符串连接 API 复用）。
        options
        to_options() const
        {
            options o;
            o.set("host", host);
            o.set("port", std::to_string(port));
            o.set("user", user);
            o.set("password", password);
            o.set("db", database);
            o.set("charset", charset);
            o.set("time_zone", time_zone);
            o.set("ssl", ssl ? "1" : "0");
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
