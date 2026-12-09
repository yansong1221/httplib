#pragma once

#include "httplib/db/binder.hpp"
#include "httplib/db/error.hpp"
#include "httplib/db/exception.hpp"
#include "httplib/db/sql_fragment.hpp"
#include <algorithm>
#include <cctype>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace httplib::db::detail
{

    /// 只保留前 \p limit 个字符，超长补 `...`。错误消息里附带的原始 SQL / 参数来自调用方数据，
    /// 可能长达数 MB（大文本、BLOB），原样拼进 what() 会让异常消息和日志无限膨胀。
    inline std::string
    preview_text(std::string_view s, size_t limit = 256)
    {
        if (s.size() <= limit)
        {
            return std::string(s);
        }
        return std::string(s.substr(0, limit)) + "...";
    }

    /// 绑定列表里是否有命名绑定。
    inline bool
    has_named(std::vector<binder> const& binders)
    {
        return std::any_of(binders.begin(), binders.end(), [](binder const& b) { return !b.name.empty(); });
    }

    /// 绑定列表里是否有位置绑定。
    inline bool
    has_positional(std::vector<binder> const& binders)
    {
        return std::any_of(binders.begin(), binders.end(), [](binder const& b) { return b.name.empty(); });
    }

    /// 绑定列表里是否已经绑定了 `name`。
    inline bool
    has_binder(std::vector<binder> const& binders, std::string_view name)
    {
        return std::any_of(binders.begin(), binders.end(), [&](binder const& b) { return b.name == name; });
    }

    /// 标识符绑定列表里是否已经绑定了 `name`。
    inline bool
    has_identifier(std::vector<identifier_arg> const& idents, std::string_view name)
    {
        return std::any_of(idents.begin(), idents.end(), [&](identifier_arg const& a) { return a.name == name; });
    }

    /// 是否标识符形态：字母/下划线开头，其余字母/数字/下划线。
    /// 绑定侧用它校验标识符；SQL 扫描器（sql_placeholders.hpp）也复用同一判断，
    /// 区分 `{name}` 占位与普通花括号文本（ODBC 转义 `{fn NOW()}`、`{call p(?)}` 等）。
    inline bool
    is_identifier_text(std::string_view text) noexcept
    {
        if (text.empty() || (std::isalpha(static_cast<unsigned char>(text[0])) == 0 && text[0] != '_'))
        {
            return false;
        }
        for (char c : text)
        {
            if (std::isalnum(static_cast<unsigned char>(c)) == 0 && c != '_')
            {
                return false;
            }
        }
        return true;
    }

    /// 保守的标识符校验：必须符合标识符形态（见 \ref is_identifier_text）。
    /// 后续后端可在 \c quote_identifier 里放宽（如 MySQL `$`）。
    inline void
    validate_identifier(std::string_view id)
    {
        if (!is_identifier_text(id))
        {
            throw db_exception(make_error_code(error::invalid_identifier),
                               "db: invalid SQL identifier '" + std::string(id) + "'");
        }
    }

    /// 校验各段后构造一次标识符绑定（sql_fragment / prepared_statement 的成员绑定共用）。
    inline identifier_arg
    make_identifier_arg(std::string_view name, std::initializer_list<std::string_view> parts)
    {
        identifier_arg arg;
        arg.name = name;
        for (auto part : parts)
        {
            validate_identifier(part);
            arg.parts.emplace_back(part);
        }
        return arg;
    }

    /// 命名参数与位置参数混用：统一错误码与文案。
    [[noreturn]] inline void
    throw_mixed_parameters()
    {
        throw db_exception(make_error_code(error::mixed_parameters), "db: cannot mix positional and named parameters");
    }

    /// SQL 里有 `:name` 占位符，但没有对应的绑定值。
    [[noreturn]] inline void
    throw_unbound_parameter(std::string_view name)
    {
        throw db_exception(make_error_code(error::unbound_parameter),
                           "db: unbound named parameter ':" + std::string(name) + "'");
    }

    /// 位置绑定数量少于 SQL 中的占位符数量。
    [[noreturn]] inline void
    throw_too_few_parameters()
    {
        throw db_exception(make_error_code(error::parameter_count_mismatch), "db: too few parameters for placeholders");
    }

    /// 位置绑定数量多于 SQL 中的占位符数量。
    [[noreturn]] inline void
    throw_too_many_parameters()
    {
        throw db_exception(make_error_code(error::parameter_count_mismatch),
                           "db: too many parameters for placeholders");
    }

    /// 合并 SQL 片段时同名命名参数重复。
    [[noreturn]] inline void
    throw_duplicate_parameter(std::string_view name)
    {
        throw db_exception(make_error_code(error::duplicate_parameter),
                           "db: duplicate named parameter ':" + std::string(name) + "' when combining sql fragments");
    }

    /// 合并 SQL 片段时同名命名标识符重复。
    [[noreturn]] inline void
    throw_duplicate_identifier(std::string_view name)
    {
        throw db_exception(make_error_code(error::duplicate_identifier),
                           "db: duplicate named identifier '{" + std::string(name) + "}' when combining sql fragments");
    }

    /// 位置式标识符少于 `{name}` 占位符个数。
    [[noreturn]] inline void
    throw_too_few_identifiers()
    {
        throw db_exception(make_error_code(error::identifier_count_mismatch),
                           "db: too few identifiers for named placeholders");
    }

    /// 位置式标识符多于 `{name}` 占位符个数。
    [[noreturn]] inline void
    throw_too_many_identifiers()
    {
        throw db_exception(make_error_code(error::identifier_count_mismatch),
                           "db: too many identifiers for named placeholders");
    }

    /// `{name}` 命名标识符占位没有对应的 bind_ident_named()。
    [[noreturn]] inline void
    throw_unbound_identifier(std::string_view name)
    {
        throw db_exception(make_error_code(error::unbound_identifier),
                           "db: unbound identifier '{" + std::string(name) + "}'");
    }

    /// 带参数的语句不允许多语句（后端 prepare 只会执行第一条）。
    [[noreturn]] inline void
    throw_parameterized_multi_statement()
    {
        throw db_exception(make_error_code(error::multi_statement_not_supported),
                           "db: parameterized multi-statement SQL is not supported; split the statements");
    }

    /// 同时存在命名与位置参数时抛错。
    inline void
    ensure_not_mixed(std::vector<binder> const& binders)
    {
        if (has_named(binders) && has_positional(binders))
        {
            throw_mixed_parameters();
        }
    }

    /// 标识符绑定列表里是否有命名式。
    inline bool
    has_named_ident(std::span<identifier_arg const> idents)
    {
        return std::any_of(idents.begin(), idents.end(), [](identifier_arg const& a) { return !a.name.empty(); });
    }

    /// 标识符绑定列表里是否有位置式。
    inline bool
    has_positional_ident(std::span<identifier_arg const> idents)
    {
        return std::any_of(idents.begin(), idents.end(), [](identifier_arg const& a) { return a.name.empty(); });
    }

    /// 标识符绑定同时存在位置式与命名式时抛错（与 \ref ensure_not_mixed 对称）。
    inline void
    ensure_idents_not_mixed(std::span<identifier_arg const> idents)
    {
        if (has_named_ident(idents) && has_positional_ident(idents))
        {
            throw_mixed_parameters();
        }
    }

    /// 两批标识符合并后会混用时抛错（片段合并 / 追加单个绑定前调用）。
    inline void
    ensure_idents_merge(std::span<identifier_arg const> a, std::span<identifier_arg const> b)
    {
        bool const named = has_named_ident(a) || has_named_ident(b);
        bool const positional = has_positional_ident(a) || has_positional_ident(b);
        if (named && positional)
        {
            throw_mixed_parameters();
        }
    }

} // namespace httplib::db::detail
