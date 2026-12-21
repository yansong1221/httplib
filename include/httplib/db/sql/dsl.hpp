#pragma once

#include "httplib/db/conversion.hpp"
#include "httplib/db/sql/fragment.hpp"
#include "httplib/db/sql/statement.hpp"
#include "httplib/export.hpp"
#include <array>
#include <cstddef>
#include <initializer_list>
#include <iterator>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

/// \brief SQL 片段拼装工具：占位符生成、ORDER BY、批量 VALUES 与 CTE。
/// \details
/// 本头只产出 \ref fragment（文本 + 绑定），不做条件构造：条件（`eq` / `cmp` / `in_` /
/// `between` / `is_null` / `like` / `and_` / `or_` / `&&` / `||`）以及比较运算符、LIKE 转义
/// 一律属于 \ref expr 表达式模型，见 \c expr.hpp。这里保留的是「拼 SQL 文本」这件独立的事：
/// 排序子句、批量插入 VALUES、CTE，以及手工拼装时生成唯一占位符片段的 `make_ident` /
/// `make_param` / `render_params`。
/// \n
/// 只拼原始 SQL 的调用方包含本头即可，不必付表达式模板的实例化成本。

namespace httplib::db
{

    /// SQL 构造 DSL 子命名空间：把 `order_by` / `values_clause` / `join` 等短自由函数
    /// 与 `db::` 里的类型名隔开，避免 ADL 与 `using namespace` 时的重名冲突。
    namespace sql
    {

        namespace detail
        {
            /// 由 DTO 成员指针构造列标识符：列名走 \ref db::dto_column_name（`db` 作用域别名优先），
            /// `qualifier` 非空时作为前导标识符段（可含点号，如 `"u"` / `"s.u"`）。
            template <auto Member>
            identifier_parts
            dto_column_identifier(std::string_view qualifier)
            {
                identifier_parts col(::httplib::db::dto_column_name<Member>());
                if (qualifier.empty())
                {
                    return col;
                }
                identifier_parts prefix(qualifier);
                identifier_parts out;
                out.reserve(prefix.size() + col.size());
                for (auto const& seg : prefix)
                {
                    out.push_back(seg);
                }
                for (auto const& seg : col)
                {
                    out.push_back(seg);
                }
                return out;
            }
        } // namespace detail

        // ---- 占位符片段 ----
        /// 生成一个已登记标识符绑定的引用片段：文本是进程内唯一的 `{col_N}` 占位符，
        /// `bind_ident` 已绑定到 `parts`。各段按标识符白名单校验，非法时抛
        /// \ref error::invalid_identifier。可直接用 `+=` / `join` 与其他片段拼接，
        /// 或作为 `from_raw` / `join_raw` 等接收 `fragment` 的入口的输入。
        HTTPLIB_API fragment make_ident(identifier_parts parts);

        /// `make_param` 的重载：传入已封送好的 \ref db::param（不再调用 `to_param`）。
        /// 生成进程内唯一的 `:v_N` 占位符并完成命名值绑定。
        HTTPLIB_API fragment make_param(::httplib::db::param value);

        /// 生成一个已绑定值的参数占位片段：值经 \ref to_param 封送后，生成进程内唯一的
        /// `:v_N` 占位符并完成命名值绑定；可直接用 `+=` / `join` 与其他片段拼接。
        template <typename T>
        fragment
        make_param(T&& value)
        {
            return make_param(::httplib::db::to_param(std::forward<T>(value)));
        }

        /// 把值集合渲染成逗号分隔的绑定参数片段：每个值经 \ref make_param 生成唯一的
        /// `:v_N` 占位符并完成绑定，文本形如 `:v_1, :v_2`，**不含**外层括号、
        /// `IN` / `VALUES` 等关键字。空集合返回空片段（不生成 `()`，空集合短路由调用方
        /// 自行保证）。`Range` 不能是字符串或字符串视图，避免被逐字符绑定。
        template <typename Range>
            requires(!std::is_convertible_v<Range const&, std::string_view>) && requires(Range const& values) {
                std::begin(values);
                std::end(values);
            }
        fragment
        render_params(Range const& values)
        {
            std::vector<fragment> parts;
            for (auto const& value : values)
            {
                parts.push_back(make_param(value));
            }
            return join(", ", std::span<fragment const>(parts));
        }

        // ---- 排序 ----
        /// 生成 `{col}[ DESC]` 单列排序片段；列用 identifier_parts 传入，方向缺省为升序。
        /// 完整 ORDER BY 子句请用 \ref order_by；只封装标准语法（排序键 + 方向），
        /// 不含 NULLS FIRST/LAST、COLLATE 等方言扩展；
        /// 分页（LIMIT/OFFSET）语法有方言差异，同样不在此提供。
        HTTPLIB_API fragment order_clause(identifier_parts parts, bool desc = false);

        /// 排序键列表：\ref order_by 的键集合。支持聚合初始化
        /// `order_keys{{"t.a"}, {"t.b", true}}`，也支持链式追加
        /// `order_keys{}.add("t.a").add("t.b", true)`（列可直接传点分字符串，
        /// 升序可省略方向）。
        class HTTPLIB_API order_keys
        {
          public:
            /// 排序键：列 + 方向；列可直接传点分字符串（identifier_parts 隐式转换）。
            struct order_key
            {
                identifier_parts parts;
                bool desc = false;
            };

            order_keys();

            order_keys(std::initializer_list<order_key> keys);

            /// 追加一个排序键；desc 缺省为升序。
            order_keys& add(identifier_parts parts, bool desc = false);

            std::vector<order_key>::const_iterator begin() const noexcept;

            std::vector<order_key>::const_iterator end() const noexcept;

            std::size_t size() const noexcept;

            bool empty() const noexcept;

          private:
            std::vector<order_key> keys_;
        };

        /// 生成完整 ` ORDER BY {col}[ DESC], ...` 子句片段；键按传入顺序以 ", " 连接，
        /// 空列表返回空片段（不输出子句）。
        /// 只封装标准语法，方言扩展与分页见 \ref order_clause 说明。
        HTTPLIB_API fragment order_by(order_keys keys);

        // ---- 批量插入 ----
        /// 把 `std::tuple` 行集合转成结构化 \ref db::insert_values（只含行值）。
        /// `rows` 的元素必须是 std::tuple，列数必须等于传入的 identifier_parts 个数
        /// （列清单本身由 \ref insert_builder::columns 或 \ref values_clause 持有）。
        ///
        /// 结构化而非直接渲染，是为了让执行时的方言能重排 VALUES（如 MERGE 的
        /// `USING (VALUES ...)`），也让 builder 能校验 upsert 列是否属于插入列。
        template <typename Rows, typename... Cols>
            requires(sizeof...(Cols) > 0 && (std::is_constructible_v<identifier_parts, Cols> && ...))
        insert_values
        make_values(Rows const& rows, Cols&&... /*columns*/)
        {
            using row_type = std::decay_t<decltype(*std::begin(rows))>;
            static_assert(requires { std::tuple_size<row_type>::value; }, "make_values: row must be std::tuple");
            constexpr std::size_t ncols = std::tuple_size_v<row_type>;
            static_assert(ncols > 0, "make_values: row must have at least one column");
            static_assert(sizeof...(Cols) == ncols, "make_values: one identifier_parts per column is required");

            insert_values out;
            for (auto const& row : rows)
            {
                std::vector<fragment> cells;
                cells.reserve(ncols);
                std::apply(
                    [&](auto const&... values)
                    {
                        auto append = [&](auto const& value)
                        {
                            cells.push_back(make_param(value));
                        };
                        (append(values), ...);
                    },
                    row);
                out.append_row(std::move(cells));
            }
            return out;
        }

        /// 由 DTO 成员推导列清单：顺序与 describe_members 一致，按 `op` 跳过声明了对应
        /// `HTTPLIB_DTO_COLUMN` 标志的成员；列名取 `httplib::dto::db` 作用域别名，没绑就回退
        /// 通用别名，再回退成员名（解析在 \ref detail::member_name）。该操作下没有可用成员时抛
        /// `std::invalid_argument`。
        template <dto_row T>
        std::vector<identifier_parts>
        dto_columns(column_operation op)
        {
            std::vector<identifier_parts> cols;
            ::httplib::db::detail::for_each_member<T>(op, [&cols](auto, std::string_view name)
                                                      { cols.emplace_back(name); });
            return cols;
        }

        /// DTO 行集合 → 结构化 VALUES：绑定值按成员声明顺序，与
        /// \ref dto_columns \c (column_operation::insert) 的列顺序一致（跳过 `skip_insert` 成员）；
        /// optional 空值落 NULL。列清单由调用方（insert_builder::values）用 dto_columns 设置。
        template <typename Rows>
            requires dto_row<std::decay_t<decltype(*std::begin(std::declval<Rows const&>()))>>
        insert_values
        make_values(Rows const& rows)
        {
            using row_type = std::decay_t<decltype(*std::begin(rows))>;
            insert_values out;
            for (auto const& row : rows)
            {
                std::vector<fragment> cells;
                ::httplib::db::detail::for_each_member<row_type>(
                    column_operation::insert,
                    [&](auto Md, std::string_view)
                    {
                        cells.push_back(make_param(row.*(std::remove_cvref_t<decltype(Md)>::pointer)));
                    });
                out.append_row(std::move(cells));
            }
            return out;
        }

        /// 渲染 `({col}, ...)` 列清单；空列表返回空片段。
        HTTPLIB_API fragment render_columns(std::span<identifier_parts const> columns);

        /// 把结构化行值 + 列清单渲染成标准 `({col}, ...) VALUES (...), (...)` 片段；
        /// 列清单为空时输出 `VALUES (...)`，没有行时返回空片段。
        HTTPLIB_API fragment render_values(insert_values const& values, std::span<identifier_parts const> columns);

        /// 生成 `({col}, ...) VALUES (:v, ...), (...)` 批量插入片段。
        /// `rows` 的元素必须是 std::tuple，列数必须等于传入的 identifier_parts 个数；
        /// 空集合返回空片段。每列用一个 identifier_parts 表示其标识符段列表，
        /// 如 `db::identifier_parts{"t", "id"}`；每行每列各占一个绑定参数，
        /// 行数受后端单语句参数上限约束，调用方需自行分批。
        template <typename Rows, typename... Cols>
            requires(sizeof...(Cols) > 0 && (std::is_constructible_v<identifier_parts, Cols> && ...))
        fragment
        values_clause(Rows const& rows, Cols&&... columns)
        {
            std::array<identifier_parts, sizeof...(Cols)> cols { columns... };
            return render_values(make_values(rows, columns...), cols);
        }

        // ---- CTE ----
        /// 构造一条 CTE：`name [(columns)] AS (query)`。
        HTTPLIB_API cte_parts cte(identifier_parts name, statement query);

        /// 同上，带列别名。
        HTTPLIB_API cte_parts cte(identifier_parts name,
                                  std::initializer_list<identifier_parts> columns,
                                  statement query);

    } // namespace sql

} // namespace httplib::db
