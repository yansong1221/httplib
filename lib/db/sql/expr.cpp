#include "httplib/db/sql/dsl.hpp" // 渲染期生成 `{col}` / `:v` 占位符 token"
#include "httplib/db/sql/expr.hpp"
#include "httplib/db/sql/identifier.hpp"
#include "db/dialect/dialect.hpp"
#include "db/sql/expr_node_impl.hpp"
#include "db/sql/expr_render.hpp"
#include <cctype>
#include <memory>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

namespace httplib::db::sql
{

    expr::expr(std::shared_ptr<expr_node const> node) : node_(std::move(node)) {}

    namespace detail
    {
        expr
        make_expr(std::shared_ptr<expr_node const> node)
        {
            return expr(std::move(node));
        }

        expr
        make_value_expr(::httplib::db::param value)
        {
            return make_expr(std::make_shared<expr_node const>(expr_node { expr_value { std::move(value) } }));
        }
    } // namespace detail

    namespace
    {
        /// 由节点构造表达式。
        expr
        make(expr_variant v)
        {
            return detail::make_expr(std::make_shared<expr_node const>(expr_node { std::move(v) }));
        }

        /// 把 cmp_op 映射到固定 SQL 比较文本；未知枚举抛 std::invalid_argument。
        constexpr std::string_view
        cmp_op_text(cmp_op op)
        {
            switch (op)
            {
                case cmp_op::eq:
                    return "=";
                case cmp_op::ne:
                    return "<>";
                case cmp_op::lt:
                    return "<";
                case cmp_op::le:
                    return "<=";
                case cmp_op::gt:
                    return ">";
                case cmp_op::ge:
                    return ">=";
            }
            throw std::invalid_argument("db: unknown comparison operator");
        }

        /// LIKE 的转义符会成为 `ESCAPE 'x'` 字面量：只接受可见 ASCII，且排除会截断/转义
        /// 字面量的 `'` 与 `\`。expr 的所有 `like` 入口共用这一处校验。
        void
        validate_like_escape(char escape)
        {
            if (escape <= ' ' || escape >= '\x7f' || escape == '\'' || escape == '\\')
            {
                throw std::invalid_argument("db::sql::like: invalid escape character");
            }
        }

        /// `CAST(... AS type)` 的类型文本：标识符，可带 `(数字[,数字])` 精度。
        bool
        is_cast_type(std::string_view type)
        {
            if (type.empty())
            {
                return false;
            }
            std::size_t i = 0;
            unsigned char const first = static_cast<unsigned char>(type[i]);
            if (std::isalpha(first) == 0 && type[i] != '_')
            {
                return false;
            }
            while (i < type.size() && (std::isalnum(static_cast<unsigned char>(type[i])) != 0 || type[i] == '_'))
            {
                ++i;
            }
            if (i == type.size())
            {
                return true;
            }
            if (type[i] != '(')
            {
                return false;
            }
            ++i;
            bool saw_digit = false;
            bool last_digit = false;
            for (; i < type.size(); ++i)
            {
                char const c = type[i];
                if (std::isdigit(static_cast<unsigned char>(c)) != 0)
                {
                    saw_digit = true;
                    last_digit = true;
                }
                else if (c == ',' && last_digit)
                {
                    last_digit = false;
                }
                else if (c == ')' && saw_digit && last_digit)
                {
                    return i == type.size() - 1;
                }
                else
                {
                    return false;
                }
            }
            return false;
        }

        expr
        aggregate(std::string_view name, expr e)
        {
            return func(name, { std::move(e) });
        }
    } // namespace

    expr
    col(identifier_parts parts)
    {
        return make(expr_column { std::move(parts) });
    }

    expr
    raw(std::string_view text)
    {
        return make(expr_raw { std::string(text) });
    }

    expr
    star()
    {
        return raw("*");
    }

    expr
    wrap(fragment f)
    {
        if (f.empty())
        {
            return {};
        }
        return make(expr_fragment { std::move(f) });
    }

    expr
    func(std::string_view name, std::initializer_list<expr> args)
    {
        if (!db::detail::is_identifier_text(name))
        {
            throw std::invalid_argument("db::sql::func: invalid function name");
        }
        return make(expr_function { std::string(name), std::vector<expr>(args.begin(), args.end()) });
    }

    expr
    count()
    {
        return raw("COUNT(*)");
    }

    expr
    count(expr e)
    {
        return aggregate("COUNT", std::move(e));
    }

    expr
    sum(expr e)
    {
        return aggregate("SUM", std::move(e));
    }

    expr
    avg(expr e)
    {
        return aggregate("AVG", std::move(e));
    }

    expr
    min(expr e)
    {
        return aggregate("MIN", std::move(e));
    }

    expr
    max(expr e)
    {
        return aggregate("MAX", std::move(e));
    }

    expr
    coalesce(std::initializer_list<expr> args)
    {
        return func("COALESCE", args);
    }

    expr
    ifnull(expr a, expr b)
    {
        return func("IFNULL", { std::move(a), std::move(b) });
    }

    expr
    cast(expr e, std::string_view type)
    {
        if (!is_cast_type(type))
        {
            throw std::invalid_argument("db::sql::cast: invalid type name");
        }
        return make(expr_cast { std::move(e), std::string(type) });
    }

    expr
    now()
    {
        return raw("CURRENT_TIMESTAMP");
    }

    expr
    date_add(expr base, std::int64_t amount, expr_interval_add::unit unit)
    {
        return make(expr_interval_add_node { std::move(base), val(amount), unit });
    }

    expr
    concat(std::initializer_list<expr> args)
    {
        return func("CONCAT", args);
    }

    expr
    add(expr lhs, expr rhs)
    {
        return make(expr_binary { "+", std::move(lhs), std::move(rhs) });
    }

    expr
    sub(expr lhs, expr rhs)
    {
        return make(expr_binary { "-", std::move(lhs), std::move(rhs) });
    }

    expr
    mul(expr lhs, expr rhs)
    {
        return make(expr_binary { "*", std::move(lhs), std::move(rhs) });
    }

    expr
    div(expr lhs, expr rhs)
    {
        return make(expr_binary { "/", std::move(lhs), std::move(rhs) });
    }

    expr
    mod(expr lhs, expr rhs)
    {
        return make(expr_binary { "%", std::move(lhs), std::move(rhs) });
    }

    expr
    neg(expr e)
    {
        return make(expr_unary { "-", std::move(e) });
    }

    expr
    not_(expr e)
    {
        return make(expr_unary { "NOT", std::move(e) });
    }

    expr
    bit_and(expr lhs, expr rhs)
    {
        return make(expr_bitwise_node { expr_bitwise::op::bit_and, std::move(lhs), std::move(rhs) });
    }

    expr
    bit_or(expr lhs, expr rhs)
    {
        return make(expr_bitwise_node { expr_bitwise::op::bit_or, std::move(lhs), std::move(rhs) });
    }

    expr
    bit_xor(expr lhs, expr rhs)
    {
        return make(expr_bitwise_node { expr_bitwise::op::bit_xor, std::move(lhs), std::move(rhs) });
    }

    expr
    bit_not(expr e)
    {
        return make(expr_unary { "~", std::move(e) });
    }

    expr
    shift_left(expr value, expr count)
    {
        return make(expr_bitwise_node { expr_bitwise::op::shift_left, std::move(value), std::move(count) });
    }

    expr
    shift_right(expr value, expr count)
    {
        return make(expr_bitwise_node { expr_bitwise::op::shift_right, std::move(value), std::move(count) });
    }

    expr
    bit_test(expr value, expr mask)
    {
        return ne(bit_and(std::move(value), std::move(mask)), val(std::int64_t { 0 }));
    }

    expr
    operator&(expr lhs, expr const& rhs)
    {
        return bit_and(std::move(lhs), rhs);
    }

    expr
    operator|(expr lhs, expr const& rhs)
    {
        return bit_or(std::move(lhs), rhs);
    }

    expr
    operator^(expr lhs, expr const& rhs)
    {
        return bit_xor(std::move(lhs), rhs);
    }

    expr
    operator~(expr e)
    {
        return bit_not(std::move(e));
    }

    expr
    operator<<(expr lhs, expr const& rhs)
    {
        return shift_left(std::move(lhs), rhs);
    }

    expr
    operator>>(expr lhs, expr const& rhs)
    {
        return shift_right(std::move(lhs), rhs);
    }

    expr
    case_when(std::initializer_list<std::pair<expr, expr>> whens, expr else_)
    {
        if (whens.size() == 0)
        {
            throw std::invalid_argument("db::sql::case_when: at least one WHEN branch is required");
        }
        expr_case c;
        c.whens.assign(whens.begin(), whens.end());
        if (!else_.empty())
        {
            c.else_value = std::move(else_);
        }
        return make(expr_case { std::move(c) });
    }

    expr
    cmp(cmp_op op, expr lhs, expr rhs)
    {
        return make(expr_binary { std::string(cmp_op_text(op)), std::move(lhs), std::move(rhs) });
    }

    expr
    assign(identifier_parts column, expr value)
    {
        return make(expr_assign { std::move(column), std::move(value) });
    }

    expr
    incoming(identifier_parts column)
    {
        return make(expr_incoming { std::move(column) });
    }

    expr
    in_(expr value, std::initializer_list<expr> items)
    {
        return in_(std::move(value), std::span<expr const>(items.begin(), items.size()));
    }

    expr
    in_(expr value, std::span<expr const> items)
    {
        return make(expr_in { std::move(value), std::vector<expr>(items.begin(), items.end()), false });
    }

    expr
    not_in(expr value, std::initializer_list<expr> items)
    {
        return not_in(std::move(value), std::span<expr const>(items.begin(), items.size()));
    }

    expr
    not_in(expr value, std::span<expr const> items)
    {
        return make(expr_in { std::move(value), std::vector<expr>(items.begin(), items.end()), true });
    }

    expr
    between(expr value, expr low, expr high)
    {
        return make(expr_between { std::move(value), std::move(low), std::move(high), false });
    }

    expr
    not_between(expr value, expr low, expr high)
    {
        return make(expr_between { std::move(value), std::move(low), std::move(high), true });
    }

    expr
    is_null(expr value)
    {
        return make(expr_is_null { std::move(value), false });
    }

    expr
    is_not_null(expr value)
    {
        return make(expr_is_null { std::move(value), true });
    }

    std::string
    escape_like(std::string_view value, char escape)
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

    expr
    like(expr value, expr pattern, char escape)
    {
        validate_like_escape(escape);
        return make(expr_like { std::move(value), std::move(pattern), escape, false });
    }

    expr
    not_like(expr value, expr pattern, char escape)
    {
        validate_like_escape(escape);
        return make(expr_like { std::move(value), std::move(pattern), escape, true });
    }

    expr
    is_null(identifier_parts parts)
    {
        return is_null(col(std::move(parts)));
    }

    expr
    is_not_null(identifier_parts parts)
    {
        return is_not_null(col(std::move(parts)));
    }

    expr
    like(std::string_view pattern, identifier_parts parts, char escape)
    {
        return like(col(std::move(parts)), val(pattern), escape);
    }

    expr
    not_like(std::string_view pattern, identifier_parts parts, char escape)
    {
        return not_like(col(std::move(parts)), val(pattern), escape);
    }

    expr
    subquery(statement query)
    {
        return make(expr_subquery { std::make_shared<statement const>(std::move(query)) });
    }

    expr
    and_(std::initializer_list<expr> parts)
    {
        return and_(std::span<expr const>(parts.begin(), parts.size()));
    }

    expr
    and_(std::span<expr const> parts)
    {
        std::vector<expr> items;
        items.reserve(parts.size());
        for (auto const& part : parts)
        {
            if (!part.empty())
            {
                items.push_back(part);
            }
        }
        if (items.empty())
        {
            return {};
        }
        if (items.size() == 1)
        {
            return items.front();
        }
        return make(expr_logical { "AND", std::move(items) });
    }

    expr
    or_(std::initializer_list<expr> parts)
    {
        return or_(std::span<expr const>(parts.begin(), parts.size()));
    }

    expr
    or_(std::span<expr const> parts)
    {
        std::vector<expr> items;
        items.reserve(parts.size());
        for (auto const& part : parts)
        {
            if (!part.empty())
            {
                items.push_back(part);
            }
        }
        if (items.empty())
        {
            return {};
        }
        if (items.size() == 1)
        {
            return items.front();
        }
        return make(expr_logical { "OR", std::move(items) });
    }

    expr
    operator&&(expr lhs, expr const& rhs)
    {
        return and_({ std::move(lhs), rhs });
    }

    expr
    operator||(expr lhs, expr const& rhs)
    {
        return or_({ std::move(lhs), rhs });
    }

    fragment
    expr::to_fragment() const
    {
        // 根节点不加最外层括号：`col = ?` / `col IS NULL` 与条件文本一致；
        // 嵌套子表达式仍带括号（执行期渲染走默认 false，行为不变）。
        return ::httplib::db::detail::render_expr(*this, ::httplib::db::ansi_dialect(), true);
    }

} // namespace httplib::db::sql

namespace httplib::db::detail
{

    fragment
    render_expr(sql::expr const& e, dialect const& d, bool top_level, expr_render_context const& ctx)
    {
        auto const* node = e.node();
        if (node == nullptr)
        {
            return {};
        }

        return std::visit(
            [&](auto const& n) -> fragment
            {
                using T = std::decay_t<decltype(n)>;

                if constexpr (std::is_same_v<T, sql::expr_column>)
                {
                    if (ctx.existing_row_qualifier.empty() || n.parts.size() != 1)
                    {
                        return sql::make_ident(n.parts);
                    }
                    auto qualified = ctx.existing_row_qualifier;
                    qualified.push_back(n.parts[0]);
                    return sql::make_ident(qualified);
                }
                else if constexpr (std::is_same_v<T, sql::expr_value>)
                {
                    return sql::make_param(n.value);
                }
                else if constexpr (std::is_same_v<T, sql::expr_fragment>)
                {
                    return n.frag;
                }
                else if constexpr (std::is_same_v<T, sql::expr_raw>)
                {
                    return fragment { n.text };
                }
                else if constexpr (std::is_same_v<T, sql::expr_function>)
                {
                    std::vector<fragment> args;
                    args.reserve(n.args.size());
                    for (auto const& a : n.args)
                    {
                        args.push_back(render_expr(a, d, false, ctx));
                    }
                    return d.render_function(n.name, args);
                }
                else if constexpr (std::is_same_v<T, sql::expr_interval_add_node>)
                {
                    // base / amount 各渲染成片段（amount 已回退为绑定占位），拼写交给方言。
                    return d.render_date_add(render_expr(n.base, d, false, ctx),
                                             render_expr(n.amount, d, false, ctx),
                                             n.kind);
                }
                else if constexpr (std::is_same_v<T, sql::expr_binary>)
                {
                    fragment q;
                    if (!top_level)
                    {
                        q += "(";
                    }
                    q += render_expr(n.lhs, d, false, ctx);
                    q += " ";
                    q += n.op;
                    q += " ";
                    q += render_expr(n.rhs, d, false, ctx);
                    if (!top_level)
                    {
                        q += ")";
                    }
                    return q;
                }
                else if constexpr (std::is_same_v<T, sql::expr_unary>)
                {
                    fragment q;
                    if (!top_level)
                    {
                        q += "(";
                    }
                    q += n.op;
                    q += " ";
                    q += render_expr(n.operand, d, false, ctx);
                    if (!top_level)
                    {
                        q += ")";
                    }
                    return q;
                }
                else if constexpr (std::is_same_v<T, sql::expr_bitwise_node>)
                {
                    auto left = render_expr(n.lhs, d, false, ctx);
                    auto right = render_expr(n.rhs, d, false, ctx);
                    auto body = d.render_bitwise(n.kind, left, right);
                    if (top_level)
                    {
                        return body;
                    }
                    fragment q { "(" };
                    q += body;
                    q += ")";
                    return q;
                }
                else if constexpr (std::is_same_v<T, sql::expr_cast>)
                {
                    fragment q { "CAST(" };
                    q += render_expr(n.value, d, false, ctx);
                    q += " AS ";
                    q += n.type;
                    q += ")";
                    return q;
                }
                else if constexpr (std::is_same_v<T, sql::expr_assign>)
                {
                    fragment q = sql::make_ident(n.column);
                    q += " = ";
                    q += render_expr(n.value, d, false, ctx);
                    return q;
                }
                else if constexpr (std::is_same_v<T, sql::expr_incoming>)
                {
                    return d.render_incoming(n.column);
                }
                else if constexpr (std::is_same_v<T, sql::expr_in>)
                {
                    if (n.items.empty())
                    {
                        return fragment { n.negate ? "1 = 1" : "1 = 0" };
                    }
                    fragment q;
                    if (!top_level)
                    {
                        q += "(";
                    }
                    q += render_expr(n.value, d, false, ctx);
                    q += n.negate ? " NOT IN (" : " IN (";
                    for (std::size_t i = 0; i < n.items.size(); ++i)
                    {
                        if (i > 0)
                        {
                            q += ", ";
                        }
                        q += render_expr(n.items[i], d, false, ctx);
                    }
                    q += ")";
                    if (!top_level)
                    {
                        q += ")";
                    }
                    return q;
                }
                else if constexpr (std::is_same_v<T, sql::expr_between>)
                {
                    fragment q;
                    if (!top_level)
                    {
                        q += "(";
                    }
                    q += render_expr(n.value, d, false, ctx);
                    q += n.negate ? " NOT BETWEEN " : " BETWEEN ";
                    q += render_expr(n.low, d, false, ctx);
                    q += " AND ";
                    q += render_expr(n.high, d, false, ctx);
                    if (!top_level)
                    {
                        q += ")";
                    }
                    return q;
                }
                else if constexpr (std::is_same_v<T, sql::expr_is_null>)
                {
                    fragment q;
                    if (!top_level)
                    {
                        q += "(";
                    }
                    q += render_expr(n.value, d, false, ctx);
                    q += n.negate ? " IS NOT NULL" : " IS NULL";
                    if (!top_level)
                    {
                        q += ")";
                    }
                    return q;
                }
                else if constexpr (std::is_same_v<T, sql::expr_like>)
                {
                    fragment q;
                    if (!top_level)
                    {
                        q += "(";
                    }
                    q += render_expr(n.value, d, false, ctx);
                    q += n.negate ? " NOT LIKE " : " LIKE ";
                    q += render_expr(n.pattern, d, false, ctx);
                    q += " ESCAPE '";
                    q += std::string_view(&n.escape, 1);
                    q += "'";
                    if (!top_level)
                    {
                        q += ")";
                    }
                    return q;
                }
                else if constexpr (std::is_same_v<T, sql::expr_logical>)
                {
                    // 子条件按 top_level 渲染：逻辑节点自己负责括号，比较等叶子不必再套一层，
                    // 于是 `a AND b` 只有一层括号。
                    std::vector<fragment> rendered;
                    rendered.reserve(n.items.size());
                    for (auto const& item : n.items)
                    {
                        auto part = render_expr(item, d, true, ctx);
                        if (!part.empty())
                        {
                            rendered.push_back(std::move(part));
                        }
                    }
                    if (rendered.empty())
                    {
                        return {};
                    }
                    if (rendered.size() == 1)
                    {
                        return rendered.front();
                    }
                    fragment q { "(" };
                    for (std::size_t i = 0; i < rendered.size(); ++i)
                    {
                        if (i > 0)
                        {
                            q += " ";
                            q += n.op;
                            q += " ";
                        }
                        q += rendered[i];
                    }
                    q += ")";
                    return q;
                }
                else if constexpr (std::is_same_v<T, sql::expr_case>)
                {
                    fragment q { "(CASE " };
                    if (n.operand)
                    {
                        q += render_expr(*n.operand, d, false, ctx);
                        q += " ";
                    }
                    for (auto const& [cond, value] : n.whens)
                    {
                        q += "WHEN ";
                        q += render_expr(cond, d, false, ctx);
                        q += " THEN ";
                        q += render_expr(value, d, false, ctx);
                        q += " ";
                    }
                    if (n.else_value)
                    {
                        q += "ELSE ";
                        q += render_expr(*n.else_value, d, false, ctx);
                        q += " ";
                    }
                    q += "END)";
                    return q;
                }
                else if constexpr (std::is_same_v<T, sql::expr_subquery>)
                {
                    if (!n.query)
                    {
                        throw std::invalid_argument("db: scalar subquery has no statement");
                    }
                    // 子查询有自己的 FROM / 表作用域，不继承外层冲突更新的行限定。
                    fragment q { "(" };
                    q += d.compile(*n.query);
                    q += ")";
                    return q;
                }
                else
                {
                    static_assert(sizeof(T) == 0, "db: unhandled expression node");
                    return {};
                }
            },
            node->value);
    }

} // namespace httplib::db::detail
