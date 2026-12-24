#include "mysql_backend.hpp"
#ifdef HTTPLIB_ENABLED_DATABASE_MYSQL

#include "db/sql/expr_render.hpp"
#include "httplib/db/sql/dsl.hpp"
#include <stdexcept>

namespace httplib::db::detail
{
    namespace
    {
        class mysql_dialect_impl final : public dialect
        {
          public:
            fragment
            pagination(std::optional<std::int64_t> limit,
                       std::optional<std::int64_t> offset,
                       bool /*has_order*/) const override
            {
                // MySQL 的 OFFSET 必须与 LIMIT 同时出现。
                if (offset && !limit)
                {
                    throw std::invalid_argument("db: MySQL requires LIMIT when OFFSET is used");
                }
                fragment q;
                if (limit)
                {
                    q += " LIMIT ";
                    q += sql::make_param(*limit);
                }
                if (offset)
                {
                    q += " OFFSET ";
                    q += sql::make_param(*offset);
                }
                return q;
            }

            fragment
            update_delete_tail(tail_parts const& tail, bool multi_table) const override
            {
                // MySQL 的多表 UPDATE / DELETE 不支持 ORDER BY / LIMIT；单表才支持。
                if (multi_table && (!tail.order.empty() || tail.limit || tail.offset))
                {
                    throw std::invalid_argument(
                        "db: MySQL multi-table UPDATE/DELETE does not support ORDER BY / LIMIT");
                }
                // 单表 UPDATE / DELETE 支持 ORDER BY + LIMIT，但不支持 OFFSET。
                if (tail.offset)
                {
                    throw std::invalid_argument("db: MySQL UPDATE/DELETE does not support OFFSET");
                }
                fragment q;
                if (!tail.order.empty())
                {
                    std::vector<fragment> rendered;
                    rendered.reserve(tail.order.size());
                    for (auto const& item : tail.order)
                    {
                        fragment key = render_expr(item.value, *this);
                        if (item.desc)
                        {
                            key += " DESC";
                        }
                        rendered.push_back(std::move(key));
                    }
                    q += " ORDER BY ";
                    q += sql::join(", ", std::span<fragment const>(rendered));
                }
                if (tail.limit)
                {
                    q += " LIMIT ";
                    q += sql::make_param(*tail.limit);
                }
                return q;
            }

            fragment
            update_target(update_parts const& parts) const override
            {
                // MySQL 的多表 UPDATE 用逗号列表：`UPDATE t, u SET ... WHERE ...`。
                if (parts.from_sources.empty())
                {
                    return render_table_source(parts.table);
                }
                fragment q = render_table_source(parts.table);
                for (auto const& src : parts.from_sources)
                {
                    q += ", ";
                    q += render_table_source(src);
                }
                return q;
            }

            fragment
            update_from(update_parts const& /*parts*/) const override
            {
                // 来源已在 update_target 里输出（MySQL 没有 `UPDATE ... FROM`）。
                return {};
            }

            fragment
            delete_target(delete_parts const& parts) const override
            {
                // MySQL 的多表 / 别名 DELETE 是 `DELETE t FROM t AS t ...`，与标准
                // `DELETE FROM t ...` 不同，暂不支持；宁可编译期报错也不发出非法 SQL。
                if (!parts.using_sources.empty() || !parts.table.alias.empty())
                {
                    throw std::invalid_argument(
                        "db: MySQL multi-table / aliased DELETE requires `DELETE t FROM ...`; not supported yet");
                }
                return render_table_source(parts.table);
            }

            fragment
            insert_prefix(insert_parts const& parts) const override
            {
                // MySQL 没有 DO NOTHING：用 INSERT IGNORE 模拟（会同时忽略其他可忽略错误）。
                if (parts.upsert && parts.upsert->action == upsert_action::nothing)
                {
                    return fragment { "IGNORE " };
                }
                return {};
            }

            fragment
            on_conflict_update(insert_parts const& parts) const override
            {
                auto const& intent = *parts.upsert;
                if (intent.action == upsert_action::nothing)
                {
                    // 冲突时无操作由 insert_prefix 的 INSERT IGNORE 承担，尾部为空。
                    return {};
                }
                if (intent.updates.empty())
                {
                    throw std::invalid_argument("db: MySQL upsert requires update expressions");
                }
                // MySQL 用主键（而非显式列）判定冲突，因此忽略 intent.target —— 与主流
                // builder 一致（Knex / sea-query 也注明 MySQL 忽略 onConflict 的列）。
                // MySQL 8.0.19+：`VALUES (...) AS new ON DUPLICATE KEY UPDATE {c} = new.{c}, ...`
                // 引入 `AS new` 后，未限定的已有行列会与 new 同名冲突；因此这里把更新表达式里的
                // 单段列引用统一限定为目标表列，`new.{col}` 仍专由 incoming() 渲染。
                expr_render_context ctx;
                if (!parts.table.alias.empty())
                {
                    ctx.existing_row_qualifier = identifier_parts(parts.table.alias);
                }
                else if (!parts.table.name.empty())
                {
                    ctx.existing_row_qualifier = parts.table.name;
                }
                fragment q { " AS new ON DUPLICATE KEY UPDATE " };
                std::vector<fragment> rendered;
                rendered.reserve(intent.updates.size());
                for (auto const& update : intent.updates)
                {
                    // SET 赋值是子句整体：`assign` 本身不括号，比较写法也不该多套一层。
                    rendered.push_back(render_expr(update, *this, true, ctx));
                }
                q += sql::join(", ", std::span<fragment const>(rendered));
                return q;
            }

            fragment
            render_incoming(identifier_parts const& column) const override
            {
                // MySQL 8.0.19+ 的行别名：`VALUES (...) AS new` 之后用 `new.{col}`。
                fragment q { "new." };
                q += sql::make_ident(column);
                return q;
            }

            fragment
            render_date_add(fragment const& base,
                            fragment const& amount,
                            sql::expr_interval_add::unit unit) const override
            {
                // MySQL：DATE_ADD(base, INTERVAL n MINUTE)；n 仍是绑定占位。
                fragment q { "DATE_ADD(" };
                q += base;
                q += ", INTERVAL ";
                q += amount;
                q += " ";
                q += interval_unit_text(unit);
                q += ")";
                return q;
            }

            fragment
            returning(statement_kind /*kind*/, std::vector<fragment> const& columns) const override
            {
                if (!columns.empty())
                {
                    throw std::invalid_argument("db: MySQL does not support RETURNING");
                }
                return {};
            }
        };
    } // namespace

    dialect const&
    mysql_sql_dialect()
    {
        static mysql_dialect_impl const instance;
        return instance;
    }

} // namespace httplib::db::detail

#endif // HTTPLIB_ENABLED_DATABASE_MYSQL
