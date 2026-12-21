#pragma once

/// \file
/// \brief INSERT 语句组装器 `db::insert_builder`。

#include "httplib/db/sql/dsl.hpp"
#include "httplib/db/sql/expr/core.hpp"
#include "httplib/db/sql/fragment.hpp"
#include "httplib/db/sql/reflect.hpp"
#include "httplib/db/sql/statement.hpp"
#include "httplib/export.hpp"
#include <algorithm>
#include <array>
#include <initializer_list>
#include <iterator>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <vector>

namespace httplib::db
{

    /// \brief INSERT 组装器。
    class HTTPLIB_API insert_builder
    {
      public:
        explicit insert_builder(identifier_parts table);
        insert_builder(insert_builder const&);
        insert_builder(insert_builder&&) noexcept;
        insert_builder& operator=(insert_builder const&);
        insert_builder& operator=(insert_builder&&) noexcept;
        ~insert_builder();

        /// 追加多个目标列（等价于一次传入 \ref identifier_parts 列表）；列名可直接传字符串。
        template <typename... Cols>
            requires(sizeof...(Cols) > 0 && (std::is_constructible_v<identifier_parts, Cols> && ...))
        insert_builder&
        columns(Cols&&... cols)
        {
            return columns(std::initializer_list<identifier_parts> { identifier_parts(std::forward<Cols>(cols))... });
        }

        /// 设置目标列清单，生成 `INSERT INTO t ({col}, ...)`。
        /// 结构化 VALUES 与 \ref from_select 共用这份列清单。
        insert_builder& columns(std::span<identifier_parts const> columns);
        insert_builder& columns(std::initializer_list<identifier_parts> columns);

        /// 由已登记的 DTO 按成员推导列清单（顺序与别名同 \ref values(rows)）；
        /// 跳过声明 `httplib::db::skip_insert` 的成员，没有可用成员时抛 `std::invalid_argument`。
        template <typename T>
            requires dto_row<T>
        insert_builder&
        columns()
        {
            auto cols = sql::dto_columns<T>(column_operation::insert);
            return columns(std::span<identifier_parts const>(cols.data(), cols.size()));
        }

        /// 追加原始 VALUES 片段（通常传 \ref db::sql::values_clause 的产物；其 DTO 重载
        /// `values_clause(dto_rows)` 可直接生成带列清单的完整片段）。
        insert_builder& values(fragment values);

        /// 结构化行值（通常是 \ref db::sql::make_values 的产物）；列清单用 \ref columns。
        insert_builder& values(insert_values v);

        /// 由 `std::tuple` 行集合直接构造结构化 VALUES，并同时设置列清单。
        template <typename Rows, typename... Cols>
            requires(sizeof...(Cols) > 0 && (std::is_constructible_v<identifier_parts, Cols> && ...))
        insert_builder&
        values(Rows const& rows, Cols&&... columns)
        {
            auto vals = sql::make_values(rows, columns...);
            this->columns(std::forward<Cols>(columns)...);
            return values(std::move(vals));
        }

        /// 按已登记的 DTO 推断列清单和结构化 VALUES：单条 DTO 与 DTO 行集合共用。
        /// 列名按成员顺序 / 别名推导，跳过 `httplib::db::skip_insert` 成员，省去手写 tuple
        /// 类型、列清单和 emplace_back 顺序三份重复。
        ///
        /// 单模板 + `if constexpr` 分派，避免 VS IntelliSense 在重载决议阶段求值
        /// `dto_row` 时误报“没有匹配的重载”。
        template <typename T>
        insert_builder&
        values(T const& value)
        {
            using value_type = std::remove_cvref_t<T>;
            if constexpr (dto_row<value_type>)
            {
                // 单条 DTO 等价于只含这一行的集合，递归复用行集合分支。
                std::span<value_type const> rows(&value, 1);
                return values(rows);
            }
            else if constexpr (requires { std::begin(value); })
            {
                using row_type = std::decay_t<decltype(*std::begin(value))>;
                if constexpr (dto_row<row_type>)
                {
                    auto cols = sql::dto_columns<row_type>(column_operation::insert);
                    columns(std::span<identifier_parts const>(cols.data(), cols.size()));
                    return values(sql::make_values(value));
                }
                else
                {
                    static_assert(dto_row<row_type>,
                                  "insert_builder::values: row type must be a registered DTO (see HTTPLIB_DTO)");
                    return *this;
                }
            }
            else
            {
                static_assert(dto_row<value_type>,
                              "insert_builder::values: expected a registered DTO or a range of registered DTOs");
                return *this;
            }
        }

        /// `INSERT INTO t (cols) <select>`；与 \ref values 二选一（同时设置会在 `build()` 抛错）。
        insert_builder& from_select(statement query);

        /// 追加原始尾部片段（如需手写数据库专有语法）。常规 upsert 请用
        /// \ref on_conflict_update 交给后端方言生成。
        insert_builder& tail(fragment extra);

        /// 请求 upsert（无显式冲突键）：冲突时更新给定的列，冲突目标交给后端隐含处理
        /// （MySQL 用主键，SQLite 作用于任意唯一约束）。
        insert_builder& on_conflict_update(std::span<identifier_parts const> columns);

        /// 同上，便于 `on_conflict_update({ "name", "age" })` 写法。
        insert_builder& on_conflict_update(std::initializer_list<identifier_parts> columns);

        /// 请求 upsert，并显式给出冲突键（唯一约束 / 主键的列）。SQLite 用它生成
        /// `ON CONFLICT (target) DO UPDATE`；MySQL 会忽略该键（按主键判断冲突）。
        insert_builder& on_conflict_update(std::span<identifier_parts const> target,
                                           std::span<identifier_parts const> update);

        /// 同上，便于 `on_conflict_update({ "id" }, { "name" })` 写法。
        insert_builder& on_conflict_update(std::initializer_list<identifier_parts> target,
                                           std::initializer_list<identifier_parts> update);

        /// 由已登记的 DTO 推导 upsert，冲突键取 \ref HTTPLIB_DTO_KEY 声明的键成员（按声明顺序）；
        /// 更新列规则同下方显式 `target` 版本。没有声明键时抛 `std::invalid_argument`。
        template <typename T>
            requires dto_row<T>
        insert_builder&
        on_conflict_update(T const& dto)
        {
            auto const target = sql::detail::dto_key_columns<T>();
            return on_conflict_update(dto, std::span<identifier_parts const>(target.data(), target.size()));
        }

        /// 由已登记的 DTO 推导 upsert：`target` 是冲突键列（按最后一段匹配 DTO 成员），
        /// 更新列为 DTO 中参与 INSERT 的列去掉冲突键、且未声明 `httplib::db::skip_update`
        /// 的成员（顺序与别名同 values(rows)）。未出现在 DTO 里的冲突键原样传给方言；
        /// 无冲突键或没有剩下的更新列时抛 `std::invalid_argument`。
        template <typename T>
            requires dto_row<T>
        insert_builder&
        on_conflict_update(T const&, std::span<identifier_parts const> target)
        {
            if (target.empty())
            {
                throw std::invalid_argument("db: reflected upsert requires at least one conflict target column");
            }
            auto const cols = sql::dto_columns<T>(column_operation::insert);
            auto const updatable = sql::dto_columns<T>(column_operation::update);
            std::vector<identifier_parts> updates;
            updates.reserve(cols.size());
            for (auto& col : cols)
            {
                auto const& name = col[col.size() - 1];
                auto const conflict_key
                    = std::any_of(target.begin(),
                                  target.end(),
                                  [&name](identifier_parts const& t) { return !t.empty() && t[t.size() - 1] == name; });
                if (conflict_key)
                {
                    continue;
                }
                auto const can_update = std::any_of(updatable.begin(),
                                                    updatable.end(),
                                                    [&name](identifier_parts const& u)
                                                    { return !u.empty() && u[u.size() - 1] == name; });
                if (can_update)
                {
                    updates.push_back(col);
                }
            }
            if (updates.empty())
            {
                throw std::invalid_argument(
                    "db: reflected upsert has no update columns left after excluding the conflict target");
            }
            return on_conflict_update(std::span<identifier_parts const>(target.begin(), target.size()),
                                      std::span<identifier_parts const>(updates.data(), updates.size()));
        }

        /// 同上，便于 `on_conflict_update(dto, "id")` 写法。
        template <typename T, typename... Cols>
            requires(dto_row<T> && sizeof...(Cols) > 0 && (std::is_constructible_v<identifier_parts, Cols> && ...))
        insert_builder&
        on_conflict_update(T const& dto, Cols&&... target)
        {
            std::array<identifier_parts, sizeof...(Cols)> targets { identifier_parts(std::forward<Cols>(target))... };
            return on_conflict_update(dto, std::span<identifier_parts const>(targets.data(), targets.size()));
        }

        /// 同上，便于 `on_conflict_update(dto, { "id", "tenant_id" })` 写法。
        template <typename T>
            requires dto_row<T>
        insert_builder&
        on_conflict_update(T const& dto, std::initializer_list<identifier_parts> target)
        {
            return on_conflict_update(dto, std::span<identifier_parts const>(target.begin(), target.size()));
        }

        /// 冲突时执行赋值表达式（覆盖冲突更新表达式），可引用
        /// \ref db::sql::incoming(col) 表示“本次插入提出的值”。
        insert_builder& on_conflict_set(std::initializer_list<sql::expr> updates);

        /// 冲突时什么都不做（`DO NOTHING`；MySQL 用 `INSERT IGNORE` 模拟）。
        /// 可选显式冲突键；空表示交给后端隐含处理。
        insert_builder& on_conflict_do_nothing();
        insert_builder& on_conflict_do_nothing(std::span<identifier_parts const> target);
        insert_builder& on_conflict_do_nothing(std::initializer_list<identifier_parts> target);

        /// 追加 `RETURNING` / `OUTPUT` 列（语法与位置由方言决定；MySQL 不支持，执行时抛错）。
        insert_builder& returning(std::span<identifier_parts const> columns);
        insert_builder& returning(std::initializer_list<identifier_parts> columns);

        /// 追加已登记 DTO 中参与 SELECT 的列作 `RETURNING` / `OUTPUT`（跳过
        /// `httplib::db::skip_select` 成员；列名与顺序同 select_builder::columns）。
        template <typename T>
            requires dto_row<T>
        insert_builder&
        returning()
        {
            auto cols = sql::dto_columns<T>(column_operation::select);
            return returning(std::span<identifier_parts const>(cols.data(), cols.size()));
        }

        /// 追加 CTE；执行时渲染成 `WITH name AS (...) <insert>`。
        insert_builder& with(cte_parts cte);
        insert_builder& with(std::initializer_list<cte_parts> ctes);
        insert_builder& with_recursive(cte_parts cte);

        /// 组装为 \ref db::statement。表缺失、或 VALUES / SELECT 都缺失时抛
        /// `std::invalid_argument`。upsert / RETURNING / CTE 意图原样记录。
        statement build() const;

        /// 等价于 \ref build()：session 的 query / stmt / render 可直接接收 builder。
        operator statement() const
        {
            return build();
        }

      private:
        struct impl;
        friend std::unique_ptr<impl>& get_impl(insert_builder& self);
        friend std::unique_ptr<impl> const& get_impl(insert_builder const& self);
        std::unique_ptr<impl> impl_;
    };

    namespace sql
    {
        HTTPLIB_API insert_builder insert_into(identifier_parts table);

        /// 由 \ref HTTPLIB_DTO_TABLE 声明的表名构造 INSERT 组装器。
        template <dto_row T>
        insert_builder
        insert_into()
        {
            return insert_builder(identifier_parts(table_name<T>()));
        }
    } // namespace sql

} // namespace httplib::db
