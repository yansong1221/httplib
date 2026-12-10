#pragma once

namespace httplib::db::detail
{
    // SQLite 返回码 → 可重试语义。纯函数，放在后端自己的目录里，
    // 不依赖 sqlite3.h，测试可以直接覆盖判定边界。

    /// 主返回码：SQLITE_BUSY(5) / SQLITE_LOCKED(6)。
    /// 扩展码（如 SQLITE_BUSY_SNAPSHOT = 517）必须掩码取低 8 位。
    constexpr bool
    sqlite_is_deadlock(int rc) noexcept
    {
        int const primary = rc & 0xFF;
        return primary == 5 || primary == 6;
    }
} // namespace httplib::db::detail
