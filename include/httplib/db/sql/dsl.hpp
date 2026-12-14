#pragma once

#include "httplib/db/sql/fragment.hpp"
#include "httplib/db/sql/statement.hpp"
#include "httplib/dto/alias.hpp"
#include "httplib/dto/registration.hpp"
#include "httplib/export.hpp"
#include <array>
#include <boost/describe/members.hpp>
#include <boost/mp11/algorithm.hpp>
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
/// 排序子句、批量插入 VALUES、CTE，以及手工拼装时用得到的唯一占位符工具。
/// \n
/// 只拼原始 SQL 的调用方包含本头即可，不必付表达式模板的实例化成本。

namespace httplib::db
{

    /// SQL 构造 DSL 子命名空间：把 `order_by` / `values_clause` / `join` 等短自由函数
    /// 与 `db::` 里的类型名隔开，避免 ADL 与 `using namespace` 时的重名冲突。
    namespace sql
    {

        // ---- 占位符与类型 ----
        /// 一个占位符：`name` 是裸名（给绑定 API 用），`text` 是带语法的完整 token（给 SQL 拼接用）。
        /// 手工拼装条件的调用方用 \ref unique_ident / \ref unique_param 生成，保证进程内全局唯一。
        struct bind_token
        {
            std::string name; ///< `col_7` / `v_8`
            std::string text; ///< `{col_7}` / `:v_8`
        };

        /// 生成唯一标识符占位符（默认 `{col_N}`；`hint` 仅用于命名可读性）。
        HTTPLIB_API bind_token unique_ident(std::string_view hint = {});

        /// 生成唯一值参数占位符（默认 `:v_N`；`hint` 仅用于命名可读性）。
        HTTPLIB_API bind_token unique_param(std::string_view hint = {});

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
                            auto const token = unique_param();
                            fragment cell;
                            cell += token.text;
                            cell.bind(token.name, value);
                            cells.push_back(std::move(cell));
                        };
                        (append(values), ...);
                    },
                    row);
                out.rows.push_back(std::move(cells));
            }
            return out;
        }

        /// 可作为反射插入行：必须已用 HTTPLIB_DTO 登记且描述过成员。
        template <typename T>
        concept dto_row = ::httplib::dto_registered_v<std::decay_t<T>>
                       && ::boost::describe::has_describe_members<std::remove_cvref_t<T>>::value;

        /// 由 DTO 成员推导列清单：顺序与 describe_members 一致，有 HTTPLIB_DTO_ALIAS 用别名。
        template <dto_row T>
        std::vector<identifier_parts>
        dto_columns()
        {
            static_assert(::httplib::dto_names_unique_v<T>,
                          "httplib: DTO mapping requires unique member names/aliases");
            std::vector<identifier_parts> cols;
            boost::mp11::mp_for_each<
                boost::describe::describe_members<std::remove_cvref_t<T>, ::httplib::detail::dto_member_mods>>(
                [&cols](auto Md)
                { cols.emplace_back(::httplib::detail::dto_field_name_of<std::remove_cvref_t<decltype(Md)>>()); });
            return cols;
        }

        /// DTO 行集合 → 结构化 VALUES：绑定值按成员声明顺序，与 \ref dto_columns 的列顺序一致；
        /// optional 空值落 NULL。列清单由调用方（insert_builder::values）用 dto_columns 设置。
        template <typename Rows>
            requires dto_row<std::decay_t<decltype(*std::begin(std::declval<Rows const&>()))>>
        insert_values
        make_values(Rows const& rows)
        {
            using row_type = std::decay_t<decltype(*std::begin(rows))>;
            insert_values out;
            out.rows.reserve(rows.size());
            for (auto const& row : rows)
            {
                std::vector<fragment> cells;
                boost::mp11::mp_for_each<
                    boost::describe::describe_members<row_type, ::httplib::detail::dto_member_mods>>(
                    [&](auto Md)
                    {
                        auto const token = unique_param();
                        fragment cell;
                        cell += token.text;
                        cell.bind(token.name, row.*(std::remove_cvref_t<decltype(Md)>::pointer));
                        cells.push_back(std::move(cell));
                    });
                out.rows.push_back(std::move(cells));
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
