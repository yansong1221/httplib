#include "dialect.hpp"
#include "db/sql/expr_render.hpp"
#include "httplib/db/sql/dsl.hpp"
#include "httplib/db/sql/statement.hpp"
#include <span>
#include <stdexcept>

namespace httplib::db
{

    namespace
    {
        using detail::render_expr;

        /// 把已渲染的条件片段按 AND 合并：空片段跳过；0 个返回空，1 个原样，多个加一层括号。
        /// 这是方言内部的渲染拼接，不对外暴露条件 API。
        fragment
        combine_and(std::vector<fragment> const& parts)
        {
            std::vector<fragment const*> items;
            items.reserve(parts.size());
            for (auto const& part : parts)
            {
                if (!part.empty())
                {
                    items.push_back(&part);
                }
            }
            if (items.empty())
            {
                return {};
            }
            if (items.size() == 1)
            {
                return *items.front();
            }

            fragment out { "(" };
            for (std::size_t i = 0; i < items.size(); ++i)
            {
                if (i > 0)
                {
                    out += " AND ";
                }
                out += *items[i];
            }
            out += ")";
            return out;
        }

        std::string_view
        join_type_text(join_type type)
        {
            switch (type)
            {
                case join_type::inner:
                    return " INNER JOIN ";
                case join_type::left:
                    return " LEFT JOIN ";
                case join_type::right:
                    return " RIGHT JOIN ";
                case join_type::cross:
                    return " CROSS JOIN ";
            }
            throw std::invalid_argument("db: unknown join type");
        }

        /// 集合运算符文本（两侧带空格）。
        std::string_view
        set_op_text(set_op op)
        {
            switch (op)
            {
                case set_op::union_:
                    return " UNION ";
                case set_op::union_all:
                    return " UNION ALL ";
                case set_op::intersect:
                    return " INTERSECT ";
                case set_op::intersect_all:
                    return " INTERSECT ALL ";
                case set_op::except_:
                    return " EXCEPT ";
                case set_op::except_all:
                    return " EXCEPT ALL ";
            }
            throw std::invalid_argument("db: unknown set operator");
        }

        /// 递归编译一条结构化子查询条件（EXISTS / IN），复用同一方言。
        fragment
        render_subquery(subquery_condition const& cond, dialect const& d)
        {
            if (!cond.query)
            {
                throw std::invalid_argument("db: subquery condition has no statement");
            }
            fragment q;
            switch (cond.kind)
            {
                case subquery_kind::exists:
                    q += cond.negate ? "NOT EXISTS (" : "EXISTS (";
                    q += d.compile(*cond.query);
                    q += ")";
                    break;
                case subquery_kind::in:
                {
                    auto const id = sql::unique_ident();
                    q.bind_ident(id.name, cond.column);
                    q += id.text;
                    q += cond.negate ? " NOT IN (" : " IN (";
                    q += d.compile(*cond.query);
                    q += ")";
                    break;
                }
            }
            return q;
        }

        /// 合并 WHERE 的结构化条件与子查询条件（EXISTS / IN）。
        fragment
        render_where_conditions(where_parts const& where, dialect const& d)
        {
            std::vector<fragment> all;
            all.reserve(where.conditions.size() + where.subqueries.size());
            for (auto const& c : where.conditions)
            {
                // 条件作为子句整体渲染：不额外加括号（`and_` / `or_` 自己负责分组）。
                auto rendered = render_expr(c, d, true);
                if (!rendered.empty())
                {
                    all.push_back(std::move(rendered));
                }
            }
            for (auto const& sub : where.subqueries)
            {
                all.push_back(render_subquery(sub, d));
            }
            return combine_and(all);
        }

        /// 渲染整个 ` WHERE ...` 子句（含前导空格）；无条件时返回空片段。
        fragment
        render_where_clause(where_parts const& where, dialect const& d)
        {
            auto conditions = render_where_conditions(where, d);
            if (conditions.empty())
            {
                return {};
            }
            fragment q { " WHERE " };
            q += conditions;
            return q;
        }

        /// 把一组结构化表达式按 AND 合并（空表达式跳过）。
        fragment
        render_and(std::vector<sql::expr> const& conditions, dialect const& d)
        {
            std::vector<fragment> all;
            all.reserve(conditions.size());
            for (auto const& c : conditions)
            {
                // 条件作为子句整体渲染：不额外加括号（`and_` / `or_` 自己负责分组）。
                auto rendered = render_expr(c, d, true);
                if (!rendered.empty())
                {
                    all.push_back(std::move(rendered));
                }
            }
            return combine_and(all);
        }

        /// 二元位运算的运算符文本；未知枚举抛 std::invalid_argument。
        std::string_view
        bitwise_op_text(sql::expr_bitwise::op op)
        {
            switch (op)
            {
                case sql::expr_bitwise::op::bit_and:
                    return "&";
                case sql::expr_bitwise::op::bit_or:
                    return "|";
                case sql::expr_bitwise::op::bit_xor:
                    return "^";
                case sql::expr_bitwise::op::shift_left:
                    return "<<";
                case sql::expr_bitwise::op::shift_right:
                    return ">>";
            }
            throw std::invalid_argument("db: unknown bitwise operator");
        }

        /// 渲染一个 SELECT 列：表达式 + 可选 `AS {alias}`。
        fragment
        render_select_item(select_item const& item, dialect const& d)
        {
            fragment q = render_expr(item.value, d);
            if (!item.alias.empty())
            {
                auto const a = sql::unique_ident();
                q += " AS ";
                q += a.text;
                q.bind_ident(a.name, item.alias);
            }
            return q;
        }

        /// 渲染一个排序键：表达式 + 可选 ` DESC`。
        fragment
        render_order_item(order_item const& item, dialect const& d)
        {
            fragment q = render_expr(item.value, d);
            if (item.desc)
            {
                q += " DESC";
            }
            return q;
        }

        /// 渲染整个 ` ORDER BY ...` 子句（含前导空格）；无排序键时返回空片段。
        fragment
        render_order_clause(tail_parts const& tail, dialect const& d)
        {
            if (tail.order.empty())
            {
                return {};
            }
            std::vector<fragment> rendered;
            rendered.reserve(tail.order.size());
            for (auto const& item : tail.order)
            {
                rendered.push_back(render_order_item(item, d));
            }
            fragment q { " ORDER BY " };
            q += sql::join(", ", std::span<fragment const>(rendered));
            return q;
        }

        /// 编译一个表来源：普通表 → `{table}[ AS {alias}]`；派生表 → `({subquery}) AS {alias}`；
        /// 原始来源 → `<raw>[ AS {alias}]`。
        fragment
        render_source(table_source const& src, dialect const& d)
        {
            fragment q;
            if (!src.raw.empty())
            {
                q += src.raw;
            }
            else if (src.query)
            {
                if (src.alias.empty())
                {
                    throw std::invalid_argument("db: a derived table requires an alias");
                }
                q += "(";
                q += d.compile(*src.query);
                q += ")";
            }
            else
            {
                if (src.name.empty())
                {
                    throw std::invalid_argument("db: table source has neither a table, subquery nor raw SQL");
                }
                auto const id = sql::unique_ident();
                q.bind_ident(id.name, src.name);
                q += id.text;
            }
            if (!src.alias.empty())
            {
                auto const a = sql::unique_ident();
                q += " AS ";
                q += a.text;
                q.bind_ident(a.name, src.alias);
            }
            return q;
        }

        /// 编译一个 JOIN：类型 + 表来源 + `ON` / `USING`（两者都没有时不输出）。
        fragment
        render_join(join_parts const& j, dialect const& d)
        {
            fragment q { join_type_text(j.type) };
            q += render_source(j.source, d);
            if (!j.using_columns.empty())
            {
                q += " USING ";
                q += sql::render_columns(j.using_columns);
            }
            else if (!j.on.empty())
            {
                q += " ON ";
                q += render_expr(j.on, d);
            }
            return q;
        }

        /// 编译 `WITH [RECURSIVE] cte, ...` 前缀（含尾随空格）；无 CTE 时返回空片段。
        fragment
        render_with(with_parts const& w, dialect const& d)
        {
            if (w.ctes.empty())
            {
                return {};
            }
            fragment q { w.recursive ? "WITH RECURSIVE " : "WITH " };
            for (std::size_t i = 0; i < w.ctes.size(); ++i)
            {
                auto const& cte = *get_impl(w.ctes[i]);
                if (i > 0)
                {
                    q += ", ";
                }
                if (!cte.query)
                {
                    throw std::invalid_argument("db: CTE has no statement");
                }
                auto const name = sql::unique_ident();
                q.bind_ident(name.name, cte.name);
                q += name.text;
                if (!cte.columns.empty())
                {
                    q += " ";
                    q += sql::render_columns(cte.columns);
                }
                q += " AS (";
                q += d.compile(*cte.query);
                q += ")";
            }
            q += " ";
            return q;
        }
    } // namespace

    dialect::~dialect() = default;

    /// 默认 writer：按语句种类把结构化子句组装成标准 SQL；只有真正随方言变化的
    /// 分页 / upsert / 前缀 / RETURNING / 行锁委托给钩子。需要整句重写的方言（如 MERGE）
    /// 覆写 \ref compile。
    fragment
    dialect::compile(statement const& st) const
    {
        auto const& impl = *get_impl(st);
        fragment q;
        if (impl.with)
        {
            q += render_with(*impl.with, *this);
        }

        switch (st.kind())
        {
            case statement_kind::select:
            {
                auto const& p = std::get<select_parts>(impl.parts);
                q += "SELECT ";
                if (p.distinct)
                {
                    q += "DISTINCT ";
                }
                auto join_columns = [&](std::vector<select_item> const& items)
                {
                    std::vector<fragment> rendered;
                    rendered.reserve(items.size());
                    for (auto const& item : items)
                    {
                        rendered.push_back(render_select_item(item, *this));
                    }
                    return sql::join(", ", std::span<fragment const>(rendered));
                };
                q += join_columns(p.columns);
                if (p.from)
                {
                    q += " FROM ";
                    q += render_source(*p.from, *this);
                    for (auto const& j : p.joins)
                    {
                        q += render_join(j, *this);
                    }
                }
                q += render_where_clause(p.where, *this);
                if (!p.group_by.empty())
                {
                    std::vector<fragment> rendered;
                    rendered.reserve(p.group_by.size());
                    for (auto const& e : p.group_by)
                    {
                        rendered.push_back(render_expr(e, *this));
                    }
                    q += " GROUP BY ";
                    q += sql::join(", ", std::span<fragment const>(rendered));
                }
                auto having = render_and(p.having, *this);
                if (!having.empty())
                {
                    q += " HAVING ";
                    q += having;
                }
                q += render_order_clause(p.tail, *this);
                if (p.tail.limit || p.tail.offset)
                {
                    q += pagination(p.tail.limit, p.tail.offset, !p.tail.order.empty());
                }
                if (p.lock)
                {
                    q += row_lock(*p.lock);
                }
                return q;
            }
            case statement_kind::insert:
            {
                auto const& p = std::get<insert_parts>(impl.parts);
                q += "INSERT ";
                q += insert_prefix(p);
                q += "INTO ";
                q += render_source(p.table, *this);
                if (p.values)
                {
                    // 结构化 VALUES：列清单与行值一起渲染，方言可整体重排。
                    q += " ";
                    q += sql::render_values(*p.values, p.columns);
                }
                else if (p.select_source)
                {
                    // `INSERT INTO t (cols) <select>`：列清单可选。
                    if (!p.columns.empty())
                    {
                        q += " ";
                        q += sql::render_columns(p.columns);
                    }
                    q += " ";
                    q += compile(*p.select_source);
                }
                else
                {
                    // 原始 VALUES 片段（`.values(fragment)` 兼容路径）；列清单可选。
                    if (!p.columns.empty())
                    {
                        q += " ";
                        q += sql::render_columns(p.columns);
                    }
                    q += " ";
                    for (auto const& v : p.raw_values)
                    {
                        q += v;
                    }
                }
                for (auto const& t : p.raw_tail)
                {
                    q += t;
                }
                if (p.upsert)
                {
                    q += on_conflict_update(*p.upsert);
                }
                q += returning(p.returning);
                return q;
            }
            case statement_kind::update:
            {
                auto const& p = std::get<update_parts>(impl.parts);
                q += "UPDATE ";
                q += update_target(p);
                q += " SET ";
                {
                    std::vector<fragment> rendered;
                    rendered.reserve(p.sets.size());
                    for (auto const& e : p.sets)
                    {
                        rendered.push_back(render_expr(e, *this, true));
                    }
                    q += sql::join(", ", std::span<fragment const>(rendered));
                }
                q += update_from(p);
                q += render_where_clause(p.where, *this);
                q += update_delete_tail(p.tail, !p.from_sources.empty());
                q += returning(p.returning);
                return q;
            }
            case statement_kind::delete_:
            {
                auto const& p = std::get<delete_parts>(impl.parts);
                q += "DELETE FROM ";
                q += delete_target(p);
                q += render_where_clause(p.where, *this);
                q += update_delete_tail(p.tail, !p.using_sources.empty());
                q += returning(p.returning);
                return q;
            }
            case statement_kind::compound:
            {
                auto const& p = std::get<compound_parts>(impl.parts);
                if (!p.first)
                {
                    throw std::invalid_argument("db: compound has no first statement");
                }
                // 嵌套集合运算加括号，普通 SELECT 不加（SQLite 等不接受带括号的顶层 select）。
                auto render_operand = [&](statement const& s)
                {
                    fragment f = compile(s);
                    if (s.kind() != statement_kind::compound)
                    {
                        return f;
                    }
                    fragment wrapped { "(" };
                    wrapped += f;
                    wrapped += ")";
                    return wrapped;
                };
                q += render_operand(*p.first);
                for (auto const& operand : p.rest)
                {
                    if (!operand.query)
                    {
                        throw std::invalid_argument("db: compound operand has no statement");
                    }
                    q += set_op_text(operand.op);
                    q += render_operand(*operand.query);
                }
                q += render_order_clause(p.tail, *this);
                if (p.tail.limit || p.tail.offset)
                {
                    q += pagination(p.tail.limit, p.tail.offset, !p.tail.order.empty());
                }
                return q;
            }
        }
        throw std::invalid_argument("db: unknown statement kind");
    }

    fragment
    dialect::insert_prefix(insert_parts const& /*parts*/) const
    {
        return {};
    }

    fragment
    dialect::returning(std::vector<fragment> const& columns) const
    {
        if (columns.empty())
        {
            return {};
        }
        fragment q { " RETURNING " };
        q += sql::join(", ", std::span<fragment const>(columns));
        return q;
    }

    fragment
    dialect::row_lock(lock_parts const& lock) const
    {
        if (lock.nowait && lock.skip_locked)
        {
            throw std::invalid_argument("db: row lock cannot combine NOWAIT and SKIP LOCKED");
        }
        fragment q { lock.mode == lock_mode::share ? " FOR SHARE" : " FOR UPDATE" };
        if (lock.nowait)
        {
            q += " NOWAIT";
        }
        else if (lock.skip_locked)
        {
            q += " SKIP LOCKED";
        }
        return q;
    }

    fragment
    dialect::update_delete_tail(tail_parts const& tail, bool /*multi_table*/) const
    {
        // 标准 SQL 不允许对 UPDATE / DELETE 排序或限制；需要时由具体方言覆写。
        if (!tail.order.empty() || tail.limit || tail.offset)
        {
            throw std::invalid_argument("db: this dialect does not support ORDER BY / LIMIT on UPDATE or DELETE");
        }
        return {};
    }

    fragment
    dialect::render_table_source(table_source const& src) const
    {
        return render_source(src, *this);
    }

    fragment
    dialect::update_target(update_parts const& parts) const
    {
        return render_source(parts.table, *this);
    }

    fragment
    dialect::update_from(update_parts const& parts) const
    {
        if (parts.from_sources.empty())
        {
            return {};
        }
        fragment q { " FROM " };
        for (std::size_t i = 0; i < parts.from_sources.size(); ++i)
        {
            if (i > 0)
            {
                q += ", ";
            }
            q += render_source(parts.from_sources[i], *this);
        }
        return q;
    }

    fragment
    dialect::delete_target(delete_parts const& parts) const
    {
        fragment q = render_source(parts.table, *this);
        if (!parts.using_sources.empty())
        {
            q += " USING ";
            for (std::size_t i = 0; i < parts.using_sources.size(); ++i)
            {
                if (i > 0)
                {
                    q += ", ";
                }
                q += render_source(parts.using_sources[i], *this);
            }
        }
        return q;
    }

    fragment
    dialect::render_function(std::string_view name, std::vector<fragment> const& args) const
    {
        fragment q { name };
        q += "(";
        for (std::size_t i = 0; i < args.size(); ++i)
        {
            if (i > 0)
            {
                q += ", ";
            }
            q += args[i];
        }
        q += ")";
        return q;
    }

    fragment
    dialect::render_incoming(identifier_parts const& column) const
    {
        fragment q { "excluded." };
        auto const id = sql::unique_ident();
        q.bind_ident(id.name, column);
        q += id.text;
        return q;
    }

    fragment
    dialect::render_bitwise(sql::expr_bitwise::op op, fragment const& lhs, fragment const& rhs) const
    {
        fragment q;
        q += lhs;
        q += " ";
        q += bitwise_op_text(op);
        q += " ";
        q += rhs;
        return q;
    }

    fragment
    dialect::render_date_add(fragment const& base, fragment const& amount, sql::expr_interval_add::unit unit) const
    {
        // ANSI：`(base + amount * INTERVAL '1' UNIT)`；amount 仍是绑定占位，单位取固定关键字。
        fragment q;
        q += "(";
        q += base;
        q += " + ";
        q += amount;
        q += " * INTERVAL '1' ";
        q += interval_unit_text(unit);
        q += ")";
        return q;
    }

    namespace
    {
        /// 通用方言：`LIMIT ? OFFSET ?`。供默认后端使用。
        class ansi_dialect_impl final : public dialect
        {
          public:
            fragment
            pagination(std::optional<std::int64_t> limit,
                       std::optional<std::int64_t> offset,
                       bool /*has_order*/) const override
            {
                if (offset && !limit)
                {
                    throw std::invalid_argument("db: offset requires limit in the default dialect");
                }
                fragment q;
                if (limit)
                {
                    auto const p = sql::unique_param();
                    q += " LIMIT ";
                    q += p.text;
                    q.bind(p.name, *limit);
                }
                if (offset)
                {
                    auto const p = sql::unique_param();
                    q += " OFFSET ";
                    q += p.text;
                    q.bind(p.name, *offset);
                }
                return q;
            }

            fragment
            on_conflict_update(upsert_parts const& /*intent*/) const override
            {
                throw std::invalid_argument("db: the default dialect does not support upsert");
            }
        };
    } // namespace

    dialect const&
    ansi_dialect()
    {
        static ansi_dialect_impl const instance;
        return instance;
    }

} // namespace httplib::db
