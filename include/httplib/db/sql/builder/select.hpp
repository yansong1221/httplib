#pragma once

/// \file
/// \brief SELECT 语句组装器 `db::select_builder`。

#include "httplib/db/sql/reflect.hpp"
#include "httplib/db/sql/dsl.hpp"
#include "httplib/db/sql/expr_node.hpp"
#include "httplib/db/sql/fragment.hpp"
#include "httplib/db/sql/statement.hpp"
#include "httplib/export.hpp"
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string_view>
#include <type_traits>
#include <utility>

namespace httplib::db
{

    /// \brief SELECT 组装器。
    class HTTPLIB_API select_builder
    {
      public:
        /// JOIN 类型别名（定义在 \ref db::join_type）。
        using join_type = db::join_type;

        select_builder();
        select_builder(select_builder const&);
        select_builder(select_builder&&) noexcept;
        select_builder& operator=(select_builder const&);
        select_builder& operator=(select_builder&&) noexcept;
        ~select_builder();

        /// `SELECT DISTINCT`。
        select_builder& distinct(bool on = true);

        /// 追加一列；`alias` 非空时生成 `{col} AS {alias}`。
        select_builder& column(identifier_parts col, std::string_view alias = {});

        /// 追加一个表达式列（\ref db::sql::expr）。
        select_builder& column(sql::expr e, std::string_view alias = {});

        /// 追加多个标识符列（等价于连续调用 \ref column）；列名可直接传字符串。
        template <typename... Cols>
            requires(sizeof...(Cols) > 0 && (std::is_constructible_v<identifier_parts, Cols> && ...))
        select_builder&
        columns(Cols&&... cols)
        {
            (column(identifier_parts(std::forward<Cols>(cols))), ...);
            return *this;
        }

        /// 同上，便于 `columns({ "a", "b" })` 写法。
        select_builder&
        columns(std::initializer_list<identifier_parts> cols)
        {
            for (auto const& c : cols)
            {
                column(c);
            }
            return *this;
        }

        /// 由已登记的 DTO 按成员推导列清单（顺序与别名同 \ref insert_builder::values(rows)），
        /// 跳过声明了 `httplib::db::skip_select` 的成员（见 \ref HTTPLIB_DTO_COLUMN）；
        /// `qualifier` 非空时给每列加前缀，如 `columns<user>("u")` → `u.id, u.name`。
        /// 没有可用成员时抛 `std::invalid_argument`。
        template <typename T>
            requires dto_row<T>
        select_builder&
        columns(std::string_view qualifier = {})
        {
            auto cols = sql::dto_columns<T>(column_operation::select);
            for (auto& col : cols)
            {
                if (qualifier.empty())
                {
                    column(std::move(col));
                    continue;
                }
                identifier_parts prefix(qualifier);
                identifier_parts qualified;
                qualified.reserve(prefix.size() + col.size());
                for (auto const& seg : prefix)
                {
                    qualified.push_back(seg);
                }
                for (auto const& seg : col)
                {
                    qualified.push_back(seg);
                }
                column(std::move(qualified));
            }
            return *this;
        }

        /// 设置 FROM 表；`alias` 非空时生成 `{table} AS {alias}`。
        select_builder& from(identifier_parts table, std::string_view alias = {});

        /// 设置 FROM 为派生表（子查询），生成 `(subquery) AS {alias}`；`alias` 必填。
        select_builder& from(statement query, std::string_view alias);

        /// 设置 FROM 为原始 SQL 表来源（表函数 / 索引提示等），生成 `<source>[ AS {alias}]`。
        /// 片段里写了 `{name}` 标识符占位时需自行 `bind_ident`；也可用 `sql::make_ident(parts)`
        /// 生成已绑定好的标识符片段再拼接进来。
        /// 若 `source` 含 MySQL 索引提示（`FORCE INDEX(...)` 等），别名须写在 `source` 内且位于提示
        /// 之前（如 `t AS a FORCE INDEX(...)`），不要依赖 `alias` 参数（别名总是追加在 `source` 之后）。
        select_builder& from_raw(fragment source, std::string_view alias = {});

        /// 追加 JOIN；`on` 为空时不输出 ON（如 CROSS JOIN）。
        select_builder& join(join_type type, identifier_parts table, std::string_view alias, fragment on);

        /// 同上，`ON` 用结构化表达式（可含标量子查询）。
        select_builder& join(join_type type, identifier_parts table, std::string_view alias, sql::expr on);

        /// 追加 JOIN 派生表（子查询），生成 `JOIN (subquery) AS {alias} ON ...`；`alias` 必填。
        select_builder& join(join_type type, statement query, std::string_view alias, fragment on);

        /// 同上，`ON` 用结构化表达式。
        select_builder& join(join_type type, statement query, std::string_view alias, sql::expr on);

        /// 追加 JOIN 原始 SQL 表来源；`alias` 非空时生成 `AS {alias}`，`on` 为空时不输出 ON。
        /// 若 `source` 含 MySQL 索引提示，别名同样须写在 `source` 内且位于提示之前，不要依赖 `alias`。
        select_builder& join_raw(join_type type, fragment source, std::string_view alias, fragment on);

        /// 同上，`ON` 用结构化表达式。
        select_builder& join_raw(join_type type, fragment source, std::string_view alias, sql::expr on);

        /// 追加 `JOIN ... USING (col, ...)`。
        select_builder& join_using(join_type type,
                                   identifier_parts table,
                                   std::string_view alias,
                                   std::initializer_list<identifier_parts> columns);

        /// 追加 `JOIN (subquery) AS alias USING (col, ...)`；`alias` 必填。
        select_builder& join_using(join_type type,
                                   statement query,
                                   std::string_view alias,
                                   std::initializer_list<identifier_parts> columns);

        /// 追加一个 WHERE 条件（非空片段按 AND 合并）。
        select_builder& where(fragment cond);

        /// 追加一个结构化 WHERE 条件（如 \ref db::sql::eq 的 expr 重载 / 标量子查询）。
        select_builder& where(sql::expr cond);

        /// 按已登记 DTO 的成员生成 WHERE 等值条件；`mode` 必须显式传入：
        /// \ref db::sql::dto_null_mode::compare 把 `std::optional` 空值生成 `IS NULL`，
        /// \ref db::sql::dto_null_mode::skip 跳过空 optional 列（过滤式匹配）。
        /// 其余规则见 \ref db::sql::dto_eq；至少传一个列名，未命中/空列名/空清单或 skip
        /// 下全部被跳过抛 `std::invalid_argument`。
        template <typename T>
            requires dto_row<T>
        select_builder&
        where_eq(T const& dto, sql::dto_null_mode mode, std::span<identifier_parts const> cols)
        {
            return where(sql::dto_eq(dto, mode, cols));
        }

        /// 同上，便于 `where_eq(dto, mode, "id", "tenant_id")` 写法。
        template <typename T, typename... Cols>
            requires(dto_row<T> && sizeof...(Cols) > 0 && (std::is_constructible_v<identifier_parts, Cols> && ...))
        select_builder&
        where_eq(T const& dto, sql::dto_null_mode mode, Cols&&... cols)
        {
            return where(sql::dto_eq(dto, mode, std::forward<Cols>(cols)...));
        }

        /// 同上，便于 `where_eq(dto, mode, { "id", "tenant_id" })` 写法。
        template <typename T>
            requires dto_row<T>
        select_builder&
        where_eq(T const& dto, sql::dto_null_mode mode, std::initializer_list<identifier_parts> cols)
        {
            return where(sql::dto_eq(dto, mode, cols));
        }

        /// 仅在 `enabled` 为真时追加 WHERE 条件（空片段始终跳过）。
        /// \warning `cond` 会**先于**判断被求值；需要延迟构造（如解引用 optional）时用下面的工厂重载。
        select_builder& where_if(bool enabled, fragment cond);

        /// 同 \ref where_if(bool, fragment)，接受结构化表达式。
        select_builder& where_if(bool enabled, sql::expr cond);

        /// 仅在 `enabled` 为真时调用 `factory()` 并把其返回的片段追加进 WHERE；
        /// disabled 时 `factory` 不会被调用，可安全解引用 optional 或避免构造昂贵片段。
        template <typename F>
            requires(std::is_invocable_r_v<fragment, F&> || std::is_invocable_r_v<sql::expr, F&>)
        select_builder&
        where_if(bool enabled, F&& factory)
        {
            if (enabled)
            {
                return where(std::invoke(std::forward<F>(factory)));
            }
            return *this;
        }

        /// 追加 GROUP BY 列。
        select_builder& group_by(identifier_parts col);

        /// 追加 GROUP BY 表达式。
        select_builder& group_by(sql::expr e);

        /// 按 DTO 成员指针追加 GROUP BY 列；列名走 \ref db::dto_column_name（别名优先）。
        /// `qualifier` 非空时作为表限定前缀（如 `"u"` → `u.col`）。
        template <auto Member>
        select_builder&
        group_by(std::string_view qualifier = {})
        {
            return group_by(sql::detail::dto_column_identifier<Member>(qualifier));
        }

        /// 追加 HAVING 条件（非空片段按 AND 合并）。
        select_builder& having(fragment cond);

        /// 追加结构化 HAVING 条件（如 `cmp(expr, expr)`）。
        select_builder& having(sql::expr cond);

        /// 仅在 `enabled` 为真时追加 HAVING 条件（空片段始终跳过）。
        /// \warning 同 \ref where_if(bool, fragment)：`cond` 会先被求值。
        select_builder& having_if(bool enabled, fragment cond);

        /// 同 \ref having_if(bool, fragment)，接受结构化表达式。
        select_builder& having_if(bool enabled, sql::expr cond);

        /// 仅在 `enabled` 为真时调用 `factory()` 并把其返回的片段追加进 HAVING。
        template <typename F>
            requires(std::is_invocable_r_v<fragment, F&> || std::is_invocable_r_v<sql::expr, F&>)
        select_builder&
        having_if(bool enabled, F&& factory)
        {
            if (enabled)
            {
                return having(std::invoke(std::forward<F>(factory)));
            }
            return *this;
        }

        /// 追加排序键（\ref db::sql::order_keys）。
        select_builder& order_by(sql::order_keys keys);

        /// 追加单列排序。
        select_builder& order_by(identifier_parts col, bool desc = false);

        /// 追加表达式排序。
        select_builder& order_by(sql::expr e, bool desc = false);

        /// 按 DTO 成员指针追加单列排序；列名走 \ref db::dto_column_name（别名优先）。
        /// `qualifier` 可作表限定前缀（如 `"u"` → `u.col`），`desc` 为真降序。
        template <auto Member>
        select_builder&
        order_by(std::string_view qualifier = {}, bool desc = false)
        {
            return order_by(sql::detail::dto_column_identifier<Member>(qualifier), desc);
        }

        /// 仅接受 `bool` 的方向形式（`order_by<&T::m>(true)`），避免字符串字面量被当作方向。
        template <auto Member, typename Desc>
            requires std::is_same_v<std::remove_cvref_t<Desc>, bool>
        select_builder&
        order_by(Desc desc)
        {
            return order_by(sql::detail::dto_column_identifier<Member>({}), static_cast<bool>(desc));
        }

        /// 请求分页：执行时由后端方言决定语法（`LIMIT` / `OFFSET ... FETCH` 等）。
        select_builder& limit(std::int64_t count);

        /// 请求偏移：执行时由后端方言决定语法。
        select_builder& offset(std::int64_t count);

        /// 追加 `[NOT] EXISTS (subquery)` 条件；子查询在执行时由同一方言递归编译。
        select_builder& where_exists(statement query);
        select_builder& where_not_exists(statement query);

        /// 追加 `{column} [NOT] IN (subquery)` 条件。
        select_builder& where_in(identifier_parts column, statement query);
        select_builder& where_not_in(identifier_parts column, statement query);

        /// 请求排他行锁（`FOR UPDATE`），可选 `NOWAIT` / `SKIP LOCKED`。
        /// 语法由方言决定；不支持的方言（如 SQLite）在执行时抛 `std::invalid_argument`。
        select_builder& for_update(bool nowait = false, bool skip_locked = false);

        /// 请求共享行锁（`FOR SHARE`）；参数语义同 \ref for_update。
        select_builder& for_share(bool nowait = false, bool skip_locked = false);

        /// 追加 CTE；执行时渲染成 `WITH name AS (...) <select>`。
        select_builder& with(cte_parts cte);
        select_builder& with(std::initializer_list<cte_parts> ctes);
        /// 追加 CTE 并标记 `WITH RECURSIVE`。
        select_builder& with_recursive(cte_parts cte);

        /// 组装为 \ref db::statement。列 / FROM 缺失时抛 `std::invalid_argument`。
        /// 分页 / 行锁 / 子查询 / CTE 意图原样记录，执行时才由后端方言渲染。
        statement build() const;

        /// 等价于 \ref build()：让 `sess.query(builder)` / `sess.stmt(builder)` /
        /// `sess.render(builder)` 直接接收 builder。
        operator statement() const
        {
            return build();
        }

      private:
        struct impl;
        friend std::unique_ptr<impl>& get_impl(select_builder& self);
        friend std::unique_ptr<impl> const& get_impl(select_builder const& self);
        std::unique_ptr<impl> impl_;
    };

    /// SQL 构造子命名空间：`select()` 是 SELECT 组装入口。
    namespace sql
    {
        HTTPLIB_API select_builder select();
    } // namespace sql

} // namespace httplib::db
