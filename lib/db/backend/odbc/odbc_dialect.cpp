#include "odbc_backend.hpp"
#ifdef HTTPLIB_ENABLED_DATABASE_ODBC

#include "httplib/db/sql/dsl.hpp"
#include <stdexcept>

namespace httplib::db::detail
{
    namespace
    {
        /// SQL Server 风格方言：`OFFSET n ROWS FETCH NEXT m ROWS ONLY`，要求有 ORDER BY。
        class odbc_dialect_impl final : public dialect
        {
          public:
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
                    auto const p = sql::unique_param();
                    q += p.text;
                    q.bind(p.name, *offset);
                }
                else
                {
                    q += "0";
                }
                q += " ROWS";
                if (limit)
                {
                    auto const p = sql::unique_param();
                    q += " FETCH NEXT ";
                    q += p.text;
                    q.bind(p.name, *limit);
                    q += " ROWS ONLY";
                }
                return q;
            }

            fragment
            on_conflict_update(upsert_parts const& /*intent*/) const override
            {
                throw std::invalid_argument(
                    "db: SQL Server upsert requires MERGE; structured VALUES and the conflict key are now "
                    "available in the statement, but the MERGE generator is not implemented yet");
            }

            fragment
            returning(std::vector<fragment> const& columns) const override
            {
                if (!columns.empty())
                {
                    throw std::invalid_argument(
                        "db: SQL Server RETURNING requires an OUTPUT clause; not supported yet");
                }
                return {};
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
            row_lock(lock_parts const& /*lock*/) const override
            {
                throw std::invalid_argument("db: SQL Server row locks use table hints; not supported yet");
            }

            fragment
            update_target(update_parts const& parts) const override
            {
                if (!parts.from_sources.empty() || !parts.table.alias.empty())
                {
                    throw std::invalid_argument(
                        "db: SQL Server UPDATE with a target alias / extra tables requires "
                        "`UPDATE x ... FROM t AS x`; not supported yet");
                }
                return render_table_source(parts.table);
            }

            fragment
            delete_target(delete_parts const& parts) const override
            {
                if (!parts.using_sources.empty() || !parts.table.alias.empty())
                {
                    throw std::invalid_argument(
                        "db: SQL Server multi-table / aliased DELETE requires `DELETE x FROM t AS x`; not supported yet");
                }
                return render_table_source(parts.table);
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
