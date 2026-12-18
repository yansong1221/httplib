#include "odbc_backend.hpp"
#ifdef HTTPLIB_ENABLED_DATABASE_ODBC

#include "db/sql/expr_render.hpp"
#include "db/sql/statement_parts.hpp"
#include "httplib/db/sql/dsl.hpp"
#include <stdexcept>
#include <string_view>

namespace httplib::db::detail
{
    namespace
    {
        /// 标识符最后一段（把 `t.id` 归到别名表下的 `id`）。
        std::string_view
        last_identifier_part(identifier_parts const& parts)
        {
            if (parts.empty())
            {
                throw std::invalid_argument("db: SQL Server MERGE requires non-empty column identifiers");
            }
            return parts[parts.size() - 1];
        }

        fragment
        qualify_with_alias(std::string_view alias, identifier_parts const& column)
        {
            identifier_parts parts;
            parts.push_back(alias);
            parts.push_back(last_identifier_part(column));
            return sql::make_ident(std::move(parts));
        }

        /// `OUTPUT inserted.{col}` / `OUTPUT deleted.{col}`；伪表名用原文，
        /// 列名仍走标识符占位由后端按方言引用。
        fragment
        qualify_output_column(std::string_view pseudo_table, fragment const& column)
        {
            fragment q { pseudo_table };
            q += ".";
            auto const idents = column.identifiers();
            if (idents.size() == 1 && !idents[0].parts.empty())
            {
                auto const& parts = idents[0].parts;
                identifier_parts single;
                single.push_back(parts[parts.size() - 1]);
                q += sql::make_ident(std::move(single));
            }
            else
            {
                q += column;
            }
            return q;
        }

        /// SQL Server 行锁映射为表提示：UPDATE -> UPDLOCK+ROWLOCK，
        /// SHARE -> HOLDLOCK+ROWLOCK，SKIP LOCKED -> READPAST；NOWAIT 无对应表提示。
        fragment
        sql_server_row_lock_hint(lock_parts const& lock)
        {
            if (lock.nowait && lock.skip_locked)
            {
                throw std::invalid_argument("db: row lock cannot combine NOWAIT and SKIP LOCKED");
            }
            if (lock.nowait)
            {
                throw std::invalid_argument(
                    "db: SQL Server row locks do not support NOWAIT (use LOCK_TIMEOUT or table hints)");
            }
            // HOLDLOCK 等价于 SERIALIZABLE，SQL Server 在 SERIALIZABLE 下不允许 READPAST。
            if (lock.mode == lock_mode::share && lock.skip_locked)
            {
                throw std::invalid_argument(
                    "db: SQL Server row locks cannot combine FOR SHARE (HOLDLOCK) with SKIP LOCKED (READPAST)");
            }
            fragment q { " WITH (" };
            q += lock.mode == lock_mode::share ? "HOLDLOCK, ROWLOCK" : "UPDLOCK, ROWLOCK";
            if (lock.skip_locked)
            {
                q += ", READPAST";
            }
            q += ")";
            return q;
        }

        /// SQL Server 风格方言：`OFFSET n ROWS FETCH NEXT m ROWS ONLY`，要求有 ORDER BY。
        class odbc_dialect_impl final : public dialect
        {
          public:
            fragment
            compile(statement const& st) const override
            {
                auto const& impl = *get_impl(st);
                if (st.kind() == statement_kind::insert)
                {
                    auto const& parts = std::get<insert_parts>(impl.parts);
                    if (parts.upsert)
                    {
                        return compile_merge(impl.with ? &*impl.with : nullptr, parts);
                    }
                }
                return dialect::compile(st);
            }

            fragment
            pagination(std::optional<std::int64_t> limit,
                       std::optional<std::int64_t> offset,
                       bool has_order) const override
            {
                if (!has_order)
                {
                    throw std::invalid_argument(
                        "db: SQL Server pagination (OFFSET/FETCH) requires an ORDER BY clause");
                }
                fragment q { " OFFSET " };
                if (offset)
                {
                    q += sql::make_param(*offset);
                }
                else
                {
                    q += "0";
                }
                q += " ROWS";
                if (limit)
                {
                    q += " FETCH NEXT ";
                    q += sql::make_param(*limit);
                    q += " ROWS ONLY";
                }
                return q;
            }

            fragment
            on_conflict_update(upsert_parts const& /*intent*/) const override
            {
                throw std::invalid_argument("db: SQL Server upsert is rewritten as MERGE in compile()");
            }

            fragment
            returning(statement_kind kind, std::vector<fragment> const& columns) const override
            {
                if (columns.empty())
                {
                    return {};
                }
                auto const pseudo = kind == statement_kind::delete_ ? std::string_view("deleted")
                                                                     : std::string_view("inserted");
                std::vector<fragment> rendered;
                rendered.reserve(columns.size());
                for (auto const& column : columns)
                {
                    rendered.push_back(qualify_output_column(pseudo, column));
                }
                fragment q { " OUTPUT " };
                q += sql::join(", ", std::span<fragment const>(rendered));
                return q;
            }

            bool
            returning_before_body() const override
            {
                return true;
            }

            fragment
            render_bitwise(sql::expr_bitwise::op op, fragment const& lhs, fragment const& rhs) const override
            {
                // SQL Server 没有 `<<` / `>>` 运算符，SQL Server 2022+ 提供 LEFT_SHIFT / RIGHT_SHIFT。
                if (op == sql::expr_bitwise::op::shift_left || op == sql::expr_bitwise::op::shift_right)
                {
                    fragment q;
                    q += op == sql::expr_bitwise::op::shift_left ? "LEFT_SHIFT(" : "RIGHT_SHIFT(";
                    q += lhs;
                    q += ", ";
                    q += rhs;
                    q += ")";
                    return q;
                }
                return dialect::render_bitwise(op, lhs, rhs);
            }

            fragment
            render_date_add(fragment const& base,
                            fragment const& amount,
                            sql::expr_interval_add::unit unit) const override
            {
                // SQL Server：DATEADD(minute, n, base)；单位取固定关键字，n 仍是绑定占位。
                fragment q { "DATEADD(" };
                q += interval_unit_text(unit);
                q += ", ";
                q += amount;
                q += ", ";
                q += base;
                q += ")";
                return q;
            }

            fragment
            render_from_unix_time(fragment const& seconds) const override
            {
                // SQL Server：先把 1970-01-01 偏移到服务器当前本地时间（GETDATE 与 GETUTCDATE
                // 的秒差），再加上 Unix 秒；datetime2 无时区，得到服务器本地墙上时间。
                fragment q { "DATEADD(second, " };
                q += seconds;
                q += ", DATEADD(second, DATEDIFF(second, GETUTCDATE(), GETDATE()), "
                     "CAST('1970-01-01' AS datetime2)))";
                return q;
            }

            fragment
            render_incoming(identifier_parts const& column) const override
            {
                // MERGE 的 `USING (...) AS source` 之后用 `source.{col}` 引用本次插入值。
                return qualify_with_alias("source", column);
            }

            fragment
            row_lock(lock_parts const& lock) const override
            {
                // SQL Server 没有尾部 FOR UPDATE/FOR SHARE：提示已在 FROM/JOIN 表来源上输出，
                // 这里只做参数校验并返回空。
                (void)sql_server_row_lock_hint(lock);
                return {};
            }

            bool
            row_lock_on_sources() const override
            {
                return true;
            }

            fragment
            row_lock_hint(lock_parts const& lock) const override
            {
                return sql_server_row_lock_hint(lock);
            }

            fragment
            update_target(update_parts const& parts) const override
            {
                // SQL Server 带别名/多表：`UPDATE x SET ... FROM t AS x ...`，
                // SET 之前只放目标别名（无别名时放目标表名）。
                if (!parts.table.alias.empty())
                {
                    return sql::make_ident(parts.table.alias);
                }
                return render_table_source(parts.table);
            }

            fragment
            update_from(update_parts const& parts) const override
            {
                if (parts.from_sources.empty() && parts.table.alias.empty())
                {
                    return {};
                }
                fragment q { " FROM " };
                q += render_table_source(parts.table);
                for (auto const& src : parts.from_sources)
                {
                    q += ", ";
                    q += render_table_source(src);
                }
                return q;
            }

            fragment
            delete_prefix(delete_parts const& parts) const override
            {
                // 带别名/多表：`DELETE x FROM t AS x ...`，目标引用与前缀之间不重复 FROM。
                if (!parts.table.alias.empty() || !parts.using_sources.empty())
                {
                    return fragment { "DELETE " };
                }
                return fragment { "DELETE FROM " };
            }

            fragment
            delete_target(delete_parts const& parts) const override
            {
                if (!parts.table.alias.empty())
                {
                    return sql::make_ident(parts.table.alias);
                }
                return render_table_source(parts.table);
            }

            fragment
            delete_from(delete_parts const& parts) const override
            {
                if (parts.table.alias.empty() && parts.using_sources.empty())
                {
                    return {};
                }
                fragment q { " FROM " };
                q += render_table_source(parts.table);
                for (auto const& src : parts.using_sources)
                {
                    q += ", ";
                    q += render_table_source(src);
                }
                return q;
            }

          private:
            /// 把结构化 INSERT + upsert 意图整体改写成 T-SQL `MERGE`。
            fragment
            compile_merge(with_parts const* with, insert_parts const& parts) const
            {
                auto const& intent = *parts.upsert;
                if (!parts.values || get_impl(*parts.values)->rows.empty())
                {
                    throw std::invalid_argument(
                        "db: SQL Server MERGE upsert requires structured VALUES (raw VALUES fragments are not supported)");
                }
                if (!parts.raw_tail.empty())
                {
                    throw std::invalid_argument("db: SQL Server MERGE upsert does not support raw tail fragments");
                }
                if (parts.columns.empty())
                {
                    throw std::invalid_argument(
                        "db: SQL Server MERGE upsert requires an explicit insert column list");
                }
                if (intent.target.empty())
                {
                    throw std::invalid_argument(
                        "db: SQL Server MERGE upsert requires an explicit conflict target column");
                }
                if (intent.action == upsert_action::update && intent.updates.empty())
                {
                    throw std::invalid_argument("db: SQL Server MERGE upsert requires update expressions");
                }

                auto const& rows = get_impl(*parts.values)->rows;
                for (auto const& row : rows)
                {
                    if (row.size() != parts.columns.size())
                    {
                        throw std::invalid_argument(
                            "db: SQL Server MERGE upsert VALUES row width does not match the column list");
                    }
                }

                fragment q;
                if (with)
                {
                    q += render_with_clause(*with);
                }
                q += "MERGE INTO ";
                q += render_table_source(parts.table);
                q += " AS ";
                q += sql::make_ident("target");
                q += " USING (VALUES ";
                for (std::size_t r = 0; r < rows.size(); ++r)
                {
                    if (r > 0)
                    {
                        q += ", ";
                    }
                    q += "(";
                    auto const& cells = rows[r];
                    for (std::size_t c = 0; c < cells.size(); ++c)
                    {
                        if (c > 0)
                        {
                            q += ", ";
                        }
                        q += cells[c];
                    }
                    q += ")";
                }
                q += ") AS ";
                q += sql::make_ident("source");
                q += " ";
                q += sql::render_columns(parts.columns);
                q += " ON ";
                for (std::size_t i = 0; i < intent.target.size(); ++i)
                {
                    if (i > 0)
                    {
                        q += " AND ";
                    }
                    q += qualify_with_alias("target", intent.target[i]);
                    q += " = ";
                    q += qualify_with_alias("source", intent.target[i]);
                }

                if (intent.action == upsert_action::update)
                {
                    q += " WHEN MATCHED THEN UPDATE SET ";
                    std::vector<fragment> rendered;
                    rendered.reserve(intent.updates.size());
                    for (auto const& update : intent.updates)
                    {
                        rendered.push_back(detail::render_expr(update, *this, true));
                    }
                    q += sql::join(", ", std::span<fragment const>(rendered));
                }

                q += " WHEN NOT MATCHED THEN INSERT ";
                q += sql::render_columns(parts.columns);
                q += " VALUES (";
                for (std::size_t i = 0; i < parts.columns.size(); ++i)
                {
                    if (i > 0)
                    {
                        q += ", ";
                    }
                    q += qualify_with_alias("source", parts.columns[i]);
                }
                q += ")";
                q += returning(statement_kind::insert, parts.returning);
                q += ";";
                return q;
            }
        };
    } // namespace

    dialect const&
    odbc_sql_dialect()
    {
        static odbc_dialect_impl const instance;
        return instance;
    }

} // namespace httplib::db::detail

#endif // HTTPLIB_ENABLED_DATABASE_ODBC
