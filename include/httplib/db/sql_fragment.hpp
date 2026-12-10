#pragma once

#include "binder.hpp"
#include "httplib/config.hpp"
#include "httplib/db/error.hpp"
#include "httplib/db/exception.hpp"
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

namespace httplib::db
{

    /// LIKE 的默认转义符，与 \ref sql_fragment::like 生成的 `ESCAPE` 子句配套。
    inline constexpr char like_escape = '~';

    /**
     * \brief 一段可组合的 SQL 文本和它的绑定参数。
     * \details
     * 文本里的 `:name` 是值占位符，`{name}` 是标识符占位符（MyBatis 风格）；两者词法隔离。
     * `bind()` 登记值，`bind_ident()` 登记标识符（表名、列名等），
     * 与值绑定一样区分命名/位置两种形式：`bind("n", v)` / `bind(v)` 对应
     * `bind_ident("n", db::make_identifier_parts( ... ))` / `bind_ident(db::make_identifier_parts( ... ))`。
     * 标识符在渲染时由后端 \ref backend::quote_identifier 按方言引用后内联，
     * 不进入值参数；标识符的命名/位置两种形式不能混用。`{}` 内不是标识符形态（含空格、引号等）
     * 时按普通文本处理，ODBC 转义序列（`{fn NOW()}`、`{call p(?)}`）因此仍原样传给驱动。
     * \n
     * 也可以不建片段，直接把 \ref bind_ident 作为
     * `session::query(...)` / `prepared_statement::execute(...)` 的变参传入。
     * \n
     * 构造只接受 `std::string_view`（内部深拷贝成 `std::string`）。`char const*` / `std::string`
     * 转换成 `sql_fragment` 需要两次用户定义转换，因此不会与 `session::query(std::string_view)`
     * 等重载产生二义性；字面量写法见 \ref literals。
     * \n
     * 命名参数与位置参数不能混用：在同一个片段内 `bind()` 混用、或两个片段 `+=` 合并时混用，
     * 都会立即抛 \ref error::mixed_parameters；片段内命名参数重名时后者覆盖，跨片段合并时
     * 重名则抛 \ref error::duplicate_parameter。位置参数按合并顺序消费。
     * \n
     * 多段拼接可用 \ref join。交给 `session::query` / `session::stmt` 执行时，会先按该后端的
     * 词法规则（注释、引号）解析占位符：SQL 里的命名占位符缺绑定值会抛
     * \ref error::unbound_parameter，位置参数个数与占位符对不上会抛
     * \ref error::parameter_count_mismatch；反过来，`bind()` 了但 SQL 里没出现的命名参数会被忽略。
     * \n
     * \warning 片段只对**绑定值**做参数化；直接 `+=` 拼进来的表名/列名仍是原文，不会被转义。
     *          外部输入请在 SQL 里写 `{name}` 并调用 \ref bind_ident（命名式传 name，位置式只传 parts）。
     * \warning blob 参数以非拥有视图存储，调用方需保证缓冲区在 `query` / `stmt` 返回前有效
     *          （与 \ref bind 一致）。
     */
    class HTTPLIB_API sql_fragment
    {
      public:
        sql_fragment() = default;
        sql_fragment(std::string_view text);

        /// 追加原始 SQL 文本（不插入空格，也不解析占位符）。
        sql_fragment& operator+=(std::string_view text);

        /// 合并另一段的文本与参数；命名参数重名抛 \ref error::duplicate_parameter，
        /// 命名标识符重名抛 \ref error::duplicate_identifier，
        /// 命名/位置混用抛 \ref error::mixed_parameters。
        sql_fragment& operator+=(sql_fragment const& other);

        /// 绑定参数：`name` 非空为命名绑定，空 `name` 为位置绑定（按 `:name` 出现顺序消费）。
        /// 同一个片段内重复绑定同名参数会覆盖旧值；命名/位置混用会立即抛 \ref error::mixed_parameters。
        template <typename T>
        sql_fragment&
        bind(std::string_view name, T&& value)
        {
            detail::collect(binds_, detail::make_param_arg(name, detail::to_param(std::forward<T>(value))));
            return *this;
        }

        /// 追加一个位置参数（按 `:name` 占位符出现顺序消费）；命名/位置混用会立即抛异常。
        template <typename T>
        sql_fragment&
        bind(T&& value)
        {
            detail::collect(binds_, detail::make_param_arg(detail::to_param(std::forward<T>(value))));
            return *this;
        }

        /// 位置式：登记一个标识符段列表，按 `{name}` 占位符在 SQL 里的出现顺序消费。
        /// 一次调用对应一个占位符：`bind_ident(db::make_identifier_parts("col"))` 或
        /// `bind_ident(db::make_identifier_parts("users", "name"))`（限定名）；
        /// 点分字符串可隐式转换，`bind_ident("t.user")` 等价按 '.' 拆段。
        sql_fragment&
        bind_ident(identifier_parts parts)
        {
            detail::collect(idents_, detail::make_identifier_arg({}, std::move(parts)));
            return *this;
        }

        /// 命名式：首参数是占位名，第二个参数是标识符段列表
        /// （如 `bind_ident("c", db::make_identifier_parts("users", "name"))`）。
        /// 点分字符串可隐式转换，`bind_ident("c", "t.user")` 等价按 '.' 拆段。
        /// 各段分别按方言引用后用 `.` 连接。两种模式不能混用。
        /// 只接受字母/数字/下划线，且首字符不能是数字；非法输入抛 \ref error::invalid_identifier。
        sql_fragment&
        bind_ident(std::string_view name, identifier_parts parts)
        {
            detail::collect(idents_, detail::make_identifier_arg(name, std::move(parts)));
            return *this;
        }

        /// 片段是否为空（文本、值绑定、标识符绑定都没有）。
        bool
        empty() const noexcept;

        /// 比较运算符；cmp 只接受这里的枚举，不接受自由字符串，避免注入面。
        enum class cmp_op
        {
            eq, ///< 等于：`=`
            ne, ///< 不等于：`<>`
            lt, ///< 小于：`<`
            le, ///< 小于等于：`<=`
            gt, ///< 大于：`>`
            ge  ///< 大于等于：`>=`
        };

        /// 生成 `{col} = :v` 条件片段；列用 identifier_parts 传入（如 `make_identifier_parts("t", "col")`）。
        /// 标识符与值都用唯一名字登记，可直接放进 `and_()` 合并。
        template <typename T>
        static sql_fragment
        eq(T&& value, identifier_parts parts);

        /// 生成 `{col} {op} :v` 条件片段；op 只接受 \ref cmp_op 枚举，不接受自由字符串。
        /// 列用 identifier_parts 传入。
        template <typename T>
        static sql_fragment
        cmp(cmp_op op, T&& value, identifier_parts parts);

        /// 生成 `{col} IN (:v0, ...)`：值集合在前，列用 identifier_parts 传入。
        /// 空集合生成 `1 = 0`，调用方无需判空。
        template <typename Range>
        static sql_fragment
        in_clause(Range const& values, identifier_parts parts);

        /// 生成 `{col} IS NULL` 条件片段；列用 identifier_parts 传入。
        /// 标识符用唯一名字登记，可直接放进 `and_()` 合并。
        static sql_fragment
        is_null(identifier_parts parts);

        /// 生成 `{col} IS NOT NULL` 条件片段；列用 identifier_parts 传入。
        static sql_fragment
        is_not_null(identifier_parts parts);

        /// 生成 `{col} LIKE :v ESCAPE '<escape>'` 条件片段；列用 identifier_parts 传入。
        /// pattern 是绑定值：传 \ref escape_like(value, escape) 的结果做模糊匹配，
        /// 或自行拼接 `escape_like(prefix, escape) + "%"` 等做前缀/后缀匹配；
        /// pattern 里的字面转义符必须已按 `escape` 转义，`%` / `_` 保留即通配符。
        /// `escape` 必须与 pattern 实际使用的转义符一致，否则后端会静默误读 pattern；
        /// 默认 '~' 使各后端（含 SQLite，其无默认转义符）行为一致。
        /// `escape` 仅接受可见 ASCII 且不得为 `'` / `\`（两者会破坏 SQL 字面量），
        /// 非法值抛 std::invalid_argument。
        static sql_fragment
        like(std::string_view pattern, identifier_parts parts, char escape = like_escape);

        /// 生成 `{col}[ DESC]` 单列排序片段；列用 identifier_parts 传入，方向缺省为升序。
        /// 完整 ORDER BY 子句请用 \ref order_by；只封装标准语法（排序键 + 方向），
        /// 不含 NULLS FIRST/LAST、COLLATE 等方言扩展；
        /// 分页（LIMIT/OFFSET）语法有方言差异，同样不在此提供。
        static sql_fragment
        order_clause(identifier_parts parts, bool desc = false);

        /// 排序键列表：\ref order_by 的键集合。支持聚合初始化
        /// `order_keys{{"t.a"}, {"t.b", true}}`，也支持链式追加
        /// `order_keys{}.add("t.a").add("t.b", true)`（列可直接传点分字符串，
        /// 升序可省略方向）。
        class order_keys
        {
          public:
            struct order_key; ///< 排序键：列 + 方向，完整定义见私有区。

            order_keys() = default;

            order_keys(std::initializer_list<order_key> keys)
            {
                keys_.reserve(keys.size());
                for (auto const& key : keys)
                {
                    keys_.push_back(key);
                }
            }

            /// 追加一个排序键；desc 缺省为升序。
            order_keys&
            add(identifier_parts parts, bool desc = false)
            {
                keys_.push_back({ std::move(parts), desc });
                return *this;
            }

            auto
            begin() const noexcept
            {
                return keys_.begin();
            }

            auto
            end() const noexcept
            {
                return keys_.end();
            }

            std::size_t
            size() const noexcept
            {
                return keys_.size();
            }

            bool
            empty() const noexcept
            {
                return keys_.empty();
            }

          private:
            /// 排序键：列 + 方向；列可直接传点分字符串（identifier_parts 隐式转换）。
            struct order_key
            {
                identifier_parts parts;
                bool desc = false;
            };

            std::vector<order_key> keys_;
        };

        /// 生成完整 ` ORDER BY {col}[ DESC], ...` 子句片段；键按传入顺序以 ", " 连接，
        /// 空列表返回空片段（不输出子句）。
        /// 只封装标准语法，方言扩展与分页见 \ref order_clause 说明。
        static sql_fragment
        order_by(order_keys keys);

        /// 生成 `({col}, ...) VALUES (:v, ...), (...)` 批量插入片段。
        /// `rows` 的元素必须是 std::tuple，列数必须等于传入的 identifier_parts 个数；
        /// 空集合返回空片段。每列用一个 identifier_parts 表示其标识符段列表，
        /// 如 `db::make_identifier_parts("t", "id")`；每行每列各占一个绑定参数，
        /// 行数受后端单语句参数上限约束，调用方需自行分批。
        template <typename Rows, typename... Cols>
            requires(sizeof...(Cols) > 0 && (std::is_same_v<std::decay_t<Cols>, identifier_parts> && ...))
        static sql_fragment
        values_clause(Rows const& rows, Cols&&... columns);

        /// 用 ` AND ` 连接非空片段；单个片段不加括号，零个返回空片段。
        static sql_fragment
        and_(std::initializer_list<sql_fragment> parts);

        /// 用 ` OR ` 连接非空片段；规则同 \ref and_。
        static sql_fragment
        or_(std::initializer_list<sql_fragment> parts);

        std::string const& text() const;

        std::span<detail::param_arg const> binds() const;

        /// 已登记的标识符绑定（命名式或位置式）。
        std::span<detail::identifier_arg const> identifiers() const;

        /// 一个占位符：`name` 是裸名（给绑定 API 用），`text` 是带语法的完整 token（给 SQL 拼接用）。
        /// 手工拼装条件的调用方用 \ref unique_ident / \ref unique_param 生成，保证进程内全局唯一。
        struct bind_token
        {
            std::string name; ///< `col_7` / `v_8`
            std::string text; ///< `{col_7}` / `:v_8`
        };

        /// 生成进程内唯一的参数名（线程安全），形如 `hint_7`；命名规则与 `{}`/`:` 语法只在这里维护。
        /// 非法字符被剔除，空名或数字开头补 `_` 前缀。
        static std::string
        unique_bind_name(std::string_view hint = {});

        /// 生成唯一标识符占位符（默认 `{col_N}`；`hint` 仅用于命名可读性）。
        static bind_token
        unique_ident(std::string_view hint = {});

        /// 生成唯一值参数占位符（默认 `:v_N`；`hint` 仅用于命名可读性）。
        static bind_token
        unique_param(std::string_view hint = {});

      private:
        friend class prepared_statement;

        /// 把 cmp_op 映射到固定 SQL 比较文本；未知枚举抛 std::invalid_argument。
        static std::string_view
        cmp_op_text(cmp_op op);

        std::string text_;
        std::vector<detail::param_arg> binds_;
        std::vector<detail::identifier_arg> idents_;
    };

    template <typename T>
    sql_fragment
    sql_fragment::eq(T&& value, identifier_parts parts)
    {
        return cmp(cmp_op::eq, std::forward<T>(value), std::move(parts));
    }

    template <typename T>
    sql_fragment
    sql_fragment::cmp(cmp_op op, T&& value, identifier_parts parts)
    {
        sql_fragment q;
        auto const ident = unique_ident();
        auto const param = unique_param();
        q.bind_ident(ident.name, std::move(parts));
        q.text_ = ident.text + " " + std::string(cmp_op_text(op)) + " " + param.text;
        q.bind(param.name, detail::to_param(std::forward<T>(value)));
        return q;
    }

    template <typename Range>
    sql_fragment
    sql_fragment::in_clause(Range const& values, identifier_parts parts)
    {
        std::vector<detail::param> params;
        for (auto const& value : values)
        {
            params.push_back(detail::to_param(value));
        }
        if (params.empty())
        {
            return sql_fragment { "1 = 0" };
        }

        sql_fragment q;
        auto const ident = unique_ident();
        q.bind_ident(ident.name, std::move(parts));
        std::string text = ident.text + " IN (";
        for (std::size_t i = 0; i < params.size(); ++i)
        {
            if (i > 0)
            {
                text += ", ";
            }
            auto const param = unique_param();
            text += param.text;
            q.bind(param.name, std::move(params[i]));
        }
        text += ")";
        q.text_ = std::move(text);
        return q;
    }

    template <typename Rows, typename... Cols>
        requires(sizeof...(Cols) > 0 && (std::is_same_v<std::decay_t<Cols>, identifier_parts> && ...))
    sql_fragment
    sql_fragment::values_clause(Rows const& rows, Cols&&... columns)
    {
        using row_type = std::decay_t<decltype(*std::begin(rows))>;
        static_assert(requires { std::tuple_size<row_type>::value; },
                      "sql_fragment::values_clause: row must be std::tuple");
        constexpr std::size_t ncols = std::tuple_size_v<row_type>;
        static_assert(ncols > 0,
                      "sql_fragment::values_clause: row must have at least one column");
        static_assert(sizeof...(Cols) == ncols,
                      "sql_fragment::values_clause: one identifier_parts per column is required");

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

        sql_fragment q;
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
                         q.bind(param.name, detail::to_param(values));
                         ++index;
                     }(),
                     ...);
                },
                row);
            text += ")";
        }

        q.text_ = std::move(text);
        return q;
    }

    inline sql_fragment
    operator+(sql_fragment lhs, sql_fragment const& rhs)
    {
        lhs += rhs;
        return lhs;
    }

    inline sql_fragment
    operator+(sql_fragment lhs, std::string_view rhs)
    {
        lhs += rhs;
        return lhs;
    }

    inline sql_fragment
    operator+(std::string_view lhs, sql_fragment const& rhs)
    {
        sql_fragment out(lhs);
        out += rhs;
        return out;
    }

    /// 等价于 `sql_fragment::and_({lhs, rhs})`。重载运算符不短路，两侧都会求值。
    inline sql_fragment
    operator&&(sql_fragment lhs, sql_fragment const& rhs)
    {
        return sql_fragment::and_({ lhs, rhs });
    }

    /// 等价于 `sql_fragment::or_({lhs, rhs})`。同样不短路。
    inline sql_fragment
    operator||(sql_fragment lhs, sql_fragment const& rhs)
    {
        return sql_fragment::or_({ lhs, rhs });
    }

    /// 用 `sep` 连接多个片段；空序列返回空片段。文本与参数按顺序合并，
    /// 冲突规则与 \ref sql_fragment::operator+= 相同。
    inline sql_fragment
    join(std::string_view sep, std::span<sql_fragment const> parts)
    {
        sql_fragment out;
        bool first = true;
        for (auto const& p : parts)
        {
            if (!first)
            {
                out += sep;
            }
            out += p;
            first = false;
        }
        return out;
    }

    /// 同 \ref join，便于 `join(", ", {a, b})` 写法。
    inline sql_fragment
    join(std::string_view sep, std::initializer_list<sql_fragment> parts)
    {
        return join(sep, std::span<sql_fragment const>(parts.begin(), parts.size()));
    }

    /// SQL 字面量：`using namespace httplib::db::literals; auto q = "SELECT ..."_sql;`
    namespace literals
    {
        inline sql_fragment
        operator""_sql(char const* text, std::size_t len)
        {
            return sql_fragment { std::string_view(text, len) };
        }
    } // namespace literals

    /// 转义 LIKE pattern：转义符 / `%` / `_` 按字面匹配。只做转义，不补通配符；
    /// 模糊匹配请在两侧补 `%`（见 \ref sql_fragment::like）。空串返回空串。
    /// `escape` 默认与 \ref like_escape 一致；传给 \ref sql_fragment::like 时两处必须相同。
    inline std::string
    escape_like(std::string_view value, char escape = like_escape)
    {
        std::string out;
        out.reserve(value.size() * 2);
        for (auto const ch : value)
        {
            if (ch == escape || ch == '%' || ch == '_')
            {
                out.push_back(escape);
            }
            out.push_back(ch);
        }
        return out;
    }

} // namespace httplib::db
