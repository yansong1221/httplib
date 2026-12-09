#pragma once

#include <string_view>

namespace httplib::db::detail
{
    // ODBC / SQL Server 诊断码 → 可重试语义。纯函数，放在后端自己的目录里，
    // 不依赖 sql.h，测试可以直接覆盖判定边界。

    /// SQL Server 死锁牺牲者（native 1205）：服务端已回滚整个事务，可安全重跑。
    /// \warning 别和 MySQL 的编号搞混：MySQL 1213 才是死锁，1205 是锁等待超时。
    constexpr bool
    odbc_is_deadlock(long native) noexcept
    {
        return native == 1205;
    }

    /// SQL Server 锁等待超时（native 1222）：只取消该语句，事务仍然开着，需要显式清理。
    /// 1222 一般也带 SQLSTATE 40001，所以调用方必须先判锁超时再判序列化失败。
    constexpr bool
    odbc_is_lock_timeout(long native) noexcept
    {
        return native == 1222;
    }

    /// SQL 标准序列化失败（SQLSTATE 40001，如快照隔离冲突）：服务端已回滚，可安全重跑。
    constexpr bool
    odbc_is_serialization_failure(std::string_view state) noexcept
    {
        return state == "40001";
    }

    /// Azure SQL 的瞬态服务错误：语句是否生效未知，语义等同连接中断。
    constexpr bool
    odbc_is_transient_disconnect(long native) noexcept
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
} // namespace httplib::db::detail
