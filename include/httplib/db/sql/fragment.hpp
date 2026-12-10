#pragma once

#include "httplib/db/sql/bind.hpp"
#include "httplib/export.hpp"
#include <cstddef>
#include <initializer_list>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace httplib::db
{

    /**
     * \brief 一段可组合的 SQL 文本和它的绑定参数。
     * \details
     * 文本里的 `:name` 是值占位符，`{name}` 是标识符占位符（MyBatis 风格）；两者词法隔离。
     * `bind()` 登记值，`bind_ident()` 登记标识符（表名、列名等），
     * 与值绑定一样区分命名/位置两种形式：`bind("n", v)` / `bind(v)` 对应
     * `bind_ident("n", db::make_identifier_parts( ... ))` / `bind_ident(db::make_identifier_parts( ... ))`。
     * 标识符在渲染时由后端 `quote_identifier` 按方言引用后内联，不进入值参数；
     * 标识符的命名/位置两种形式不能混用。`{}` 内不是标识符形态（含空格、引号等）
     * 时按普通文本处理，ODBC 转义序列（`{fn NOW()}`、`{call p(?)}`）因此仍原样传给驱动。
     * \n
     * 也可以不建片段，直接把 \ref bind_ident 作为
     * `session::query(...)` / `prepared_statement::execute(...)` 的变参传入。
     * \n
     * 本类只承载「文本 + 绑定」的值语义；条件构造 DSL（\ref eq / \ref cmp / \ref in_clause /
     * \ref and_ / \ref order_by / \ref values_clause 等）在 \c httplib/db/sql/dsl.hpp。
     * 只拼 SQL 的调用方包含本头即可，不必付 DSL 的模板实例化成本。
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
        bool empty() const noexcept;

        std::string const& text() const;

        std::span<detail::param_arg const> binds() const;

        /// 已登记的标识符绑定（命名式或位置式）。
        std::span<detail::identifier_arg const> identifiers() const;

      private:
        friend class prepared_statement;

        std::string text_;
        std::vector<detail::param_arg> binds_;
        std::vector<detail::identifier_arg> idents_;
    };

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
