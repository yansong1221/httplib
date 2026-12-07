#pragma once

#include "httplib/db/binder.hpp"
#include "httplib/db/error.hpp"
#include "httplib/db/exception.hpp"
#include <algorithm>
#include <string>
#include <string_view>
#include <vector>

namespace httplib::db::detail
{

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

} // namespace httplib::db::detail
