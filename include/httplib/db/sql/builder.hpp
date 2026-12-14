#pragma once

#include "httplib/db/sql/dsl.hpp"
#include "httplib/db/sql/expr.hpp"
#include "httplib/db/sql/fragment.hpp"
#include "httplib/db/sql/statement.hpp"
#include "httplib/dto/alias.hpp"
#include "httplib/export.hpp"
#include <algorithm>
#include <array>
#include <boost/describe/members.hpp>
#include <boost/mp11/algorithm.hpp>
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
#include <vector>

/// \brief 语句组装器：SELECT / INSERT / UPDATE / DELETE。
/// \details
/// 每个 builder 只累积**结构化子句**（列 / FROM / JOIN / WHERE / 分页 / upsert / CTE……），
/// `build()` 返回 \ref db::statement，builder 也可隐式转换为 statement（`sess.query(builder)`
/// 等价于 `sess.query(builder.build())`）。把 statement 交给 `session::query` / `session::stmt` 时，
/// 由会话后端的 `dialect::compile` 在执行前把子句渲染成该后端的 SQL（如 MySQL / SQLite 的
/// `LIMIT ? OFFSET ?`、SQL Server 的 `OFFSET ... FETCH`）。因此 builder、statement 都与具体
/// 数据库无关，调用方不需要知道后端类型；方言也能拿到子句结构，从而整句重写（如 MERGE）。
/// \n
/// 所有标识符（表/列/别名/CTE 名）都走 `{name}` 占位，渲染时由执行后端按方言引用；
/// 值参数走 `:name` 占位。计算列用 \ref db::sql::expr（\c expr.hpp）。
/// \n
/// 每个 builder 只持有自己的 \ref db::select_parts 等子句结构（`build()` 直接把它交给
/// \ref db::statement），不另存一份字段。SELECT / UPDATE / DELETE 共用的 WHERE 与
/// 排序分页由 \ref db::where_parts / \ref db::tail_parts 表达，追加规则只在
/// `lib/db/sql/builder/` 里实现一次。
/// \n
/// 动态条件推荐用 \ref select_builder::where 与 \ref select_builder::where_if：
/// 前者把非空片段按 AND 追加，后者仅在条件成立时追加。

namespace httplib::db
{

    namespace sql
    {
        namespace detail
        {
            /// DTO WHERE 等值条件里识别 std::optional 成员（nullopt 渲染成 IS NULL）。
            template <typename T>
            struct dto_is_optional : std::false_type
            {
            };

            template <typename T>
            struct dto_is_optional<std::optional<T>> : std::true_type
            {
                using value_type = T;
            };

            template <typename T>
            inline constexpr bool dto_is_optional_v = dto_is_optional<std::remove_cvref_t<T>>::value;

            /// 对每个请求列名，在 DTO 描述成员中查找并生成等值条件；保留请求列顺序。
            /// 空列清单、空标识符、未知列名或成员类型不可绑定时抛 std::invalid_argument。
            template <typename T, typename Append>
            void
            dto_eq_each(T const& dto, std::span<identifier_parts const> cols, Append&& append)
            {
                using dto_type = std::remove_cvref_t<T>;
                if (cols.empty())
                {
                    throw std::invalid_argument("db::sql::dto_eq: at least one column is required");
                }
                for (auto const& column : cols)
                {
                    if (column.empty())
                    {
                        throw std::invalid_argument("db::sql::dto_eq: empty column identifier");
                    }
                    auto const& wanted = column[column.size() - 1];
                    bool matched = false;
                    boost::mp11::mp_for_each<
                        boost::describe::describe_members<dto_type, ::httplib::detail::dto_member_mods>>(
                        [&](auto Md)
                        {
                            using member_type = std::remove_cvref_t<decltype(Md)>;
                            if (matched || ::httplib::detail::dto_field_name_of<member_type>() != wanted)
                            {
                                return;
                            }
                            auto const& value = dto.*(member_type::pointer);
                            using value_type = std::remove_cvref_t<decltype(value)>;
                            if constexpr (dto_is_optional_v<value_type>)
                            {
                                using inner_type = typename dto_is_optional<value_type>::value_type;
                                if constexpr (requires(inner_type const& v) { to_param(v); })
                                {
                                    matched = true;
                                    if (value.has_value())
                                    {
                                        append(sql::eq(*value, column));
                                    }
                                    else
                                    {
                                        append(sql::is_null(column));
                                    }
                                }
                                else
                                {
                                    throw std::invalid_argument("db::sql::dto_eq: DTO member '" + wanted
                                                                + "' type cannot be bound as a SQL value");
                                }
                            }
                            else if constexpr (requires(value_type const& v) { to_param(v); })
                            {
                                matched = true;
                                append(sql::eq(value, column));
                            }
                            else
                            {
                                throw std::invalid_argument("db::sql::dto_eq: DTO member '" + wanted
                                                            + "' type cannot be bound as a SQL value");
                            }
                        });
                    if (!matched)
                    {
                        throw std::invalid_argument("db::sql::dto_eq: column '" + wanted
                                                    + "' does not match any member of the DTO");
                    }
                }
            }
        } // namespace detail

        /// 由已登记 DTO 按指定列名生成等值条件（多个列按请求顺序以 AND 合并）；
        /// `std::optional` 空值生成 `{col} IS NULL`，有值生成 `{col} = :v`。
        /// 列名比较标识符最后一段（`"id"` 与 `"t.id"` 都匹配成员/别名 `id`），条件里使用
        /// 传入的限定列；列名未命中、空列清单或成员类型不可绑定为 SQL 值时抛
        /// `std::invalid_argument`。
        template <dto_row T>
        expr
        dto_eq(T const& dto, std::span<identifier_parts const> cols)
        {
            static_assert(::httplib::dto_names_unique_v<T>, "httplib: DTO where requires unique member names/aliases");
            std::vector<expr> parts;
            parts.reserve(cols.size());
            detail::dto_eq_each(dto, cols, [&parts](expr e) { parts.emplace_back(std::move(e)); });
            return and_(std::span<expr const>(parts.data(), parts.size()));
        }

        /// 同上，便于 `dto_eq(dto, { "id", "tenant_id" })` 写法。
        template <dto_row T>
        expr
        dto_eq(T const& dto, std::initializer_list<identifier_parts> cols)
        {
            return dto_eq(dto, std::span<identifier_parts const>(cols.begin(), cols.size()));
        }

        /// 同上，便于 `dto_eq(dto, "id", "tenant_id")` 写法。
        template <dto_row T, typename... Cols>
            requires(sizeof...(Cols) > 0 && (std::is_constructible_v<identifier_parts, Cols> && ...))
        expr
        dto_eq(T const& dto, Cols&&... cols)
        {
            std::array<identifier_parts, sizeof...(Cols)> parts { identifier_parts(std::forward<Cols>(cols))... };
            return dto_eq(dto, std::span<identifier_parts const>(parts.data(), parts.size()));
        }
    } // namespace sql

    /// \brief SELECT 组装器。
    class HTTPLIB_API select_builder
    {
      public:
        /// JOIN 类型别名（定义在 \ref db::join_type）。
        using join_type = db::join_type;

        select_builder() = default;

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

        /// 由已登记的 DTO 按成员推导列清单（顺序与别名同 \ref insert_builder::values(rows)）；
        /// `qualifier` 非空时给每列加前缀，如 `columns<user>("u")` → `u.id, u.name`。
        template <typename T>
            requires sql::dto_row<T>
        select_builder&
        columns(std::string_view qualifier = {})
        {
            auto cols = sql::dto_columns<T>();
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

        /// 追加 JOIN；`on` 为空时不输出 ON（如 CROSS JOIN）。
        select_builder& join(join_type type, identifier_parts table, std::string_view alias, fragment on);

        /// 同上，`ON` 用结构化表达式（可含标量子查询）。
        select_builder& join(join_type type, identifier_parts table, std::string_view alias, sql::expr on);

        /// 追加 JOIN 派生表（子查询），生成 `JOIN (subquery) AS {alias} ON ...`；`alias` 必填。
        select_builder& join(join_type type, statement query, std::string_view alias, fragment on);

        /// 同上，`ON` 用结构化表达式。
        select_builder& join(join_type type, statement query, std::string_view alias, sql::expr on);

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

        /// 按已登记 DTO 的成员生成 WHERE 等值条件（列名匹配与空值规则见
        /// \ref db::sql::dto_eq）；至少传一个列名，未命中/空列名抛 `std::invalid_argument`。
        template <typename T>
            requires sql::dto_row<T>
        select_builder&
        where_eq(T const& dto, std::span<identifier_parts const> cols)
        {
            return where(sql::dto_eq(dto, cols));
        }

        /// 同上，便于 `where_eq(dto, "id", "tenant_id")` 写法。
        template <typename T, typename... Cols>
            requires(sql::dto_row<T> && sizeof...(Cols) > 0 && (std::is_constructible_v<identifier_parts, Cols> && ...))
        select_builder&
        where_eq(T const& dto, Cols&&... cols)
        {
            return where(sql::dto_eq(dto, std::forward<Cols>(cols)...));
        }

        /// 同上，便于 `where_eq(dto, { "id", "tenant_id" })` 写法。
        template <typename T>
            requires sql::dto_row<T>
        select_builder&
        where_eq(T const& dto, std::initializer_list<identifier_parts> cols)
        {
            return where(sql::dto_eq(dto, cols));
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
        select_parts parts_;
        std::optional<with_parts> with_;
    };

    /// \brief INSERT 组装器。
    class HTTPLIB_API insert_builder
    {
      public:
        explicit insert_builder(identifier_parts table);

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

        /// 由已登记的 DTO 按成员推导列清单（顺序与别名同 \ref values(rows)）。
        template <typename T>
            requires sql::dto_row<T>
        insert_builder&
        columns()
        {
            auto cols = sql::dto_columns<T>();
            return columns(std::span<identifier_parts const>(cols.data(), cols.size()));
        }

        /// 追加原始 VALUES 片段（通常传 \ref db::sql::values_clause 的产物）。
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
            parts_.columns.assign({ std::forward<Cols>(columns)... });
            return values(std::move(vals));
        }

        /// 由已登记的 DTO 行集合构造结构化 VALUES：列名按成员顺序 / 别名推导，
        /// 省去手写 tuple 类型、列清单和 emplace_back 顺序三份重复。
        template <typename Rows>
            requires(sql::dto_row<std::decay_t<decltype(*std::begin(std::declval<Rows const&>()))>>)
        insert_builder&
        values(Rows const& rows)
        {
            using row_type = std::decay_t<decltype(*std::begin(rows))>;
            parts_.columns = sql::dto_columns<row_type>();
            return values(sql::make_values(rows));
        }

        /// 插入单条已登记 DTO：等价于传只含这一行的集合（列清单与值均按成员推导）。
        template <typename T>
            requires sql::dto_row<T>
        insert_builder&
        values(T const& dto)
        {
            std::span<T const> rows(&dto, 1);
            parts_.columns = sql::dto_columns<T>();
            return values(sql::make_values(rows));
        }

        /// `INSERT INTO t (cols) <select>`；与 \ref values 二选一（同时设置会在 `build()` 抛错）。
        insert_builder& from_select(statement query);

        /// 追加原始尾部片段（如需手写数据库专有语法）。常规 upsert 请用
        /// \ref on_conflict_update 交给后端方言生成。
        insert_builder& tail(fragment extra);

        /// 请求 upsert（最通用形态）：完整描述冲突键、要更新的列与动作。
        insert_builder& on_conflict_update(upsert_parts intent);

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

        /// 由已登记的 DTO 推导 upsert：`target` 是冲突键列（按最后一段匹配 DTO 成员），
        /// 更新列为 DTO 中除冲突键外的成员（顺序与别名同 values(rows)）。未出现在 DTO
        /// 里的冲突键原样传给方言；无冲突键或全部 DTO 列都被排除时抛 `std::invalid_argument`。
        template <typename T>
            requires sql::dto_row<T>
        insert_builder&
        on_conflict_update(T const&, std::span<identifier_parts const> target)
        {
            static_assert(::httplib::dto_names_unique_v<T>, "httplib: DTO upsert requires unique member names/aliases");
            if (target.empty())
            {
                throw std::invalid_argument("db: reflected upsert requires at least one conflict target column");
            }
            auto cols = sql::dto_columns<T>();
            std::vector<identifier_parts> updates;
            updates.reserve(cols.size());
            for (auto& col : cols)
            {
                auto const& name = col[col.size() - 1];
                auto const conflict_key
                    = std::any_of(target.begin(),
                                  target.end(),
                                  [&name](identifier_parts const& t) { return !t.empty() && t[t.size() - 1] == name; });
                if (!conflict_key)
                {
                    updates.push_back(std::move(col));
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
            requires(sql::dto_row<T> && sizeof...(Cols) > 0 && (std::is_constructible_v<identifier_parts, Cols> && ...))
        insert_builder&
        on_conflict_update(T const& dto, Cols&&... target)
        {
            std::array<identifier_parts, sizeof...(Cols)> targets { identifier_parts(std::forward<Cols>(target))... };
            return on_conflict_update(dto, std::span<identifier_parts const>(targets.data(), targets.size()));
        }

        /// 同上，便于 `on_conflict_update(dto, { "id", "tenant_id" })` 写法。
        template <typename T>
            requires sql::dto_row<T>
        insert_builder&
        on_conflict_update(T const& dto, std::initializer_list<identifier_parts> target)
        {
            return on_conflict_update(dto, std::span<identifier_parts const>(target.begin(), target.size()));
        }

        /// 冲突时执行赋值表达式（覆盖 \ref upsert_parts::updates），可引用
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

        /// 追加已登记 DTO 的全部列作 `RETURNING` / `OUTPUT`（列名与顺序同 values(rows)）。
        template <typename T>
            requires sql::dto_row<T>
        insert_builder&
        returning()
        {
            auto cols = sql::dto_columns<T>();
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
        insert_parts parts_;
        std::optional<with_parts> with_;
    };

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

        /// 同 \ref set(T const&)，但跳过给定列；按列名匹配（`"id"` 与 `"t.id"` 都匹配
        /// 列 `id`，比较最后一段）。常用于写回整行时排除主键 / 自动维护列。
        template <typename T>
            requires sql::dto_row<T>
        update_builder&
        set_except(T const& dto, std::span<identifier_parts const> excluded)
        {
            static_assert(::httplib::dto_names_unique_v<T>, "httplib: DTO update requires unique member names/aliases");
            boost::mp11::mp_for_each<boost::describe::describe_members<T, ::httplib::detail::dto_member_mods>>(
                [this, &dto, excluded](auto Md)
                {
                    using member_type = std::remove_cvref_t<decltype(Md)>;
                    auto const name = ::httplib::detail::dto_field_name_of<member_type>();
                    auto const skipped = std::any_of(excluded.begin(),
                                                     excluded.end(),
                                                     [name](identifier_parts const& col)
                                                     { return !col.empty() && col[col.size() - 1] == name; });
                    if (!skipped)
                    {
                        set(name, dto.*(member_type::pointer));
                    }
                });
            return *this;
        }

        /// 同 \ref set_except(T const&, std::span<identifier_parts const>)，便于
        /// `set_except(dto, "id", "created_at")` 写法。
        template <typename T, typename... Cols>
            requires(sql::dto_row<T> && sizeof...(Cols) > 0 && (std::is_constructible_v<identifier_parts, Cols> && ...))
        update_builder&
        set_except(T const& dto, Cols&&... cols)
        {
            std::array<identifier_parts, sizeof...(Cols)> excluded { identifier_parts(std::forward<Cols>(cols))... };
            return set_except(dto, std::span<identifier_parts const>(excluded.data(), excluded.size()));
        }

        /// 同 \ref set_except(T const&, std::span<identifier_parts const>)，便于
        /// `set_except(dto, { "id", "created_at" })` 写法。
        template <typename T>
            requires sql::dto_row<T>
        update_builder&
        set_except(T const& dto, std::initializer_list<identifier_parts> excluded)
        {
            return set_except(dto, std::span<identifier_parts const>(excluded.begin(), excluded.size()));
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

    /// \brief DELETE 组装器。
    class HTTPLIB_API delete_builder
    {
      public:
        /// `alias` 非空时生成 `DELETE FROM {table} AS {alias} ...`（目标表别名，方言支持时使用）。
        explicit delete_builder(identifier_parts table, std::string_view alias = {});

        /// 追加多表 DELETE 的来源：渲染成 `DELETE FROM t USING {table} [AS alias] ...`。
        /// 可多次调用追加多个来源；不支持的方言（SQLite / SQL Server）执行时抛错。
        delete_builder& using_(identifier_parts table, std::string_view alias = {});

        /// 同上，来源是派生表（子查询），`alias` 必填。
        delete_builder& using_(statement query, std::string_view alias);

        /// 追加 WHERE 条件。
        delete_builder& where(fragment cond);

        /// 追加结构化 WHERE 条件。
        delete_builder& where(sql::expr cond);

        /// 按已登记 DTO 的成员生成 WHERE 等值条件（列名匹配与空值规则见
        /// \ref db::sql::dto_eq）；至少传一个列名，未命中/空列名抛 `std::invalid_argument`。
        template <typename T>
            requires sql::dto_row<T>
        delete_builder&
        where_eq(T const& dto, std::span<identifier_parts const> cols)
        {
            return where(sql::dto_eq(dto, cols));
        }

        /// 同上，便于 `where_eq(dto, "id", "tenant_id")` 写法。
        template <typename T, typename... Cols>
            requires(sql::dto_row<T> && sizeof...(Cols) > 0 && (std::is_constructible_v<identifier_parts, Cols> && ...))
        delete_builder&
        where_eq(T const& dto, Cols&&... cols)
        {
            return where(sql::dto_eq(dto, std::forward<Cols>(cols)...));
        }

        /// 同上，便于 `where_eq(dto, { "id", "tenant_id" })` 写法。
        template <typename T>
            requires sql::dto_row<T>
        delete_builder&
        where_eq(T const& dto, std::initializer_list<identifier_parts> cols)
        {
            return where(sql::dto_eq(dto, cols));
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

        /// 追加已登记 DTO 的全部列作 `RETURNING` / `OUTPUT`（列名与顺序同 values(rows)）。
        template <typename T>
            requires sql::dto_row<T>
        delete_builder&
        returning()
        {
            auto cols = sql::dto_columns<T>();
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
        delete_parts parts_;
        std::optional<with_parts> with_;
    };

    /// \brief 集合运算组装器：`UNION [ALL]` / `INTERSECT [ALL]` / `EXCEPT [ALL]`。
    /// \details
    /// 第一条子语句由构造函数给出，之后用 `append` 或便捷方法追加。参与运算的子语句
    /// 必须是 SELECT 或另一个集合运算；整体可带 `ORDER BY` / `LIMIT` / `OFFSET` 与 CTE。
    class HTTPLIB_API compound_builder
    {
      public:
        explicit compound_builder(statement first);

        /// 追加一个集合运算（最通用形态）。
        compound_builder& append(set_op op, statement query);

        compound_builder& union_(statement query);
        compound_builder& union_all(statement query);
        compound_builder& intersect(statement query);
        compound_builder& intersect_all(statement query);
        compound_builder& except_(statement query);
        compound_builder& except_all(statement query);

        /// 整体结果的排序（语法由方言决定）。
        compound_builder& order_by(sql::order_keys keys);
        compound_builder& order_by(identifier_parts col, bool desc = false);
        compound_builder& order_by(sql::expr e, bool desc = false);

        /// 整体结果的分页（语法由方言决定）。
        compound_builder& limit(std::int64_t count);
        compound_builder& offset(std::int64_t count);

        /// 追加 CTE；执行时渲染成 `WITH name AS (...) <compound>`。
        compound_builder& with(cte_parts cte);
        compound_builder& with(std::initializer_list<cte_parts> ctes);
        compound_builder& with_recursive(cte_parts cte);

        /// 组装为 \ref db::statement。没有任何右操作数时抛 `std::invalid_argument`。
        statement build() const;

        /// 等价于 \ref build()：session 的 query / stmt / render 可直接接收 builder。
        operator statement() const
        {
            return build();
        }

      private:
        compound_parts parts_;
        std::optional<with_parts> with_;
    };

    /// SQL 构造子命名空间：语句入口、表达式与条件、片段拼装同处 \c db::sql。
    namespace sql
    {
        HTTPLIB_API select_builder select();

        HTTPLIB_API insert_builder insert_into(identifier_parts table);

        /// \param alias 非空时生成 `UPDATE t AS x ...`（目标表别名；方言支持时使用）。
        HTTPLIB_API update_builder update(identifier_parts table, std::string_view alias = {});

        /// \param alias 非空时生成 `DELETE FROM t AS x ...`（目标表别名；方言支持时使用）。
        HTTPLIB_API delete_builder delete_from(identifier_parts table, std::string_view alias = {});

        /// 以 \p first 为第一条子语句开始一个集合运算。
        HTTPLIB_API compound_builder compound(statement first);
    } // namespace sql

} // namespace httplib::db
