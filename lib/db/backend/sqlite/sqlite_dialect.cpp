#include "sqlite_backend.hpp"
#ifdef HTTPLIB_ENABLED_DATABASE_SQLITE

#include "db/sql/expr_render.hpp"
#include "httplib/db/sql/dsl.hpp"
#include <cctype>
#include <stdexcept>
#include <string>

namespace httplib::db::detail
{
    namespace
    {
        class sqlite_dialect_impl final : public dialect
        {
          public:
            fragment
            pagination(std::optional<std::int64_t> limit,
                       std::optional<std::int64_t> offset,
                       bool /*has_order*/) const override
            {
                // SQLite 的 OFFSET 必须与 LIMIT 同时出现。
                if (offset && !limit)
                {
                    throw std::invalid_argument("db: SQLite requires LIMIT when OFFSET is used");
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
            on_conflict_update(upsert_parts const& intent) const override
            {
                // `ON CONFLICT [(target)] DO UPDATE SET ...` / `DO NOTHING`：
                // 有显式冲突键时渲染目标列；省略时适用于任意唯一约束。
                fragment q { " ON CONFLICT " };
                if (!intent.target.empty())
                {
                    q += "(";
                    bool first_target = true;
                    for (auto const& key : intent.target)
                    {
                        if (!first_target)
                        {
                            q += ", ";
                        }
                        first_target = false;
                        q += sql::make_ident(key);
                    }
                    q += ") ";
                }

                if (intent.action == upsert_action::nothing)
                {
                    q += "DO NOTHING";
                    return q;
                }

                if (intent.updates.empty())
                {
                    throw std::invalid_argument("db: SQLite upsert requires update expressions");
                }
                q += "DO UPDATE SET ";
                std::vector<fragment> rendered;
                rendered.reserve(intent.updates.size());
                for (auto const& update : intent.updates)
                {
                    rendered.push_back(render_expr(update, *this, true));
                }
                q += sql::join(", ", std::span<fragment const>(rendered));
                return q;
            }

            fragment
            row_lock(lock_parts const& /*lock*/) const override
            {
                throw std::invalid_argument("db: SQLite does not support row locks (FOR UPDATE/SHARE)");
            }

            fragment
            delete_target(delete_parts const& parts) const override
            {
                if (!parts.using_sources.empty() || !parts.table.alias.empty())
                {
                    throw std::invalid_argument("db: SQLite DELETE does not support USING or a target alias");
                }
                return render_table_source(parts.table);
            }

            fragment
            render_function(std::string_view name, std::vector<fragment> const& args) const override
            {
                // SQLite 没有 CONCAT：用 `||` 拼接（NULL 语义与 CONCAT 不同，但更贴近标准）。
                if (name == "CONCAT" && args.size() >= 2)
                {
                    fragment q { "(" };
                    for (std::size_t i = 0; i < args.size(); ++i)
                    {
                        if (i > 0)
                        {
                            q += " || ";
                        }
                        q += args[i];
                    }
                    q += ")";
                    return q;
                }
                return dialect::render_function(name, args);
            }

            fragment
            render_from_unix_time(fragment const& seconds) const override
            {
                // SQLite：datetime(seconds, 'unixepoch', 'localtime')；按本机当前时区的本地墙上时间。
                fragment q { "datetime(" };
                q += seconds;
                q += ", 'unixepoch', 'localtime')";
                return q;
            }

            fragment
            render_bitwise(sql::expr_bitwise::op op, fragment const& lhs, fragment const& rhs) const override
            {
                if (op != sql::expr_bitwise::op::bit_xor)
                {
                    return dialect::render_bitwise(op, lhs, rhs);
                }

                // SQLite 没有 `^`：a ^ b = (a | b) - (a & b)。两侧表达式各出现两次，
                // 文本可重复，但位置绑定 / 标识符必须按出现次数补齐（命名占位按名字复用）。
                auto append_duplicate = [](fragment& out, fragment const& part)
                {
                    out += part.text();
                    for (auto const& b : part.binds())
                    {
                        if (b.name.empty())
                        {
                            out.bind(b.value);
                        }
                    }
                    for (auto const& id : part.identifiers())
                    {
                        if (id.name.empty())
                        {
                            out.bind_ident(id.parts);
                        }
                    }
                };

                fragment q;
                q += "(";
                q += lhs;
                q += " | ";
                q += rhs;
                q += ") - (";
                append_duplicate(q, lhs);
                q += " & ";
                append_duplicate(q, rhs);
                q += ")";
                return q;
            }

            fragment
            render_date_add(fragment const& base,
                            fragment const& amount,
                            sql::expr_interval_add::unit unit) const override
            {
                // SQLite：datetime(base, n || ' minutes')；n 是数值绑定占位，拼成修饰符字符串。
                std::string modifier = std::string(interval_unit_text(unit));
                for (auto& c : modifier)
                {
                    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                }
                modifier += "s";

                fragment q { "datetime(" };
                q += base;
                q += ", ";
                q += amount;
                q += " || ' ";
                q += modifier;
                q += "')";
                return q;
            }
        };
    } // namespace

    dialect const&
    sqlite_sql_dialect()
    {
        static sqlite_dialect_impl const instance;
        return instance;
    }

} // namespace httplib::db::detail

#endif // HTTPLIB_ENABLED_DATABASE_SQLITE
