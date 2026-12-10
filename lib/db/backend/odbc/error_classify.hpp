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

    /// 诊断结果 → 可重试语义。
    enum class odbc_failure
    {
        none,
        connection_lost,
        lock_timeout,
        deadlock,
    };

    /// 组合判定。
    /// \details SQLSTATE `08xxx` 与 `40001` 是 SQL 标准码，任何驱动都适用；
    /// 1205 / 1222 与 Azure 瞬态码是 **SQL Server 专有编号**，只有确认目标 DBMS 是
    /// SQL Server 时才启用。否则其它驱动（如 MySQL 的 1205=锁等待超时）会被按
    /// SQL Server 语义误判成可重试的死锁。
    constexpr odbc_failure
    odbc_classify(std::string_view state, long native, bool is_sql_server) noexcept
    {
        if (state.size() >= 2 && state[0] == '0' && state[1] == '8')
        {
            return odbc_failure::connection_lost;
        }
        if (!is_sql_server)
        {
            return odbc_is_serialization_failure(state) ? odbc_failure::deadlock : odbc_failure::none;
        }
        if (odbc_is_transient_disconnect(native))
        {
            return odbc_failure::connection_lost;
        }
        if (odbc_is_lock_timeout(native))
        {
            return odbc_failure::lock_timeout;
        }
        if (odbc_is_deadlock(native) || odbc_is_serialization_failure(state))
        {
            return odbc_failure::deadlock;
        }
        return odbc_failure::none;
    }
} // namespace httplib::db::detail
