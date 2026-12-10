#include "odbc_diag.hpp"
#ifdef HTTPLIB_ENABLED_DATABASE_ODBC

#include "httplib/db/error.hpp"
#include <algorithm>
#include <string>

namespace httplib::db::detail
{

    // 获取 ODBC 错误文本（首个诊断记录），供异常消息使用。
    std::string
    odbc_error_text(SQLHANDLE handle, SQLSMALLINT handle_type)
    {
        SQLCHAR state[6] = {};
        SQLCHAR msg[1024] = {};
        SQLSMALLINT msg_len = 0;
        SQLINTEGER native = 0;
        SQLGetDiagRec(handle_type, handle, 1, state, &native, msg, static_cast<SQLSMALLINT>(sizeof(msg)), &msg_len);
        // msg_len 是"完整消息长度"，某些驱动会报告超过缓冲的实际长度；
        // 必须钳制到缓冲大小，否则 std::string(msg, msg_len) 栈越界读。
        auto len = static_cast<size_t>(std::min<SQLSMALLINT>(msg_len, static_cast<SQLSMALLINT>(sizeof(msg) - 1)));
        return std::string("odbc error [") + reinterpret_cast<char*>(state) + "] "
               + std::string(reinterpret_cast<char*>(msg), len) + " (native " + std::to_string(native) + ")";
    }

    odbc_diag_state
    odbc_first_diag(SQLHANDLE handle, SQLSMALLINT handle_type)
    {
        odbc_diag_state d;
        SQLGetDiagRec(handle_type, handle, 1, reinterpret_cast<SQLCHAR*>(d.state), &d.native, nullptr, 0, nullptr);
        return d;
    }

    void
    check_ok(SQLRETURN rc, SQLHANDLE handle, SQLSMALLINT handle_type, std::string_view what)
    {
        if (rc != SQL_SUCCESS && rc != SQL_SUCCESS_WITH_INFO)
        {
            throw db_exception(boost::system::error_code {},
                               "db: " + std::string(what) + ": " + odbc_error_text(handle, handle_type));
        }
    }

} // namespace httplib::db::detail
#endif // HTTPLIB_ENABLED_DATABASE_ODBC
