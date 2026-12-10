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

    /**
     * \brief 一段可组合的 SQL 文本和它的绑定参数。
     * \details
     * 文本里的 `:name` 是值占位符，`{name}` 是标识符占位符（MyBatis 风格）；两者词法隔离。
     * `bind()` 登记值，`bind_ident()` / `bind_ident_named()` 登记标识符（表名、列名等），
     * 与值绑定一样区分命名/位置两种形式：`bind("n", v)` / `bind(v)` 对应
     * `bind_ident_named("n", part...)` / `bind_ident(part...)`。
     * 标识符在渲染时由后端 \ref backend::quote_identifier 按方言引用后内联，
     * 不进入值参数；标识符的命名/位置两种形式不能混用。`{}` 内不是标识符形态（含空格、引号等）
     * 时按普通文本处理，ODBC 转义序列（`{fn NOW()}`、`{call p(?)}`）因此仍原样传给驱动。
     * \n
     * 也可以不建片段，直接把 \ref bind_ident / \ref bind_ident_named 作为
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
     *          外部输入请在 SQL 里写 `{name}` 并调用 \ref bind_ident_named（或位置式 \ref bind_ident）。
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
            auto v = detail::to_param(std::forward<T>(value));
            if (name.empty())
            {
                return bind_positional(std::move(v));
            }
            return bind_named(name, std::move(v));
        }

        /// 追加一个位置参数（按 `:name` 占位符出现顺序消费）；命名/位置混用会立即抛异常。
        template <typename T>
        sql_fragment&
        bind(T&& value)
        {
            return bind_positional(detail::to_param(std::forward<T>(value)));
        }

        /// 位置式：登记一个或多个标识符段，按 `{name}` 占位符在 SQL 里的出现顺序消费。
        /// 一次调用对应一个占位符：`bind_ident("col")` 或 `bind_ident("users", "name")`（限定名）。
        template <typename... Ts>
            requires(sizeof...(Ts) > 0)
        sql_fragment&
        bind_ident(Ts&&... parts)
        {
            append_ident({}, { std::string_view(std::forward<Ts>(parts))... });
            return *this;
        }

        /// 命名式：首参数是占位名，其余是要引用的标识符段
        /// （如 `bind_ident_named("c", "users", "name")` → `{c}` 渲染为 `"users"."name"`）。
        /// 各段分别按方言引用后用 `.` 连接。两种模式不能混用。
        /// 只接受字母/数字/下划线，且首字符不能是数字；非法输入抛 \ref error::invalid_identifier。
        template <typename... Ts>
            requires(sizeof...(Ts) > 0)
        sql_fragment&
        bind_ident_named(std::string_view name, Ts&&... parts)
        {
            append_ident(name, { std::string_view(std::forward<Ts>(parts))... });
            return *this;
        }

        /// 片段是否为空（文本、值绑定、标识符绑定都没有）。
        bool
        empty() const noexcept;

        /// 生成 `{col} = :v` 条件片段：值在前，后面是可变数量的标识符段，
        /// 支持 `eq(v, "col")` 与 `eq(v, "t", "col")` 两种写法。
        /// 标识符与值都用唯一名字登记，可直接放进 `and_()` 合并。
        template <typename T, typename... Cols>
            requires(sizeof...(Cols) > 0)
        static sql_fragment
        eq(T&& value, Cols&&... columns);

        /// 生成 `{col} IN (:v0, ...)`：值集合在前，后面是可变数量的标识符段，
        /// 与 \ref eq 同形：`in_clause(values, "col")`、`in_clause(values, "t", "col")`。
        /// 空集合生成 `1 = 0`，调用方无需判空。
        template <typename Range, typename... Cols>
            requires(sizeof...(Cols) > 0)
        static sql_fragment
        in_clause(Range const& values, Cols&&... columns);

        /// 生成 `({col}, ...) VALUES (:v, ...), (...)` 批量插入片段。
        /// `rows` 的元素必须是 std::tuple，大小决定列数；空集合返回空片段。
        /// 列名参数按列数均分：3 列配 3 个名字，1 列配 `("t", "id")` 表示限定名。
        /// 每行每列各占一个绑定参数，行数受后端单语句参数上限约束，调用方需自行分批。
        template <typename Rows, typename... Cols>
            requires(sizeof...(Cols) > 0)
        static sql_fragment
        values_clause(Rows const& rows, Cols&&... columns);

        /// 用 ` AND ` 连接非空片段；单个片段不加括号，零个返回空片段。
        static sql_fragment
        and_(std::initializer_list<sql_fragment> parts);

        /// 用 ` OR ` 连接非空片段；规则同 \ref and_。
        static sql_fragment
        or_(std::initializer_list<sql_fragment> parts);

        std::string const& text() const;

        std::span<detail::binder const> binds() const;

        /// 已登记的标识符绑定（命名式或位置式）。
        std::span<detail::identifier_arg const> identifiers() const;

      private:
        friend class prepared_statement;

        /// 一个占位符：`name` 是裸名（给绑定 API 用），`text` 是带语法的完整 token（给 SQL 拼接用）。
        struct bind_token
        {
            std::string name; ///< `col_7` / `v_8`
            std::string text; ///< `{col_7}` / `:v_8`
        };

        /// 生成进程内唯一的参数名（线程安全），形如 `hint_7`；命名规则与 `{}`/`:` 语法只在这里维护。
        static std::string
        unique_bind_name(std::string_view hint = {});

        static bind_token
        unique_ident();

        static bind_token
        unique_param();

        void append_ident(std::string_view name, std::initializer_list<std::string_view> parts);

        sql_fragment& bind_positional(detail::param v);

        sql_fragment& bind_named(std::string_view name, detail::param v);

        std::string text_;
        std::vector<detail::binder> binds_;
        std::vector<detail::identifier_arg> idents_;
    };

    template <typename T, typename... Cols>
        requires(sizeof...(Cols) > 0)
    sql_fragment
    sql_fragment::eq(T&& value, Cols&&... columns)
    {
        sql_fragment q;
        auto const ident = unique_ident();
        auto const param = unique_param();
        q.append_ident(ident.name, { std::string_view(std::forward<Cols>(columns))... });
        q.text_ = ident.text + " = " + param.text;
        q.bind_named(param.name, detail::to_param(std::forward<T>(value)));
        return q;
    }

    template <typename Range, typename... Cols>
        requires(sizeof...(Cols) > 0)
    sql_fragment
    sql_fragment::in_clause(Range const& values, Cols&&... columns)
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
        q.append_ident(ident.name, { std::string_view(std::forward<Cols>(columns))... });
        std::string text = ident.text + " IN (";
        for (std::size_t i = 0; i < params.size(); ++i)
        {
            if (i > 0)
            {
                text += ", ";
            }
            auto const param = unique_param();
            text += param.text;
            q.bind_named(param.name, std::move(params[i]));
        }
        text += ")";
        q.text_ = std::move(text);
        return q;
    }

    template <typename Rows, typename... Cols>
        requires(sizeof...(Cols) > 0)
    sql_fragment
    sql_fragment::values_clause(Rows const& rows, Cols&&... columns)
    {
        using row_type = std::decay_t<decltype(*std::begin(rows))>;
        static_assert(requires { std::tuple_size<row_type>::value; },
                      "sql_fragment::values_clause: row must be std::tuple");
        constexpr std::size_t ncols = std::tuple_size_v<row_type>;
        static_assert(ncols > 0,
                      "sql_fragment::values_clause: row must have at least one column");
        static_assert(sizeof...(Cols) >= ncols,
                      "sql_fragment::values_clause: too few column name parts");
        static_assert(sizeof...(Cols) % ncols == 0,
                      "sql_fragment::values_clause: column name parts must be evenly divided");
        constexpr std::size_t parts_per_col = sizeof...(Cols) / ncols;

        if (std::begin(rows) == std::end(rows))
        {
            return {};
        }

        std::array<bind_token, ncols> idents;
        [&]<std::size_t... Is>(std::index_sequence<Is...>)
        {
            ((idents[Is] = unique_ident()), ...);
        }(std::make_index_sequence<ncols> {});
        std::array<std::string_view, sizeof...(Cols)> names { std::string_view(std::forward<Cols>(columns))... };

        sql_fragment q;
        for (std::size_t i = 0; i < ncols; ++i)
        {
            [&]<std::size_t... Js>(std::index_sequence<Js...>)
            {
                q.append_ident(idents[i].name, { names[i * parts_per_col + Js]... });
            }(std::make_index_sequence<parts_per_col> {});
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
                         q.bind_named(param.name, detail::to_param(values));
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

} // namespace httplib::db
