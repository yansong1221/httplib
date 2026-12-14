#pragma once

/// \file
/// \brief UPDATE 语句组装器 `db::update_builder`。

#include "httplib/db/sql/builder/reflect.hpp"
#include "httplib/db/sql/dsl.hpp"
#include "httplib/db/sql/expr.hpp"
#include "httplib/db/sql/fragment.hpp"
#include "httplib/db/sql/statement.hpp"
#include "httplib/export.hpp"
#include <array>
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

namespace httplib::db
{

    /// \brief UPDATE 组装器。
    class HTTPLIB_API update_builder
    {
      public:
        /// `alias` 非空时生成 `UPDATE {table} AS {alias} ...`（目标表别名，方言支持时使用）。
        explicit update_builder(identifier_parts table, std::string_view alias = {});

        /// 追加 SET 赋值片段（如 `db::sql::eq(value, {"col"})`）。
        update_builder& set(fragment assignment);

        /// 追加结构化 SET 赋值表达式（\ref db::sql::assign，可含算术 / CASE / 标量子查询）。
        update_builder& set(sql::expr assignment);

        /// 追加 `{column} = value` 赋值；值直接传时自动包成 \ref db::sql::val
        /// （`set("n", 1)` 等价于 `set(assign("n", val(1)))`）。
        template <typename T>
            requires(std::is_same_v<std::decay_t<T>, sql::expr>
                     || requires(T&& v) { to_param(std::forward<T>(v)); })
        update_builder&
        set(identifier_parts column, T&& value)
        {
            return set(sql::assign(std::move(column), std::forward<T>(value)));
        }

        /// 由已登记的 DTO 推导 SET：每个描述成员生成 `{col} = :param`，列名取
        /// \ref HTTPLIB_DTO_ALIAS 别名（无别名用成员名），与 `insert_builder::values(rows)`
        /// 共用同一份登记；`std::optional` 空值写 NULL。可与其它 `set` 重载混用。
        template <typename T>
            requires sql::dto_row<T>
        update_builder&
        set(T const& dto)
        {
            static_assert(::httplib::dto_names_unique_v<T>, "httplib: DTO update requires unique member names/aliases");
            boost::mp11::mp_for_each<boost::describe::describe_members<T, ::httplib::detail::dto_member_mods>>(
                [this, &dto](auto Md)
                {
                    using member_type = std::remove_cvref_t<decltype(Md)>;
                    set(::httplib::detail::dto_field_name_of<member_type>(), dto.*(member_type::pointer));
                });
            return *this;
        }

        /// 同 \ref set(T const&)，但只为给定列生成赋值（按请求顺序）；列名按 DTO 列名 /
        /// 别名匹配标识符最后一段（`"display_name"` 与 `"t.display_name"` 都匹配列
        /// `display_name`），生成的 SET 左值使用 DTO 规范列名（不带限定前缀）。
        /// 空列清单、空标识符、未命中列名或成员类型不可绑定时抛 `std::invalid_argument`。
        template <typename T>
            requires sql::dto_row<T>
        update_builder&
        set(T const& dto, std::span<identifier_parts const> cols)
        {
            static_assert(::httplib::dto_names_unique_v<T>, "httplib: DTO update requires unique member names/aliases");
            if (cols.empty())
            {
                throw std::invalid_argument("db::sql::update_builder::set(dto): at least one column is required");
            }
            for (auto const& column : cols)
            {
                if (column.empty())
                {
                    throw std::invalid_argument("db::sql::update_builder::set(dto): empty column identifier");
                }
                auto const& wanted = column[column.size() - 1];
                bool matched = false;
                boost::mp11::mp_for_each<
                    boost::describe::describe_members<std::remove_cvref_t<T>, ::httplib::detail::dto_member_mods>>(
                    [&](auto Md)
                    {
                        using member_type = std::remove_cvref_t<decltype(Md)>;
                        auto const name = ::httplib::detail::dto_field_name_of<member_type>();
                        if (matched || name != wanted)
                        {
                            return;
                        }
                        auto const& value = dto.*(member_type::pointer);
                        using value_type = std::remove_cvref_t<decltype(value)>;
                        if constexpr (requires(value_type const& v) { to_param(v); })
                        {
                            matched = true;
                            set(name, value);
                        }
                        else
                        {
                            throw std::invalid_argument("db::sql::update_builder::set(dto): DTO member '"
                                                        + std::string(wanted)
                                                        + "' type cannot be bound as a SQL value");
                        }
                    });
                if (!matched)
                {
                    throw std::invalid_argument("db::sql::update_builder::set(dto): column '" + std::string(wanted)
                                                + "' does not match any member of the DTO");
                }
            }
            return *this;
        }

        /// 同 \ref set(T const&, std::span<identifier_parts const>)，便于
        /// `set(dto, "display_name", "parent")` 写法。
        template <typename T, typename... Cols>
            requires(sql::dto_row<T> && sizeof...(Cols) > 0 && (std::is_constructible_v<identifier_parts, Cols> && ...))
        update_builder&
        set(T const& dto, Cols&&... cols)
        {
            std::array<identifier_parts, sizeof...(Cols)> selected { identifier_parts(std::forward<Cols>(cols))... };
            return set(dto, std::span<identifier_parts const>(selected.data(), selected.size()));
        }

        /// 同 \ref set(T const&, std::span<identifier_parts const>)，便于
        /// `set(dto, { "display_name", "parent" })` 写法。
        template <typename T>
            requires sql::dto_row<T>
        update_builder&
        set(T const& dto, std::initializer_list<identifier_parts> cols)
        {
            return set(dto, std::span<identifier_parts const>(cols.begin(), cols.size()));
        }

        /// 追加多表 UPDATE 的来源：渲染成 `UPDATE t SET ... FROM {table} [AS alias] ...`
        /// （MySQL 覆写为逗号列表 `UPDATE t, {table} ...`）。可多次调用追加多个来源。
        update_builder& from(identifier_parts table, std::string_view alias = {});

        /// 同上，来源是派生表（子查询），`alias` 必填。
        update_builder& from(statement query, std::string_view alias);

        /// 追加 WHERE 条件。
        update_builder& where(fragment cond);

        /// 追加结构化 WHERE 条件。
        update_builder& where(sql::expr cond);

        /// 按已登记 DTO 的成员生成 WHERE 等值条件（列名匹配与空值规则见
        /// \ref db::sql::dto_eq）；至少传一个列名，未命中/空列名抛 `std::invalid_argument`。
        template <typename T>
            requires sql::dto_row<T>
        update_builder&
        where_eq(T const& dto, std::span<identifier_parts const> cols)
        {
            return where(sql::dto_eq(dto, cols));
        }

        /// 同上，便于 `where_eq(dto, "id", "tenant_id")` 写法。
        template <typename T, typename... Cols>
            requires(sql::dto_row<T> && sizeof...(Cols) > 0 && (std::is_constructible_v<identifier_parts, Cols> && ...))
        update_builder&
        where_eq(T const& dto, Cols&&... cols)
        {
            return where(sql::dto_eq(dto, std::forward<Cols>(cols)...));
        }

        /// 同上，便于 `where_eq(dto, { "id", "tenant_id" })` 写法。
        template <typename T>
            requires sql::dto_row<T>
        update_builder&
        where_eq(T const& dto, std::initializer_list<identifier_parts> cols)
        {
            return where(sql::dto_eq(dto, cols));
        }

        /// 仅在 `enabled` 为真时追加 WHERE 条件。
        /// \warning 同 \ref select_builder::where_if(bool, fragment)：`cond` 会先被求值。
        update_builder& where_if(bool enabled, fragment cond);

        /// 同 \ref where_if(bool, fragment)，接受结构化表达式。
        update_builder& where_if(bool enabled, sql::expr cond);

        /// 仅在 `enabled` 为真时调用 `factory()` 并追加其返回的条件。
        template <typename F>
            requires(std::is_invocable_r_v<fragment, F&> || std::is_invocable_r_v<sql::expr, F&>)
        update_builder&
        where_if(bool enabled, F&& factory)
        {
            if (enabled)
            {
                return where(std::invoke(std::forward<F>(factory)));
            }
            return *this;
        }

        /// 追加 `[NOT] EXISTS (subquery)` 条件；子查询在执行时由同一方言递归编译。
        update_builder& where_exists(statement query);
        update_builder& where_not_exists(statement query);

        /// 追加 `{column} [NOT] IN (subquery)` 条件。
        update_builder& where_in(identifier_parts column, statement query);
        update_builder& where_not_in(identifier_parts column, statement query);

        /// 追加排序（语法由方言决定；多数方言不支持 UPDATE 的 ORDER BY）。
        update_builder& order_by(sql::order_keys keys);
        update_builder& order_by(identifier_parts col, bool desc = false);
        update_builder& order_by(sql::expr e, bool desc = false);

        /// 请求限制（语法与支持情况由方言决定；标准 SQL / 多数方言不支持）。
        update_builder& limit(std::int64_t count);
        update_builder& offset(std::int64_t count);

        /// 追加 `RETURNING` / `OUTPUT` 列（语法与位置由方言决定；MySQL 不支持，执行时抛错）。
        update_builder& returning(std::span<identifier_parts const> columns);
        update_builder& returning(std::initializer_list<identifier_parts> columns);

        /// 追加已登记 DTO 的全部列作 `RETURNING` / `OUTPUT`（列名与顺序同 values(rows)）。
        template <typename T>
            requires sql::dto_row<T>
        update_builder&
        returning()
        {
            auto cols = sql::dto_columns<T>();
            return returning(std::span<identifier_parts const>(cols.data(), cols.size()));
        }

        /// 追加 CTE；执行时渲染成 `WITH name AS (...) <update>`。
        update_builder& with(cte_parts cte);
        update_builder& with(std::initializer_list<cte_parts> ctes);
        update_builder& with_recursive(cte_parts cte);

        /// 组装为 \ref db::statement。表或 SET 缺失时抛 `std::invalid_argument`。
        statement build() const;

        /// 等价于 \ref build()：session 的 query / stmt / render 可直接接收 builder。
        operator statement() const
        {
            return build();
        }

      private:
        update_parts parts_;
        std::optional<with_parts> with_;
    };

    namespace sql
    {
        /// \param alias 非空时生成 `UPDATE t AS x ...`（目标表别名；方言支持时使用）。
        HTTPLIB_API update_builder update(identifier_parts table, std::string_view alias = {});
    } // namespace sql

} // namespace httplib::db
