#include "httplib/forward.hpp"
#include "odbc_convert.hpp"
#include "odbc_diag.hpp"
#ifdef HTTPLIB_ENABLED_DATABASE_ODBC

#include <charconv>
#include <cstdio>
#include <limits>
#include <stdexcept>
#include <type_traits>
#include <utility>

namespace httplib::db::detail
{

    // SQL Server 专用结构体的布局取自 msodbcsql.h、由本地手写复刻（docs/zh/design-review.md 6.10）。
    // 读取后先校验字节数和字段范围：驱动若改变布局，会在这里以 type_mismatch 失败，
    // 而不是按错误偏移静默解出一个看似合法却错误的时间。
    static void
    check_ss_binary_size(SQLLEN ind, size_t expected, std::string_view what)
    {
        if (ind < 0 || static_cast<size_t>(ind) != expected)
        {
            throw db_exception(make_error_code(error::type_mismatch),
                               "db: " + std::string(what) + ": unexpected binary size "
                                   + std::to_string(static_cast<long long>(ind)) + " (expected "
                                   + std::to_string(expected) + ")");
        }
    }

    static void
    check_time_fields(SQLUSMALLINT hour,
                      SQLUSMALLINT minute,
                      SQLUSMALLINT second,
                      SQLUINTEGER fraction,
                      std::string_view what)
    {
        // fraction 单位为纳秒，合法区间 [0, 1e9)。
        if (hour > 23 || minute > 59 || second > 59 || fraction >= 1'000'000'000u)
        {
            throw db_exception(make_error_code(error::type_mismatch),
                               "db: " + std::string(what) + ": invalid time fields");
        }
    }

    static void
    check_datetimeoffset_fields(SQL_SS_TIMESTAMPOFFSET_STRUCT const& t, std::string_view what)
    {
        check_time_fields(t.hour, t.minute, t.second, t.fraction, what);
        int const tz_hour = static_cast<int>(t.timezone_hour);
        int const tz_minute = static_cast<int>(t.timezone_minute);
        if (t.year < 1 || t.year > 9999 || t.month < 1 || t.month > 12 || t.day < 1 || t.day > 31 || tz_hour < -14
            || tz_hour > 14 || tz_minute < -59 || tz_minute > 59)
        {
            throw db_exception(make_error_code(error::type_mismatch),
                               "db: " + std::string(what) + ": invalid datetimeoffset fields");
        }
    }

    odbc_bind
    make_bind(param const& p, bool is_sql_server)
    {
        odbc_bind b;
        std::visit(
            [&](auto const& v)
            {
                using T = std::decay_t<decltype(v)>;
                if constexpr (std::is_same_v<T, std::monostate>)
                {
                    // NULL 绑定：ValueType/SqlType 不能是 SQL_TYPE_NULL，声明为 VARCHAR 即可。
                    b.ctype = SQL_C_CHAR;
                    b.sqltype = SQL_VARCHAR;
                    b.colsize = 1;
                    b.len = 1;
                    b.ind = SQL_NULL_DATA;
                }
                else if constexpr (std::is_same_v<T, int64_t>)
                {
                    b.ctype = SQL_C_SBIGINT;
                    b.sqltype = SQL_BIGINT;
                    b.colsize = 20;
                    b.len = sizeof(int64_t);
                    b.ind = sizeof(int64_t);
                    b.data = v;
                }
                else if constexpr (std::is_same_v<T, uint64_t>)
                {
                    // SQL_BIGINT 为有符号：超出 INT64_MAX 的 uint64 无法无损存储，显式报错（与 SQLite 后端一致）。
                    if (v > static_cast<uint64_t>(std::numeric_limits<int64_t>::max()))
                    {
                        throw db_exception(boost::system::error_code {},
                                           "db: odbc bind uint64 out of range (SQL BIGINT is signed)");
                    }
                    b.ctype = SQL_C_UBIGINT;
                    b.sqltype = SQL_BIGINT;
                    b.colsize = 20;
                    b.len = sizeof(uint64_t);
                    b.ind = sizeof(uint64_t);
                    b.data = v;
                }
                else if constexpr (std::is_same_v<T, double>)
                {
                    b.ctype = SQL_C_DOUBLE;
                    b.sqltype = SQL_DOUBLE;
                    b.colsize = 15;
                    b.len = sizeof(double);
                    b.ind = sizeof(double);
                    b.data = v;
                }
                else if constexpr (std::is_same_v<T, text>)
                {
                    auto sv = v.data();
                    b.ctype = SQL_C_CHAR;
                    b.sqltype = sv.size() > 8000 ? SQL_LONGVARCHAR : SQL_VARCHAR;
                    b.colsize = static_cast<SQLULEN>(sv.size());
                    b.len = static_cast<SQLLEN>(sv.size()) + 1;
                    b.ind = static_cast<SQLLEN>(sv.size());
                    b.data = std::string(sv);
                }
                else if constexpr (std::is_same_v<T, blob>)
                {
                    std::vector<std::byte> data(v.data().begin(), v.data().end());
                    b.ctype = SQL_C_BINARY;
                    b.sqltype = data.size() > 8000 ? SQL_LONGVARBINARY : SQL_VARBINARY;
                    b.colsize = static_cast<SQLULEN>(data.size());
                    b.len = static_cast<SQLLEN>(data.size());
                    b.ind = static_cast<SQLLEN>(data.size());
                    b.data = std::move(data);
                }
                else if constexpr (std::is_same_v<T, date>)
                {
                    SQL_DATE_STRUCT d {};
                    d.year = static_cast<SQLSMALLINT>(v.year);
                    d.month = static_cast<SQLUSMALLINT>(v.month);
                    d.day = static_cast<SQLUSMALLINT>(v.day);
                    b.ctype = SQL_C_TYPE_DATE;
                    b.sqltype = SQL_TYPE_DATE;
                    b.len = static_cast<SQLLEN>(sizeof(d));
                    b.ind = static_cast<SQLLEN>(sizeof(d));
                    b.data = d;
                }
                else if constexpr (std::is_same_v<T, datetime>)
                {
                    SQL_TIMESTAMP_STRUCT t {};
                    t.year = static_cast<SQLSMALLINT>(v.year);
                    t.month = static_cast<SQLUSMALLINT>(v.month);
                    t.day = static_cast<SQLUSMALLINT>(v.day);
                    t.hour = static_cast<SQLUSMALLINT>(v.hour);
                    t.minute = static_cast<SQLUSMALLINT>(v.minute);
                    t.second = static_cast<SQLUSMALLINT>(v.second);
                    t.fraction = static_cast<SQLUINTEGER>(v.microsecond * 1000);
                    b.ctype = SQL_C_TYPE_TIMESTAMP;
                    b.sqltype = SQL_TYPE_TIMESTAMP;
                    b.colsize = 19;
                    b.dec = 6; ///< ColumnSize=19 是标准时间戳精度，小数位（scale）由 dec 声明。
                    b.len = static_cast<SQLLEN>(sizeof(t));
                    b.ind = static_cast<SQLLEN>(sizeof(t));
                    b.data = t;
                }
                else if constexpr (std::is_same_v<T, time>)
                {
                    if (v.negative)
                    {
                        // SQL Server / ODBC 无负 TIME 语义，静默翻正会损坏数据，显式报错
                        // （与 uint64 超出 INT64_MAX 的显式报错一致）。
                        throw db_exception(boost::system::error_code {},
                                           "db: odbc bind negative time is not supported");
                    }
                    if (is_sql_server)
                    {
                        // SQL Server：SQL_SS_TIME2 + SQL_C_BINARY 才能携带小数秒；
                        // 旧实现用 SQL_C_TYPE_TIME/SQL_TIME_STRUCT，fraction 恒为 0。
                        SQL_SS_TIME2_STRUCT t {};
                        t.hour = static_cast<SQLUSMALLINT>(v.hour);
                        t.minute = static_cast<SQLUSMALLINT>(v.minute);
                        t.second = static_cast<SQLUSMALLINT>(v.second);
                        t.fraction = static_cast<SQLUINTEGER>(v.microsecond * 1000); ///< 纳秒
                        b.ctype = SQL_C_BINARY;
                        b.sqltype = SQL_SS_TIME2;
                        b.colsize = 16;
                        b.dec = 7;
                        b.len = static_cast<SQLLEN>(sizeof(t));
                        b.ind = static_cast<SQLLEN>(sizeof(t));
                        b.data = t;
                    }
                    else
                    {
                        // 通用驱动：SQL_TYPE_TIME 仅秒级，小数秒截断（与读取侧非 SQL Server 的回退对称）。
                        SQL_TIME_STRUCT t {};
                        t.hour = static_cast<SQLUSMALLINT>(v.hour);
                        t.minute = static_cast<SQLUSMALLINT>(v.minute);
                        t.second = static_cast<SQLUSMALLINT>(v.second);
                        b.ctype = SQL_C_TYPE_TIME;
                        b.sqltype = SQL_TYPE_TIME;
                        b.colsize = 8;
                        b.len = static_cast<SQLLEN>(sizeof(t));
                        b.ind = static_cast<SQLLEN>(sizeof(t));
                        b.data = t;
                    }
                }
                else if constexpr (std::is_same_v<T, timestamp>)
                {
                    if (!is_sql_server)
                    {
                        // 非 SQL Server：无 DATETIMEOFFSET，无法无损保存绝对时间点，显式报错。
                        throw db_exception(
                            boost::system::error_code {},
                            "db: odbc bind timestamp requires SQL Server DATETIMEOFFSET; use datetime");
                    }
                    // SQL Server：DATETIMEOFFSET 存 UTC（+00:00），读回按偏移还原绝对时间点。
                    auto dt = datetime::from_utc_time_point(v);
                    SQL_SS_TIMESTAMPOFFSET_STRUCT t {};
                    t.year = static_cast<SQLSMALLINT>(dt.year);
                    t.month = static_cast<SQLUSMALLINT>(dt.month);
                    t.day = static_cast<SQLUSMALLINT>(dt.day);
                    t.hour = static_cast<SQLUSMALLINT>(dt.hour);
                    t.minute = static_cast<SQLUSMALLINT>(dt.minute);
                    t.second = static_cast<SQLUSMALLINT>(dt.second);
                    t.fraction = static_cast<SQLUINTEGER>(dt.microsecond * 1000); ///< 纳秒
                    t.timezone_hour = 0;
                    t.timezone_minute = 0;
                    b.ctype = SQL_C_BINARY;
                    b.sqltype = SQL_SS_TIMESTAMPOFFSET;
                    b.colsize = static_cast<SQLULEN>(sizeof(t));
                    b.dec = 7;
                    b.len = static_cast<SQLLEN>(sizeof(t));
                    b.ind = static_cast<SQLLEN>(sizeof(t));
                    b.data = t;
                }
                else
                {
                    static_assert(false, "db: unhandled field type in make_bind");
                }
            },
            p);
        return b;
    }

    db::column_type
    map_sql_type(SQLSMALLINT t, bool u)
    {
        switch (t)
        {
            case SQL_TINYINT:
            case SQL_SMALLINT:
            case SQL_INTEGER:
            case SQL_BIGINT:
                // SQL 整数类型无 unsigned 区分，由列描述符 SQL_DESC_UNSIGNED 判定。
                return u ? db::column_type::uint64 : db::column_type::int64;
            case SQL_BIT:
                return db::column_type::int64;
            case SQL_REAL:
            case SQL_FLOAT:
            case SQL_DOUBLE:
            case SQL_DECIMAL:
            case SQL_NUMERIC:
                return db::column_type::double_;
            case SQL_CHAR:
            case SQL_VARCHAR:
            case SQL_LONGVARCHAR:
            case SQL_WCHAR:
            case SQL_WVARCHAR:
            case SQL_WLONGVARCHAR:
            case SQL_GUID:
                return db::column_type::string;
            case SQL_BINARY:
            case SQL_VARBINARY:
            case SQL_LONGVARBINARY:
                return db::column_type::blob;
            case SQL_TYPE_DATE:
                return db::column_type::date;
            case SQL_TYPE_TIMESTAMP:
                return db::column_type::datetime;
            case SQL_SS_TIMESTAMPOFFSET:
                return db::column_type::timestamp;
            case SQL_TYPE_TIME:
            case SQL_SS_TIME2:
                return db::column_type::time;
            default:
                return db::column_type::unknown;
        }
    }

    template <typename Out>
    static void
    append_read_data(Out& out, typename Out::value_type const* data, size_t n)
    {
        if constexpr (std::is_same_v<Out, std::string>)
        {
            out.append(data, n);
        }
        else
        {
            out.insert(out.end(), data, data + n);
        }
    }

    // 读可变长字段：先探测长度，再分块 SQLGetData；字符类型每块留一个 null 终止位。
    template <typename Out, typename Elem>
    static net::awaitable<Out>
    read_var_data(SQLHSTMT stmt,
                  async_waiter& obj,
                  SQLSMALLINT col,
                  SQLSMALLINT ctype,
                  bool& is_null,
                  std::string_view what)
    {
        constexpr size_t terminator = std::is_same_v<Out, std::string> ? 1 : 0;
        auto fail = [&]
        {
            throw db_exception(boost::system::error_code {},
                               std::string(what) + ": " + odbc_error_text(stmt, SQL_HANDLE_STMT));
        };

        // 用真实小缓冲探测：NULL 列在本驱动下以 SQL_NULL_DATA 报告（nullptr/0 探测会 SQL_ERROR）。
        SQLLEN ind = 0;
        Elem probe[256];
        SQLRETURN rc
            = co_await odbc_async(stmt,
                                  SQL_HANDLE_STMT,
                                  obj,
                                  [&] { return SQLGetData(stmt, col, ctype, probe, sizeof(probe), &ind); });
        if (rc == SQL_NO_DATA || ind == SQL_NULL_DATA)
        {
            is_null = true;
            co_return Out {};
        }
        if (rc != SQL_SUCCESS && rc != SQL_SUCCESS_WITH_INFO)
        {
            fail();
        }
        is_null = false;
        Out out;
        if (ind > 0 && ind != SQL_NO_TOTAL)
        {
            out.reserve(static_cast<size_t>(ind) + terminator);
        }
        if (rc == SQL_SUCCESS)
        {
            // 整个值已放进探测缓冲（字符数据带 null 终止位，长度取 ind）。
            append_read_data(out, probe, static_cast<size_t>(ind));
            co_return out;
        }
        // 值超出一个缓冲：探测缓冲已填满（字符数据最多 bufferlen-1，留 null 终止位）。
        append_read_data(out, probe, sizeof(probe) - terminator);
        Elem buf[4096];
        while (true)
        {
            rc = co_await odbc_async(stmt,
                                     SQL_HANDLE_STMT,
                                     obj,
                                     [&] { return SQLGetData(stmt, col, ctype, buf, sizeof(buf), &ind); });
            if (rc == SQL_NO_DATA)
            {
                break;
            }
            if (rc != SQL_SUCCESS && rc != SQL_SUCCESS_WITH_INFO)
            {
                fail();
            }
            if (ind == SQL_NULL_DATA)
            {
                break;
            }
            // SQL Server (MAX) 类型在 SQL_SUCCESS_WITH_INFO 时 ind 是剩余字节数，
            // 此时缓冲区必然已填满（字符数据最多 bufferlen-1，留 null 终止位），
            // 仅 SQL_SUCCESS（末块）时 ind 才是本块实际长度。
            size_t n = rc == SQL_SUCCESS ? static_cast<size_t>(ind) : sizeof(buf) - terminator;
            append_read_data(out, buf, n);
            if (rc == SQL_SUCCESS)
            {
                break;
            }
        }
        co_return out;
    }

    static net::awaitable<std::string>
    read_text(SQLHSTMT stmt, async_waiter& obj, SQLSMALLINT col, bool& is_null)
    {
        return read_var_data<std::string, char>(stmt, obj, col, SQL_C_CHAR, is_null, "db: odbc read text");
    }

    static net::awaitable<std::vector<std::byte>>
    read_blob(SQLHSTMT stmt, async_waiter& obj, SQLSMALLINT col, bool& is_null)
    {
        return read_var_data<std::vector<std::byte>, std::byte>(stmt,
                                                                obj,
                                                                col,
                                                                SQL_C_BINARY,
                                                                is_null,
                                                                "db: odbc read blob");
    }

    // 解析 DECIMAL 字符串：整数形式优先 int64/uint64，否则 double。
    static field
    parse_decimal(std::string const& sv)
    {
        if (!sv.empty() && sv.find('.') == std::string::npos && sv.find('e') == std::string::npos
            && sv.find('E') == std::string::npos)
        {
            int64_t ll = 0;
            auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), ll);
            if (ec == std::errc {} && ptr == sv.data() + sv.size())
            {
                return ll;
            }
            uint64_t ull = 0;
            auto [ptr2, ec2] = std::from_chars(sv.data(), sv.data() + sv.size(), ull);
            if (ec2 == std::errc {} && ptr2 == sv.data() + sv.size())
            {
                return ull;
            }
        }
        double d = 0;
        auto [ptr3, ec3] = std::from_chars(sv.data(), sv.data() + sv.size(), d);
        if (ec3 == std::errc {} && ptr3 == sv.data() + sv.size())
        {
            return d;
        }
        throw db_exception(make_error_code(error::type_mismatch), "db: cannot parse DECIMAL value: " + sv);
    }

    // 读单个字段。
    net::awaitable<field>
    read_field(SQLHSTMT stmt, async_waiter& obj, SQLSMALLINT col, db::column_type ct, SQLSMALLINT sqltype)
    {
        SQLLEN ind = 0;
        SQLRETURN rc = SQL_SUCCESS;
        if (sqltype == SQL_GUID)
        {
            // uniqueidentifier 必须用 SQL_C_GUID 读取，NULL 才会正确报告 SQL_NULL_DATA
            // （SQL_C_CHAR 会把 NULL 读成空串）。
            SQLGUID g {};
            rc = co_await odbc_async(stmt,
                                     SQL_HANDLE_STMT,
                                     obj,
                                     [&] { return SQLGetData(stmt, col, SQL_C_GUID, &g, sizeof(g), &ind); });
            check_ok(rc, stmt, SQL_HANDLE_STMT, "odbc read guid");
            if (ind == SQL_NULL_DATA)
            {
                co_return std::monostate {};
            }
            char buf[37];
            std::snprintf(buf,
                          sizeof(buf),
                          "%08X-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X",
                          g.Data1,
                          g.Data2,
                          g.Data3,
                          g.Data4[0],
                          g.Data4[1],
                          g.Data4[2],
                          g.Data4[3],
                          g.Data4[4],
                          g.Data4[5],
                          g.Data4[6],
                          g.Data4[7]);
            co_return text(std::string(buf));
        }
        switch (ct)
        {
            case db::column_type::int64:
            {
                SQLBIGINT v = 0;
                rc = co_await odbc_async(stmt,
                                         SQL_HANDLE_STMT,
                                         obj,
                                         [&] { return SQLGetData(stmt, col, SQL_C_SBIGINT, &v, sizeof(v), &ind); });
                check_ok(rc, stmt, SQL_HANDLE_STMT, "odbc read int64");
                if (ind == SQL_NULL_DATA)
                {
                    co_return std::monostate {};
                }
                co_return static_cast<int64_t>(v);
            }
            case db::column_type::uint64:
            {
                SQLUBIGINT v = 0;
                rc = co_await odbc_async(stmt,
                                         SQL_HANDLE_STMT,
                                         obj,
                                         [&] { return SQLGetData(stmt, col, SQL_C_UBIGINT, &v, sizeof(v), &ind); });
                check_ok(rc, stmt, SQL_HANDLE_STMT, "odbc read uint64");
                if (ind == SQL_NULL_DATA)
                {
                    co_return std::monostate {};
                }
                co_return static_cast<uint64_t>(v);
            }
            case db::column_type::double_:
            {
                bool null = false;
                auto sv = co_await read_text(stmt, obj, col, null);
                if (null)
                {
                    co_return std::monostate {};
                }
                co_return parse_decimal(sv);
            }
            case db::column_type::blob:
            {
                bool null = false;
                auto b = co_await read_blob(stmt, obj, col, null);
                if (null)
                {
                    co_return std::monostate {};
                }
                co_return blob(std::move(b));
            }
            case db::column_type::date:
            {
                SQL_DATE_STRUCT d {};
                rc = co_await odbc_async(stmt,
                                         SQL_HANDLE_STMT,
                                         obj,
                                         [&]
                                         { return SQLGetData(stmt, col, SQL_C_TYPE_DATE, &d, sizeof(d), &ind); });
                check_ok(rc, stmt, SQL_HANDLE_STMT, "odbc read date");
                if (ind == SQL_NULL_DATA)
                {
                    co_return std::monostate {};
                }
                co_return date { static_cast<unsigned>(d.year),
                                 static_cast<unsigned>(d.month),
                                 static_cast<unsigned>(d.day) };
            }
            case db::column_type::datetime:
            {
                SQL_TIMESTAMP_STRUCT t {};
                rc = co_await odbc_async(
                    stmt,
                    SQL_HANDLE_STMT,
                    obj,
                    [&] { return SQLGetData(stmt, col, SQL_C_TYPE_TIMESTAMP, &t, sizeof(t), &ind); });
                check_ok(rc, stmt, SQL_HANDLE_STMT, "odbc read datetime");
                if (ind == SQL_NULL_DATA)
                {
                    co_return std::monostate {};
                }
                co_return datetime { static_cast<unsigned>(t.year),
                                     static_cast<unsigned>(t.month),
                                     static_cast<unsigned>(t.day),
                                     static_cast<unsigned>(t.hour),
                                     static_cast<unsigned>(t.minute),
                                     static_cast<unsigned>(t.second),
                                     static_cast<unsigned long>(t.fraction / 1000) };
            }
            case db::column_type::timestamp:
            {
                // SQL Server DATETIMEOFFSET：用 SQL_C_BINARY 取 SQL_SS_TIMESTAMPOFFSET_STRUCT，
                // 保留墙上时钟 + 偏移；换算成 UTC 时间点（绝对时间点，与 MySQL TIMESTAMP 对齐）。
                // 若用 SQL_C_TYPE_TIMESTAMP 读取，驱动会按会话时区换算并丢弃偏移，导致失真。
                SQL_SS_TIMESTAMPOFFSET_STRUCT t {};
                rc = co_await odbc_async(stmt,
                                         SQL_HANDLE_STMT,
                                         obj,
                                         [&] { return SQLGetData(stmt, col, SQL_C_BINARY, &t, sizeof(t), &ind); });
                check_ok(rc, stmt, SQL_HANDLE_STMT, "odbc read datetimeoffset");
                if (ind == SQL_NULL_DATA)
                {
                    co_return std::monostate {};
                }
                check_ss_binary_size(ind, sizeof(t), "odbc read datetimeoffset");
                check_datetimeoffset_fields(t, "odbc read datetimeoffset");
                datetime dt { static_cast<unsigned>(t.year),
                              static_cast<unsigned>(t.month),
                              static_cast<unsigned>(t.day),
                              static_cast<unsigned>(t.hour),
                              static_cast<unsigned>(t.minute),
                              static_cast<unsigned>(t.second),
                              static_cast<unsigned long>(t.fraction / 1000) };
                // 墙上时钟 = UTC + 偏移，故 UTC = 墙上时钟 - 偏移。
                auto offset = std::chrono::minutes { static_cast<int>(t.timezone_hour) * 60
                                                     + static_cast<int>(t.timezone_minute) };
                co_return dt.to_utc_time_point() - offset;
            }
            case db::column_type::time:
            {
                if (sqltype == SQL_SS_TIME2)
                {
                    // SQL Server TIME → SQL_SS_TIME2：用 SQL_C_BINARY 取 SQL_SS_TIME2_STRUCT 以保留小数秒。
                    SQL_SS_TIME2_STRUCT t {};
                    rc = co_await odbc_async(stmt,
                                             SQL_HANDLE_STMT,
                                             obj,
                                             [&]
                                             { return SQLGetData(stmt, col, SQL_C_BINARY, &t, sizeof(t), &ind); });
                    check_ok(rc, stmt, SQL_HANDLE_STMT, "odbc read time2");
                    if (ind == SQL_NULL_DATA)
                    {
                        co_return std::monostate {};
                    }
                    check_ss_binary_size(ind, sizeof(t), "odbc read time2");
                    check_time_fields(t.hour, t.minute, t.second, t.fraction, "odbc read time2");
                    // fraction 单位纳秒 → 微秒。
                    co_return time { static_cast<unsigned>(t.hour),
                                     static_cast<unsigned>(t.minute),
                                     static_cast<unsigned>(t.second),
                                     static_cast<unsigned>(t.fraction / 1000) };
                }
                // 通用 SQL_TYPE_TIME（非 SQL Server）仅支持秒级精度。
                SQL_TIME_STRUCT t {};
                rc = co_await odbc_async(stmt,
                                         SQL_HANDLE_STMT,
                                         obj,
                                         [&]
                                         { return SQLGetData(stmt, col, SQL_C_TYPE_TIME, &t, sizeof(t), &ind); });
                check_ok(rc, stmt, SQL_HANDLE_STMT, "odbc read time");
                if (ind == SQL_NULL_DATA)
                {
                    co_return std::monostate {};
                }
                co_return time { static_cast<unsigned>(t.hour),
                                 static_cast<unsigned>(t.minute),
                                 static_cast<unsigned>(t.second),
                                 0 };
            }
            default:
            {
                bool null = false;
                auto sv = co_await read_text(stmt, obj, col, null);
                if (null)
                {
                    co_return std::monostate {};
                }
                co_return text(std::move(sv));
            }
        }
    }

} // namespace httplib::db::detail
#endif // HTTPLIB_ENABLED_DATABASE_ODBC
