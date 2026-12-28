#include "httplib/db/error.hpp"
#include "httplib/forward.hpp"
#ifdef HTTPLIB_ENABLED_DATABASE_SQLITE

#include "db/value/result_impl.hpp"
#include "httplib/util/string_util.hpp"
#include "sqlite_convert.h"
#include <cctype>
#include <limits>
#include <sqlite3.h>
#include <type_traits>
#include <utility>
#include <variant>

namespace httplib::db::detail
{
    namespace
    {
        // 展开绑定参数后的 SQL 文本（错误消息用，SQLite >= 3.14）；
        // 存在 NULL 参数或未绑定参数时 sqlite3_expanded_sql 返回 NULL，此时返回空串。
        std::string
        expanded_sql(sqlite3_stmt* stmt)
        {
            char* e = sqlite3_expanded_sql(stmt);
            if (!e)
            {
                return {};
            }
            std::string s(e);
            sqlite3_free(e);
            return s;
        }

        int
        bind_text_value(sqlite3_stmt* stmt, int idx, std::string_view value)
        {
            return sqlite3_bind_text(stmt, idx, value.data(), static_cast<int>(value.size()), SQLITE_TRANSIENT);
        }

        // 根据列声明类型判断列语义；SQLite 只有 5 种存储类型，date/datetime/time 均以 TEXT 存储。
        // 取声明首词并用 httplib::util::iequals 大小写不敏感匹配（schema 里小写 `date` 或带精度修饰
        // `datetime(3)` 都应识别）。
        db::column_type
        decltype_to_column_type(char const* decl)
        {
            if (!decl)
            {
                return db::column_type::unknown;
            }
            std::string_view word(decl);
            size_t len = 0;
            while (len < word.size() && std::isalpha(static_cast<unsigned char>(word[len])))
            {
                ++len;
            }
            word.remove_suffix(word.size() - len);
            if (httplib::util::iequals(word, "date"))
            {
                return db::column_type::date;
            }
            if (httplib::util::iequals(word, "datetime") || httplib::util::iequals(word, "timestamp"))
            {
                return db::column_type::datetime;
            }
            if (httplib::util::iequals(word, "time"))
            {
                return db::column_type::time;
            }
            return db::column_type::unknown;
        }

        // 读一列，按声明类型把 TEXT 解析成 date/datetime/time。
        field
        column_to_field(sqlite3_stmt* stmt, int col, db::column_type declared)
        {
            int t = sqlite3_column_type(stmt, col);
            switch (t)
            {
                case SQLITE_NULL:
                    return std::monostate {};
                case SQLITE_INTEGER:
                    return static_cast<int64_t>(sqlite3_column_int64(stmt, col));
                case SQLITE_FLOAT:
                    return sqlite3_column_double(stmt, col);
                case SQLITE_BLOB:
                {
                    auto const* p = static_cast<std::byte const*>(sqlite3_column_blob(stmt, col));
                    int n = sqlite3_column_bytes(stmt, col);
                    return blob(std::vector<std::byte>(p, p + n));
                }
                case SQLITE_TEXT:
                {
                    auto const* p = reinterpret_cast<char const*>(sqlite3_column_text(stmt, col));
                    int n = sqlite3_column_bytes(stmt, col);
                    std::string_view sv(p, static_cast<size_t>(n));
                    switch (declared)
                    {
                        case db::column_type::date:
                            if (auto d = date::from_string(sv))
                            {
                                return *d;
                            }
                            break;
                        case db::column_type::datetime:
                            if (auto d = datetime::from_string(sv))
                            {
                                return *d;
                            }
                            break;
                        case db::column_type::time:
                            if (auto d = time::from_string(sv))
                            {
                                return *d;
                            }
                            break;
                        default:
                            break;
                    }
                    return text(std::string(sv));
                }
                default:
                    return std::monostate {};
            }
        }

        // 提取语句首词（跳过前导空白），用于按语句类型区分计数语义。
        std::string_view
        stmt_first_word(sqlite3_stmt* stmt)
        {
            auto const* sql = sqlite3_sql(stmt);
            if (!sql)
            {
                return {};
            }
            std::string_view sv(sql);
            size_t i = 0;
            while (i < sv.size() && std::isspace(static_cast<unsigned char>(sv[i])))
            {
                ++i;
            }
            size_t end = i;
            while (end < sv.size() && std::isalpha(static_cast<unsigned char>(sv[end])))
            {
                ++end;
            }
            return sv.substr(i, end - i);
        }

        // 语句是否为 INSERT（含 REPLACE）：只有 INSERT 才更新 last_insert_rowid，
        // UPDATE/DELETE 等写语句读取会拿到上一次 INSERT 的陈旧 rowid。
        bool
        stmt_is_insert(sqlite3_stmt* stmt)
        {
            auto word = stmt_first_word(stmt);
            return httplib::util::iequals(word, "insert") || httplib::util::iequals(word, "replace");
        }

        // 语句是否为 DML（INSERT/REPLACE/UPDATE/DELETE）：只有 DML 才产生 affected 计数；
        // DDL（CREATE/ALTER/DROP）、SELECT、PRAGMA 等不应报告 affected（sqlite3_changes 是
        // 连接级状态、不被 DDL 更新，直接读会泄漏上一次 DML 的陈旧计数）。
        bool
        stmt_is_dml(sqlite3_stmt* stmt)
        {
            auto word = stmt_first_word(stmt);
            return httplib::util::iequals(word, "insert") || httplib::util::iequals(word, "replace")
                   || httplib::util::iequals(word, "update") || httplib::util::iequals(word, "delete");
        }
    } // namespace

    std::string
    sqlite_error_msg(sqlite3* db, int rc, std::string_view what, sqlite3_stmt* stmt)
    {
        std::string msg = std::string("db: ") + std::string(what) + ": " + (db ? sqlite3_errmsg(db) : "out of memory");
        msg += " [sqlite rc=" + std::to_string(rc) + ", " + sqlite3_errstr(rc) + "]";
        if (stmt)
        {
            std::string e = expanded_sql(stmt);
            if (!e.empty())
            {
                msg += " [expanded: " + e + "]";
            }
        }
        return msg;
    }

    void
    bind_params(sqlite3* db, sqlite3_stmt* stmt, std::vector<param> const& params)
    {
        int idx = 1;
        for (auto const& p : params)
        {
            std::visit(
                [&](auto const& v)
                {
                    using T = std::decay_t<decltype(v)>;
                    int rc = SQLITE_OK;
                    if constexpr (std::is_same_v<T, std::monostate>)
                    {
                        rc = sqlite3_bind_null(stmt, idx);
                    }
                    else if constexpr (std::is_same_v<T, int64_t>)
                    {
                        rc = sqlite3_bind_int64(stmt, idx, v);
                    }
                    else if constexpr (std::is_same_v<T, uint64_t>)
                    {
                        // SQLite 只有有符号 64 位整数，超出 INT64_MAX 的 uint64 无法无损存储，
                        // 静默回绕会损坏数据，这里显式报错。
                        if (v > static_cast<uint64_t>(std::numeric_limits<sqlite3_int64>::max()))
                        {
                            throw db_exception(boost::system::error_code {},
                                               sqlite_error_msg(db,
                                                                SQLITE_TOOBIG,
                                                                "sqlite bind failed: uint64 out of range",
                                                                stmt));
                        }
                        rc = sqlite3_bind_int64(stmt, idx, static_cast<sqlite3_int64>(v));
                    }
                    else if constexpr (std::is_same_v<T, double>)
                    {
                        rc = sqlite3_bind_double(stmt, idx, v);
                    }
                    else if constexpr (std::is_same_v<T, text>)
                    {
                        rc = bind_text_value(stmt, idx, v.data());
                    }
                    else if constexpr (std::is_same_v<T, blob>)
                    {
                        rc = sqlite3_bind_blob(stmt,
                                               idx,
                                               v.data().data(),
                                               static_cast<int>(v.data().size()),
                                               SQLITE_TRANSIENT);
                    }
                    else if constexpr (std::is_same_v<T, date> || std::is_same_v<T, datetime>
                                       || std::is_same_v<T, time>)
                    {
                        rc = bind_text_value(stmt, idx, v.to_string());
                    }
                    else if constexpr (std::is_same_v<T, timestamp>)
                    {
                        // SQLite 无时区语义，无法无损保存绝对时间点，显式报错；
                        // 需要存取时间点时改用 datetime（墙上时钟）并自行决定时区解释。
                        throw db_exception(boost::system::error_code {},
                                           "db: sqlite bind timestamp is not supported (no timezone); use datetime");
                    }
                    else
                    {
                        static_assert(false, "db: unhandled field type in bind_params");
                    }
                    if (rc != SQLITE_OK)
                    {
                        throw db_exception(boost::system::error_code {},
                                           sqlite_error_msg(db, rc, "sqlite bind failed", stmt));
                    }
                },
                p);
            ++idx;
        }
    }

    // 执行并收集一条已 prepare/绑定语句的全部行（finalize 前调用）。
    // 只读语句（SELECT 等）的 affected / last_insert_id 置 0：
    // sqlite3_changes / sqlite3_last_insert_rowid 是连接级状态，DML 的计数 / rowid 会泄漏给
    // 后续的 SELECT 结果（MySQL 多结果集中 SELECT 同样不携带插入信息）。
    int
    collect_statement(sqlite3* db, sqlite3_stmt* stmt, resultset& s)
    {
        int col_count = sqlite3_column_count(stmt);
        s.names.reserve(col_count);
        s.types.reserve(col_count);
        for (int i = 0; i < col_count; ++i)
        {
            s.names.emplace_back(sqlite3_column_name(stmt, i));
            s.types.push_back(decltype_to_column_type(sqlite3_column_decltype(stmt, i)));
        }
        while (true)
        {
            int rc = sqlite3_step(stmt);
            if (rc == SQLITE_ROW)
            {
                std::vector<field> values;
                values.reserve(col_count);
                for (int i = 0; i < col_count; ++i)
                {
                    values.push_back(column_to_field(stmt, i, s.types[i]));
                }
                s.rows.push_back(std::move(values));
            }
            else if (rc == SQLITE_DONE)
            {
                break;
            }
            else
            {
                return rc; // 调用方负责 finalize 与失效标记
            }
        }
        bool dml = stmt_is_dml(stmt);
        bool insert = stmt_is_insert(stmt);
        s.affected = dml ? static_cast<uint64_t>(sqlite3_changes(db)) : 0;
        s.last_insert_id = insert ? static_cast<uint64_t>(sqlite3_last_insert_rowid(db)) : 0;
        return 0;
    }

} // namespace httplib::db::detail
#endif // HTTPLIB_ENABLED_DATABASE_SQLITE
