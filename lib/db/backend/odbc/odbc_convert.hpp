#pragma once
/// \file
/// \brief ODBC 值编解码：参数下行绑定（\ref make_bind）与结果上行取值（\ref read_field）。
/// \details
/// 这里是统一层 \c field / \c param 与 ODBC C 类型之间的唯一翻译点：
/// 下行把参数变体译成 \c odbc_bind（C 类型 + SQL 类型 + 缓冲），
/// 上行按 \c column_type 用 SQLGetData 把列取成 \c field，NULL 一律映射为 \c std::monostate。
/// \n
/// SQL Server 专用结构（TIME2 / DATETIMEOFFSET）在缺少 msodbcsql.h 时在此兜底声明，
/// 并按 \c SQL_C_BINARY 交换 —— 否则小数秒会被截断、时区偏移会被驱动按会话时区抹平。

#include "httplib/db/sql/param.hpp"
#include "httplib/forward.hpp"
#ifdef HTTPLIB_ENABLED_DATABASE_ODBC

#include "odbc_async.hpp"
#include <sql.h>
#include <sqlext.h>
#include <cstddef>
#include <string>
#include <variant>
#include <vector>

// SQL Server 专用类型（msodbcsql.h 里的 -150 ~ -199 保留段；此处只 include 了 sql.h/sqlext.h，
// 故手动声明与驱动一致的常量值）。注意 DATETIMEOFFSET 是 -155，不是 -140。
#ifndef SQL_SS_TIMESTAMPOFFSET
#define SQL_SS_TIMESTAMPOFFSET (-155)
#endif
#ifndef SQL_SS_TIME2
#define SQL_SS_TIME2 (-154)
#endif
#ifndef SQL_SS_TIME2_STRUCT
// SQL Server 专用 TIME2 结构（sqltypes.h 不含）；fraction 单位纳秒。
struct SQL_SS_TIME2_STRUCT
{
    SQLUSMALLINT hour;
    SQLUSMALLINT minute;
    SQLUSMALLINT second;
    SQLUINTEGER fraction;
};
#endif
#ifndef SQL_SS_TIMESTAMPOFFSET_STRUCT
// SQL Server 专用 DATETIMEOFFSET 结构（sqltypes.h 不含）；fraction 单位纳秒，
// timezone_hour/timezone_minute 为偏移量。用 SQL_C_BINARY 读取可保留原始墙上时钟与偏移。
struct SQL_SS_TIMESTAMPOFFSET_STRUCT
{
    SQLSMALLINT year;
    SQLUSMALLINT month;
    SQLUSMALLINT day;
    SQLUSMALLINT hour;
    SQLUSMALLINT minute;
    SQLUSMALLINT second;
    SQLUINTEGER fraction;
    SQLSMALLINT timezone_hour;
    SQLSMALLINT timezone_minute;
};
#endif
// 两个结构体是 SQL Server SQL_C_BINARY 的线上布局（取自 msodbcsql.h）。把尺寸钉在编译期，
// 编译器/平台填充一旦变化就在这里暴露，而不是运行期按错误偏移静默解出错误时间。
static_assert(sizeof(SQL_SS_TIME2_STRUCT) == 12, "unexpected SQL_SS_TIME2_STRUCT layout");
static_assert(sizeof(SQL_SS_TIMESTAMPOFFSET_STRUCT) == 20, "unexpected SQL_SS_TIMESTAMPOFFSET_STRUCT layout");

namespace httplib::db::detail
{

    /// 单个已绑定的参数（buffer 生命周期覆盖 SQLExecute 全程）。
    struct odbc_bind
    {
        SQLSMALLINT ctype = SQL_C_DEFAULT;
        SQLSMALLINT sqltype = SQL_TYPE_NULL;
        SQLULEN colsize = 0;
        SQLSMALLINT dec = 0;
        SQLLEN len = 0; ///< BufferLength
        SQLLEN ind = 0; ///< 数据长度 / SQL_NULL_DATA
        std::variant<std::monostate,
                     int64_t,
                     uint64_t,
                     double,
                     std::string,
                     std::vector<std::byte>,
                     SQL_DATE_STRUCT,
                     SQL_TIME_STRUCT,
                     SQL_TIMESTAMP_STRUCT,
                     SQL_SS_TIME2_STRUCT,
                     SQL_SS_TIMESTAMPOFFSET_STRUCT>
            data;

        void*
        ptr()
        {
            return std::visit(
                [](auto& d) -> void*
                {
                    using T = std::decay_t<decltype(d)>;
                    if constexpr (std::is_same_v<T, std::monostate>)
                    {
                        return nullptr;
                    }
                    else if constexpr (std::is_same_v<T, std::string>)
                    {
                        return const_cast<char*>(d.c_str());
                    }
                    else if constexpr (std::is_same_v<T, std::vector<std::byte>>)
                    {
                        return d.data();
                    }
                    else
                    {
                        return &d;
                    }
                },
                data);
        }
    };

    /// 把统一层参数译成 ODBC 绑定描述（C 类型 + SQL 类型 + 缓冲）。
    /// \param is_sql_server 目标是否为 SQL Server：决定 TIME 走 \c SQL_SS_TIME2 还是 \c SQL_TYPE_TIME。
    odbc_bind make_bind(param const& p, bool is_sql_server);

    /// ODBC SQL 类型 → 统一层列类型。
    /// \param u 即 \c SQL_DESC_UNSIGNED，只对整数类型有意义（SQL 整数类型本身不带符号）。
    db::column_type map_sql_type(SQLSMALLINT t, bool u);

    /// 取一列的值；NULL 一律映射为 \c std::monostate。
    /// \param obj 该语句自己的异步等待事件（3.8 通知式异步需要）。
    /// \param ct 已判定好的列类型。
    /// \param sqltype 原始 ODBC 类型，用于区分 \c SQL_SS_TIME2 这类方言类型。
    net::awaitable<field>
    read_field(SQLHSTMT stmt, async_waiter& obj, SQLSMALLINT col, db::column_type ct, SQLSMALLINT sqltype);

} // namespace httplib::db::detail
#endif // HTTPLIB_ENABLED_DATABASE_ODBC
