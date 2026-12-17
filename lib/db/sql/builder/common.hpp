#pragma once

/// \brief 语句组装器共用的子句操作（内部头，不对外）。
/// \details
/// 五个 builder 只持有自己的 `*_parts`；「往某个子句里追加一项」的规则集中在这里：
/// WHERE 条件与 `EXISTS` / `IN` 子查询、`ORDER BY` / `LIMIT` / `OFFSET`、`RETURNING`、CTE。
/// 加一个共享子句时只需在 \c statement_parts.hpp 的 parts 结构与这里的一处实现，
/// 不必在 select / update / delete 之间复制三份；各 builder 只保留「转发 + 返回 `*this`」。
/// \n
/// 都是 `inline`：本头只在 \c lib/db/sql/builder/*.cpp 包含，改动会重编这几个 TU。

#include "db/sql/statement_parts.hpp"
#include <stdexcept>
#include <string_view>
#include <utility>

namespace httplib::db
{
    namespace detail
    {
        // ---- 表来源 ----

        /// 普通表的来源（别名可空）。
        inline table_source
        make_table_source(identifier_parts table, std::string_view alias)
        {
            table_source src;
            src.name = std::move(table);
            src.alias.assign(alias.begin(), alias.end());
            return src;
        }

        /// 派生表来源（子查询）；别名必填。
        inline table_source
        make_derived_source(statement query, std::string_view alias)
        {
            if (alias.empty())
            {
                throw std::invalid_argument("db: a derived table requires an alias");
            }
            table_source src;
            src.query = std::make_shared<statement const>(std::move(query));
            src.alias.assign(alias.begin(), alias.end());
            return src;
        }

        /// 原始 SQL 表来源（表函数 / 带索引提示的表等）；片段不能为空。
        inline table_source
        make_raw_source(fragment raw, std::string_view alias)
        {
            if (raw.empty())
            {
                throw std::invalid_argument("db: a raw table source requires SQL");
            }
            table_source src;
            src.raw = std::move(raw);
            src.alias.assign(alias.begin(), alias.end());
            return src;
        }

        /// 一个引用标识符片段（`{col}`）。
        inline fragment
        make_column(identifier_parts column)
        {
            fragment f;
            auto const id = sql::unique_ident();
            f.bind_ident(id.name, std::move(column));
            f += id.text;
            return f;
        }

        // ---- WHERE ----

        /// 追加一个条件；空片段 / 空表达式跳过。
        inline void
        push_where(where_parts& where, fragment cond)
        {
            if (!cond.empty())
            {
                where.conditions.push_back(sql::wrap(std::move(cond)));
            }
        }

        /// 同上，结构化表达式版本（可直接放 `eq` / `and_` / 标量子查询）。
        inline void
        push_where(where_parts& where, sql::expr cond)
        {
            if (!cond.empty())
            {
                where.conditions.push_back(std::move(cond));
            }
        }

        /// 追加 `[NOT] EXISTS (subquery)` 与 `{column} [NOT] IN (subquery)`；`column` 是 `in` 用的。
        inline void
        push_subquery(where_parts& where, subquery_kind kind, bool negate, identifier_parts column, statement query)
        {
            subquery_condition cond;
            cond.kind = kind;
            cond.negate = negate;
            cond.column = std::move(column);
            cond.query = std::make_shared<statement const>(std::move(query));
            where.subqueries.push_back(std::move(cond));
        }

        // ---- ORDER BY / LIMIT / OFFSET ----

        /// 追加一组排序键。
        inline void
        push_order(tail_parts& tail, sql::order_keys keys)
        {
            for (auto const& key : keys)
            {
                tail.order.push_back(order_item { sql::col(key.parts), key.desc });
            }
        }

        /// 追加单列排序。
        inline void
        push_order(tail_parts& tail, identifier_parts column, bool desc)
        {
            tail.order.push_back(order_item { sql::col(std::move(column)), desc });
        }

        /// 追加表达式排序。
        inline void
        push_order(tail_parts& tail, sql::expr value, bool desc)
        {
            tail.order.push_back(order_item { std::move(value), desc });
        }

        /// 限制行数；负数在构造期就报错，不必等到执行。
        inline void
        set_limit(tail_parts& tail, std::int64_t count)
        {
            if (count < 0)
            {
                throw std::invalid_argument("db: limit must not be negative");
            }
            tail.limit = count;
        }

        /// 跳过行数；负数在构造期就报错。
        inline void
        set_offset(tail_parts& tail, std::int64_t count)
        {
            if (count < 0)
            {
                throw std::invalid_argument("db: offset must not be negative");
            }
            tail.offset = count;
        }

        // ---- RETURNING / CTE ----

        /// 追加 `RETURNING` 列，每列登记一个 `{col}` 占位。
        inline void
        push_returning(std::vector<fragment>& out, std::span<identifier_parts const> columns)
        {
            out.reserve(out.size() + columns.size());
            for (auto const& column : columns)
            {
                out.push_back(make_column(column));
            }
        }

        /// 追加一个 CTE；`recursive` 为真时同时标记 `WITH RECURSIVE`。
        inline void
        push_cte(std::optional<with_parts>& with, cte_parts cte, bool recursive = false)
        {
            if (!with)
            {
                with.emplace();
            }
            with->ctes.push_back(std::move(cte));
            if (recursive)
            {
                with->recursive = true;
            }
        }
    } // namespace detail
} // namespace httplib::db
