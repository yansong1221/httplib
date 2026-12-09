#pragma once

#include <string_view>

namespace httplib::db::detail
{

    // 后端错误 → 可重试语义的纯函数分类器。
    // 放在头里是为了让测试直接覆盖判定边界，而不必拉起真实数据库。

    /// SQL 标准 / ODBC：SQLSTATE 40001 = 序列化失败（死锁）。
    constexpr bool
    sqlstate_is_deadlock(std::string_view state) noexcept
    {
        return state == "40001";
    }

    /// SQL Server 锁等待超时（native 1205）。多数驱动同时报 SQLSTATE 40001，
    /// 因此必须先判 native 再判 SQLSTATE，否则会被当成死锁。
    constexpr bool
    sqlstate_is_lock_timeout(std::string_view state, long native) noexcept
    {
        (void)state;
        return native == 1205;
    }

    /// Azure SQL 的瞬态服务错误：语句是否生效未知，语义等同连接中断。
    constexpr bool
    sqlstate_is_transient_disconnect(long native) noexcept
    {
        switch (native)
        {
            case 40197: // 服务正在处理错误
            case 40501: // 服务忙
            case 40613: // 数据库暂不可用
            case 10928: // 资源上限
            case 10929: // 最小资源保证
                return true;
            default:
                return false;
        }
    }

    /// SQLite 主返回码：SQLITE_BUSY(5) / SQLITE_LOCKED(6)。
    /// 扩展码（如 SQLITE_BUSY_SNAPSHOT = 517）必须掩码取低 8 位。
    constexpr bool
    sqlite_is_deadlock(int rc) noexcept
    {
        int const primary = rc & 0xFF;
        return primary == 5 || primary == 6;
    }

} // namespace httplib::db::detail
