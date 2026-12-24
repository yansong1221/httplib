#pragma once
/// \file
/// \brief SQLite 值编解码与结果收集：参数绑定、错误消息、列类型识别与结果集填充。

#include "httplib/db/sql/param.hpp"
#ifdef HTTPLIB_ENABLED_DATABASE_SQLITE

#include <string>
#include <string_view>
#include <vector>

struct sqlite3;
struct sqlite3_stmt;

namespace httplib::db::detail
{
    struct resultset;

    /// 统一错误消息：连接 errmsg + sqlite 错误码 +（语句可用时）展开绑定参数后的 SQL。
    std::string sqlite_error_msg(sqlite3* db, int rc, std::string_view what, sqlite3_stmt* stmt = nullptr);

    /// 把公开参数绑定到 sqlite3_stmt（从 1 开始编号）；失败抛 db_exception。
    void bind_params(sqlite3* db, sqlite3_stmt* stmt, std::vector<param> const& params);

    /// 执行并收集一条已 prepare/绑定语句的全部行；返回 SQLITE_DONE 对应的 0 或出错返回码。
    int collect_statement(sqlite3* db, sqlite3_stmt* stmt, resultset& s);

} // namespace httplib::db::detail
#endif // HTTPLIB_ENABLED_DATABASE_SQLITE
