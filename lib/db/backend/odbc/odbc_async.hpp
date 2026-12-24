#pragma once
/// \file
/// \brief ODBC 异步等待原语：3.8 通知式异步的事件对象与 SQLCompleteAsync 动态加载。
/// \details
/// Windows 用 Win32 auto-reset 事件配合 asio 的 \c windows::object_handle 等待驱动信号；
/// 其它平台没有 3.8 异步通知，等待退化为空操作（调用方按同步执行路径收口）。
/// \c SQLCompleteAsync 在 Win7 的 odbc32.dll（ODBC 3.52）与 unixODBC/iODBC 上都不存在，
/// 因此一律运行期动态解析，缺失时返回 \c nullptr，调用方据此决定能否走异步路径。

#include "httplib/db/error.hpp"
#include "httplib/forward.hpp"
#ifdef HTTPLIB_ENABLED_DATABASE_ODBC

#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/awaitable.hpp>
#include <boost/asio/use_awaitable.hpp>
#ifdef _WIN32
#include <boost/asio/windows/object_handle.hpp>
#include <windows.h>
#endif
#include <memory>
#include <sql.h>

namespace httplib::db::detail
{

    /// 异步通知等待器。
    /// Windows：Win32 auto-reset 事件 + asio \c windows::object_handle，驱动信号事件后恢复协程；
    /// 其它平台：ODBC 3.8 异步通知基本无驱动实现（unixODBC/iODBC 缺 SQLCompleteAsync），
    /// 走同步回退，\c wait() 永不 await（同步 ODBC 调用直接返回，不会出现 SQL_STILL_EXECUTING）。
    struct async_waiter
    {
#ifdef _WIN32
        void* event = nullptr; ///< HANDLE
        std::unique_ptr<net::windows::object_handle> obj;

        void
        open(net::any_io_executor const& ex)
        {
            event = CreateEvent(nullptr, FALSE, FALSE, nullptr); // auto-reset, 初始非信号态
            if (!event)
            {
                throw db_exception(boost::system::error_code {}, "db: odbc create event failed");
            }
            obj = std::make_unique<net::windows::object_handle>(ex, static_cast<HANDLE>(event));
        }
        void
        close() noexcept
        {
            obj.reset(); // destroys object_handle, closes the HANDLE
            event = nullptr;
        }
        HANDLE
        native_event() const noexcept { return static_cast<HANDLE>(event); }
        net::awaitable<void>
        wait()
        {
            co_await obj->async_wait(net::use_awaitable);
        }
#else
        void
        open(net::any_io_executor const&)
        {
        }
        void
        close() noexcept
        {
        }
        net::awaitable<void>
        wait()
        {
            co_return;
        }
#endif
    };

/// \c SQLCompleteAsync 的强类型函数指针。
using SQLCompleteAsync_fn = SQLRETURN(SQL_API*)(SQLSMALLINT, SQLHANDLE, SQLRETURN*);

/// 运行期解析 \c SQLCompleteAsync；本机没有该符号时返回 \c nullptr。
SQLCompleteAsync_fn load_SQLCompleteAsync();

/// 调用 \c SQLCompleteAsync；符号缺失时返回 \c SQL_ERROR，由调用方按普通失败处理。
SQLRETURN call_SQLCompleteAsync(SQLSMALLINT handle_type, SQLHANDLE handle, SQLRETURN* ret);

    template <typename F>
    net::awaitable<SQLRETURN>
    odbc_async(SQLHANDLE handle, SQLSMALLINT handle_type, async_waiter& obj, F&& fn)
    {
        SQLRETURN rc = fn();
        while (rc == SQL_STILL_EXECUTING)
        {
            co_await obj.wait();
            SQLRETURN r = SQL_SUCCESS;
            call_SQLCompleteAsync(handle_type, handle, &r);
            rc = r;
        }
        co_return rc;
    }

} // namespace httplib::db::detail
#endif // HTTPLIB_ENABLED_DATABASE_ODBC
