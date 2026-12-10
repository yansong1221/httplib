#pragma once

#include "httplib/db/sql/fragment.hpp"
#include <array>
#include <cstddef>
#include <initializer_list>
#include <iterator>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

/// \brief SQL 条件构造 DSL：比较 / IN / LIKE / NULL 判定 / ORDER BY / 批量 VALUES，
///        以及把片段按 AND / OR 组合的运算符。
/// \details 全部建立在 \ref fragment 之上，只用到它的公开接口（bind / bind_ident / +=），
///          因此 \ref fragment 本身不需要知道条件语法。只拼原始 SQL 的调用方不必包含本头。

namespace httplib::db
{

    // ---- 组合运算符（与 fragment 同命名空间，供 ADL 解析）----
    /// 等价于 `sql::and_({lhs, rhs})`。重载运算符不短路，两侧都会求值。
    HTTPLIB_API fragment
    operator&&(fragment lhs, fragment const& rhs);

    /// 等价于 `sql::or_({lhs, rhs})`。同样不短路。
    HTTPLIB_API fragment
    operator||(fragment lhs, fragment const& rhs);

    /// SQL 构造 DSL 子命名空间：把 `eq` / `like` / `join` 等短自由函数
    /// 与 `db::` 里的类型名隔开，避免 ADL 与 `using namespace` 时的重名冲突。
    namespace sql
    {

        // ---- 占位符与类型 ----
        /// LIKE 的默认转义符，与 \ref like 生成的 `ESCAPE` 子句配套。
        inline constexpr char like_escape = '~';

        /// 比较运算符；\ref cmp 只接受这里的枚举，不接受自由字符串，避免注入面。
        enum class cmp_op
        {
            eq, ///< 等于：`=`
            ne, ///< 不等于：`<>`
            lt, ///< 小于：`<`
            le, ///< 小于等于：`<=`
            gt, ///< 大于：`>`
            ge  ///< 大于等于：`>=`
        };

        /// 一个占位符：`name` 是裸名（给绑定 API 用），`text` 是带语法的完整 token（给 SQL 拼接用）。
        /// 手工拼装条件的调用方用 \ref unique_ident / \ref unique_param 生成，保证进程内全局唯一。
        struct bind_token
        {
            std::string name; ///< `col_7` / `v_8`
            std::string text; ///< `{col_7}` / `:v_8`
        };

        /// 生成进程内唯一的参数名（线程安全），形如 `hint_7`；命名规则与 `{}`/`:` 语法只在这里维护。
        /// 非法字符被剔除，空名或数字开头补 `_` 前缀。
        HTTPLIB_API std::string
        unique_bind_name(std::string_view hint = {});

        /// 生成唯一标识符占位符（默认 `{col_N}`；`hint` 仅用于命名可读性）。
        HTTPLIB_API bind_token
        unique_ident(std::string_view hint = {});

        /// 生成唯一值参数占位符（默认 `:v_N`；`hint` 仅用于命名可读性）。
        HTTPLIB_API bind_token
        unique_param(std::string_view hint = {});

        namespace detail
        {
            /// 把 cmp_op 映射到固定 SQL 比较文本；未知枚举抛 std::invalid_argument。
            /// 纯映射、无外部状态，做成 constexpr 让 cmp() 的实例化可编译期折叠。
            constexpr std::string_view
            cmp_op_text(cmp_op op)
            {
                switch (op)
                {
                    case cmp_op::eq: return "=";
                    case cmp_op::ne: return "<>";
                    case cmp_op::lt: return "<";
                    case cmp_op::le: return "<=";
                    case cmp_op::gt: return ">";
                    case cmp_op::ge: return ">=";
                }
                throw std::invalid_argument("db: unknown comparison operator");
            }
        } // namespace detail

        // ---- 条件构造 ----
        /// 生成 `{col} {op} :v` 条件片段；op 只接受 \ref cmp_op 枚举，不接受自由字符串。
        /// 列用 identifier_parts 传入。
        template <typename T>
        fragment
        cmp(cmp_op op, T&& value, identifier_parts parts)
        {
            fragment q;
            auto const ident = unique_ident();
            auto const param = unique_param();
            q.bind_ident(ident.name, std::move(parts));
            q += ident.text;
            q += " ";
            q += detail::cmp_op_text(op);
            q += " ";
            q += param.text;
            q.bind(param.name, std::forward<T>(value));
            return q;
        }

        /// 生成 `{col} = :v` 条件片段；列用 identifier_parts 传入（如 `identifier_parts{"t", "col"}`）。
        /// 标识符与值都用唯一名字登记，可直接放进 \ref and_ 合并。
        template <typename T>
        fragment
        eq(T&& value, identifier_parts parts)
        {
            return cmp(cmp_op::eq, std::forward<T>(value), std::move(parts));
        }

        /// 生成 `{col} IN (:v0, ...)`：值集合在前，列用 identifier_parts 传入。
        /// 空集合生成 `1 = 0`，调用方无需判空。
        template <typename Range>
        fragment
        in_clause(Range const& values, identifier_parts parts)
        {
            std::vector<param> params;
            for (auto const& value : values)
            {
                params.push_back(to_param(value));
            }
            if (params.empty())
            {
                return fragment { "1 = 0" };
            }

            fragment q;
            auto const ident = unique_ident();
            q.bind_ident(ident.name, std::move(parts));
            q += ident.text;
            q += " IN (";
            for (std::size_t i = 0; i < params.size(); ++i)
            {
                if (i > 0)
                {
                    q += ", ";
                }
                auto const param = unique_param();
                q += param.text;
                q.bind(param.name, std::move(params[i]));
            }
            q += ")";
            return q;
        }

        /// 生成 `{col} IS NULL` 条件片段；列用 identifier_parts 传入。
        /// 标识符用唯一名字登记，可直接放进 \ref and_ 合并。
        HTTPLIB_API fragment
        is_null(identifier_parts parts);

        /// 生成 `{col} IS NOT NULL` 条件片段；列用 identifier_parts 传入。
        HTTPLIB_API fragment
        is_not_null(identifier_parts parts);

        /// 生成 `{col} LIKE :v ESCAPE '<escape>'` 条件片段；列用 identifier_parts 传入。
        /// pattern 是绑定值：传 \ref escape_like(value, escape) 的结果做模糊匹配，
        /// 或自行拼接 `escape_like(prefix, escape) + "%"` 等做前缀/后缀匹配；
        /// pattern 里的字面转义符必须已按 `escape` 转义，`%` / `_` 保留即通配符。
        /// `escape` 必须与 pattern 实际使用的转义符一致，否则后端会静默误读 pattern；
        /// 默认 '~' 使各后端（含 SQLite，其无默认转义符）行为一致。
        /// `escape` 仅接受可见 ASCII 且不得为 `'` / `\`（两者会破坏 SQL 字面量），
        /// 非法值抛 std::invalid_argument。
        HTTPLIB_API fragment
        like(std::string_view pattern, identifier_parts parts, char escape = like_escape);

        // ---- 排序 ----
        /// 生成 `{col}[ DESC]` 单列排序片段；列用 identifier_parts 传入，方向缺省为升序。
        /// 完整 ORDER BY 子句请用 \ref order_by；只封装标准语法（排序键 + 方向），
        /// 不含 NULLS FIRST/LAST、COLLATE 等方言扩展；
        /// 分页（LIMIT/OFFSET）语法有方言差异，同样不在此提供。
        HTTPLIB_API fragment
        order_clause(identifier_parts parts, bool desc = false);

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
            order_keys&
            add(identifier_parts parts, bool desc = false);

            std::vector<order_key>::const_iterator
            begin() const noexcept;

            std::vector<order_key>::const_iterator
            end() const noexcept;

            std::size_t
            size() const noexcept;

            bool
            empty() const noexcept;

          private:
            std::vector<order_key> keys_;
        };

        /// 生成完整 ` ORDER BY {col}[ DESC], ...` 子句片段；键按传入顺序以 ", " 连接，
        /// 空列表返回空片段（不输出子句）。
        /// 只封装标准语法，方言扩展与分页见 \ref order_clause 说明。
        HTTPLIB_API fragment
        order_by(order_keys keys);

        // ---- 批量插入 ----
        /// 生成 `({col}, ...) VALUES (:v, ...), (...)` 批量插入片段。
        /// `rows` 的元素必须是 std::tuple，列数必须等于传入的 identifier_parts 个数；
        /// 空集合返回空片段。每列用一个 identifier_parts 表示其标识符段列表，
        /// 如 `db::identifier_parts{"t", "id"}`；每行每列各占一个绑定参数，
        /// 行数受后端单语句参数上限约束，调用方需自行分批。
        template <typename Rows, typename... Cols>
            requires(sizeof...(Cols) > 0 && (std::is_same_v<std::decay_t<Cols>, identifier_parts> && ...))
        fragment
        values_clause(Rows const& rows, Cols&&... columns)
        {
            using row_type = std::decay_t<decltype(*std::begin(rows))>;
            static_assert(requires { std::tuple_size<row_type>::value; },
                          "values_clause: row must be std::tuple");
            constexpr std::size_t ncols = std::tuple_size_v<row_type>;
            static_assert(ncols > 0, "values_clause: row must have at least one column");
            static_assert(sizeof...(Cols) == ncols, "values_clause: one identifier_parts per column is required");

            if (std::begin(rows) == std::end(rows))
            {
                return {};
            }

            std::array<bind_token, ncols> idents;
            [&]<std::size_t... Is>(std::index_sequence<Is...>)
            {
                ((idents[Is] = unique_ident()), ...);
            }(std::make_index_sequence<ncols> {});
            std::array<identifier_parts, ncols> cols { std::forward<Cols>(columns)... };

            fragment q;
            for (std::size_t i = 0; i < ncols; ++i)
            {
                q.bind_ident(idents[i].name, std::move(cols[i]));
            }

            std::string text = "(";
            for (std::size_t i = 0; i < ncols; ++i)
            {
                if (i > 0)
                {
                    text += ", ";
                }
                text += idents[i].text;
            }
            text += ") VALUES ";

            bool first_row = true;
            for (auto const& row : rows)
            {
                if (!first_row)
                {
                    text += ", ";
                }
                first_row = false;
                text += "(";
                std::apply(
                    [&](auto const&... values)
                    {
                        std::size_t index = 0;
                        ([&]
                         {
                             if (index > 0)
                             {
                                 text += ", ";
                             }
                             auto const param = unique_param();
                             text += param.text;
                             q.bind(param.name, to_param(values));
                             ++index;
                         }(),
                         ...);
                    },
                    row);
                text += ")";
            }

            q += text;
            return q;
        }

        // ---- 组合与 LIKE 转义 ----
        /// 用 ` AND ` 连接非空片段；单个片段不加括号，零个返回空片段。
        HTTPLIB_API fragment
        and_(std::initializer_list<fragment> parts);

        /// 用 ` OR ` 连接非空片段；规则同 \ref and_。
        HTTPLIB_API fragment
        or_(std::initializer_list<fragment> parts);

        /// 转义 LIKE pattern：转义符 / `%` / `_` 按字面匹配。只做转义，不补通配符；
        /// 模糊匹配请在两侧补 `%`（见 \ref like）。空串返回空串。
        /// `escape` 默认与 \ref like_escape 一致；传给 \ref like 时两处必须相同。
        HTTPLIB_API std::string
        escape_like(std::string_view value, char escape = like_escape);

    } // namespace sql

} // namespace httplib::db
