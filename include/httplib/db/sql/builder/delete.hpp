#pragma once

/// \file
/// \brief DELETE 语句组装器 `db::delete_builder`。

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

    /// \brief DELETE 组装器。
    class HTTPLIB_API delete_builder
    {
      public:
        /// `alias` 非空时生成 `DELETE FROM {table} AS {alias} ...`（目标表别名，方言支持时使用）。
        explicit delete_builder(identifier_parts table, std::string_view alias = {});
        delete_builder(delete_builder const&);
        delete_builder(delete_builder&&) noexcept;
        delete_builder& operator=(delete_builder const&);
        delete_builder& operator=(delete_builder&&) noexcept;
        ~delete_builder();

        /// 追加多表 DELETE 的来源：渲染成 `DELETE FROM t USING {table} [AS alias] ...`。
        /// 可多次调用追加多个来源；不支持的方言（SQLite / SQL Server）执行时抛错。
        delete_builder& using_(identifier_parts table, std::string_view alias = {});

        /// 同上，来源是派生表（子查询），`alias` 必填。
        delete_builder& using_(statement query, std::string_view alias);

        /// 同上，来源是原始 SQL 表来源（表函数 / 索引提示等）。
        /// 若 `source` 含 MySQL 索引提示，别名须写在 `source` 内且位于提示之前，不要依赖 `alias`。
        delete_builder& using_raw(fragment source, std::string_view alias = {});

        /// 由 \ref HTTPLIB_DTO_TABLE 声明的表名追加多表 DELETE 来源；规则同显式表名重载。
        template <dto_row T>
        delete_builder&
        using_(std::string_view alias = {})
        {
            return using_(identifier_parts(sql::table_name<T>()), alias);
        }

        /// 追加 WHERE 条件。
        delete_builder& where(fragment cond);

        /// 追加结构化 WHERE 条件。
        delete_builder& where(sql::expr cond);

        /// 按 \ref HTTPLIB_DTO_KEY 声明的键成员生成 WHERE 等值条件（多个键按声明顺序 AND 合并）；
        /// 行里没有键声明、键成员类型不可绑定或可空键为 `nullopt` 时抛 `std::invalid_argument`。
        /// 规则见 \ref db::sql::dto_key_eq。
        template <typename T>
            requires dto_row<T>
        delete_builder&
        where_key(T const& dto)
        {
            return where(sql::dto_key_eq(dto));
        }

        /// 按已登记 DTO 的成员生成 WHERE 等值条件；`mode` 必须显式传入：
        /// \ref db::sql::dto_null_mode::compare 把 `std::optional` 空值生成 `IS NULL`，
        /// \ref db::sql::dto_null_mode::skip 跳过空 optional 列（过滤式匹配）。
        /// 其余规则见 \ref db::sql::dto_eq；至少传一个列名，未命中/空列名/空清单或 skip
        /// 下全部被跳过抛 `std::invalid_argument`。
        template <typename T>
            requires dto_row<T>
        delete_builder&
        where_eq(T const& dto, sql::dto_null_mode mode, std::span<identifier_parts const> cols)
        {
            return where(sql::dto_eq(dto, mode, cols));
        }

        /// 同上，便于 `where_eq(dto, mode, "id", "tenant_id")` 写法。
        template <typename T, typename... Cols>
            requires(dto_row<T> && sizeof...(Cols) > 0 && (std::is_constructible_v<identifier_parts, Cols> && ...))
        delete_builder&
        where_eq(T const& dto, sql::dto_null_mode mode, Cols&&... cols)
        {
            return where(sql::dto_eq(dto, mode, std::forward<Cols>(cols)...));
        }

        /// 同上，便于 `where_eq(dto, mode, { "id", "tenant_id" })` 写法。
        template <typename T>
            requires dto_row<T>
        delete_builder&
        where_eq(T const& dto, sql::dto_null_mode mode, std::initializer_list<identifier_parts> cols)
        {
            return where(sql::dto_eq(dto, mode, cols));
        }

        /// 仅在 `enabled` 为真时追加 WHERE 条件。
        /// \warning 同 \ref select_builder::where_if(bool, fragment)：`cond` 会先被求值。
        delete_builder& where_if(bool enabled, fragment cond);

        /// 同 \ref where_if(bool, fragment)，接受结构化表达式。
        delete_builder& where_if(bool enabled, sql::expr cond);

        /// 仅在 `enabled` 为真时调用 `factory()` 并追加其返回的条件。
        template <typename F>
            requires(std::is_invocable_r_v<fragment, F&> || std::is_invocable_r_v<sql::expr, F&>)
        delete_builder&
        where_if(bool enabled, F&& factory)
        {
            if (enabled)
            {
                return where(std::invoke(std::forward<F>(factory)));
            }
            return *this;
        }

        /// 追加 `[NOT] EXISTS (subquery)` 条件；子查询在执行时由同一方言递归编译。
        delete_builder& where_exists(statement query);
        delete_builder& where_not_exists(statement query);

        /// 追加 `{column} [NOT] IN (subquery)` 条件。
        delete_builder& where_in(identifier_parts column, statement query);
        delete_builder& where_not_in(identifier_parts column, statement query);

        /// 追加排序（语法由方言决定；多数方言不支持 DELETE 的 ORDER BY）。
        delete_builder& order_by(sql::order_keys keys);
        delete_builder& order_by(identifier_parts col, bool desc = false);
        delete_builder& order_by(sql::expr e, bool desc = false);

        /// 请求限制（语法与支持情况由方言决定；标准 SQL / 多数方言不支持）。
        delete_builder& limit(std::int64_t count);
        delete_builder& offset(std::int64_t count);

        /// 追加 `RETURNING` / `OUTPUT` 列（语法与位置由方言决定；MySQL 不支持，执行时抛错）。
        delete_builder& returning(std::span<identifier_parts const> columns);
        delete_builder& returning(std::initializer_list<identifier_parts> columns);

        /// 追加已登记 DTO 中参与 SELECT 的列作 `RETURNING` / `OUTPUT`（跳过
        /// `httplib::db::skip_select` 成员；列名与顺序同 select_builder::columns）。
        template <typename T>
            requires dto_row<T>
        delete_builder&
        returning()
        {
            auto cols = sql::dto_columns<T>(column_operation::select);
            return returning(std::span<identifier_parts const>(cols.data(), cols.size()));
        }

        /// 追加 CTE；执行时渲染成 `WITH name AS (...) <delete>`。
        delete_builder& with(cte_parts cte);
        delete_builder& with(std::initializer_list<cte_parts> ctes);
        delete_builder& with_recursive(cte_parts cte);

        /// 组装为 \ref db::statement。
        statement build() const;

        /// 等价于 \ref build()：session 的 query / stmt / render 可直接接收 builder。
        operator statement() const
        {
            return build();
        }

      private:
        struct impl;
        friend std::unique_ptr<impl>& get_impl(delete_builder& self);
        friend std::unique_ptr<impl> const& get_impl(delete_builder const& self);
        std::unique_ptr<impl> impl_;
    };

    namespace sql
    {
        /// \param alias 非空时生成 `DELETE FROM t AS x ...`（目标表别名；方言支持时使用）。
        HTTPLIB_API delete_builder delete_from(identifier_parts table, std::string_view alias = {});

        /// 由 \ref HTTPLIB_DTO_TABLE 声明的表名构造 DELETE 组装器。
        /// \param alias 非空时生成 `DELETE FROM t AS x ...`（目标表别名；方言支持时使用）。
        template <dto_row T>
        delete_builder
        delete_from(std::string_view alias = {})
        {
            return delete_from(identifier_parts(table_name<T>()), alias);
        }
    } // namespace sql

} // namespace httplib::db
