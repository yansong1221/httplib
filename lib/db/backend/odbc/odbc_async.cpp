#include "odbc_async.hpp"
#ifdef HTTPLIB_ENABLED_DATABASE_ODBC
#ifdef _WIN32
#include <windows.h>
#else
#include <dlfcn.h>
#endif

namespace httplib::db::detail
{

    SQLCompleteAsync_fn
    load_SQLCompleteAsync()
    {
        static SQLCompleteAsync_fn fn = reinterpret_cast<SQLCompleteAsync_fn>(
#ifdef _WIN32
            GetProcAddress(GetModuleHandleW(L"odbc32"), "SQLCompleteAsync")
#else
            dlsym(RTLD_DEFAULT, "SQLCompleteAsync")
#endif
        );
        return fn;
    }

    SQLRETURN
    call_SQLCompleteAsync(SQLSMALLINT handle_type, SQLHANDLE handle, SQLRETURN* ret)
    {
        auto fn = load_SQLCompleteAsync();
        return fn ? fn(handle_type, handle, ret) : SQL_ERROR;
    }

} // namespace httplib::db::detail
#endif // HTTPLIB_ENABLED_DATABASE_ODBC
