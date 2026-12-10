#pragma once
/// \file
/// \brief ODBC 诊断取数与非成功即抛的统一检查。
/// \details
/// 这里只做三件事：取驱动错误文本、取首条诊断记录、非成功即抛 \c db_exception。
/// 它不认识错误分类 —— 失败码到 \ref db::error 的归因由各后端自己的 \c error_classify 决定，
/// 因此本头既不依赖 \c odbc_backend，也不做 SQL Server 方言判断。

#include "httplib/config.hpp"
#ifdef HTTPLIB_ENABLED_DATABASE_ODBC

// ODBC 头在 Windows 上必须先见到 <windows.h>（sqltypes.h 依赖 INT64 等 Win32 类型），
// 顺序颠倒会让 SQLLEN / SQLULEN 变成语法错误。
#ifdef _WIN32
#include <windows.h>
#endif
#include <sql.h>
#include <string>
#include <string_view>

namespace httplib::db::detail
{

    /// 取 ODBC 错误文本（首条诊断记录），供异常消息使用。
    std::string odbc_error_text(SQLHANDLE handle, SQLSMALLINT handle_type);

    /// 首条诊断记录：SQLSTATE + native code；取不到时 state 为空串、native 为 0。
    struct odbc_diag_state
    {
        char state[6] = {};
        SQLINTEGER native = 0;
    };

    /// 取首条诊断记录（SQLSTATE + native code）。
    odbc_diag_state odbc_first_diag(SQLHANDLE handle, SQLSMALLINT handle_type);

    /// 非 \c SQL_SUCCESS / \c SQL_SUCCESS_WITH_INFO 即抛 \c db_exception（附驱动错误文本）。
    void check_ok(SQLRETURN rc, SQLHANDLE handle, SQLSMALLINT handle_type, std::string_view what);

} // namespace httplib::db::detail
#endif // HTTPLIB_ENABLED_DATABASE_ODBC
