#pragma once

#include "httplib/db/exception.hpp"
#include "httplib/db/identifier.hpp"
#include "httplib/db/param.hpp"
#include <ranges>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace httplib::db
{

    /**
     * \brief 参数绑定声明（bind）：持有参数值，可传给 \ref session::query 或 \ref prepared_statement。
     * \details
     * `bind(v)` 为位置绑定，`bind("name", v)` 为命名绑定（对应 SQL 里的 `:name` 占位符）。
     * `bind_ident(parts)` / `bind_ident(name, parts)` 同理绑定 `{name}` 标识符占位符（表名、列名等），
     * 渲染时按后端方言引用后内联，不进入值参数。
     * \n
     * `std::optional<T>` 可作语法糖：有值 → 绑定值，nullopt → 绑定 NULL。
     * \n
     * \warning blob（std::span<const std::byte>）以非拥有视图存储，调用方需保证缓冲区在 `query`/`execute`
     *          返回前有效。
     *
     * 本头是伞头：值封送（\ref param / \ref to_param）在 param.hpp，
     * 标识符（identifier_parts / make_identifier_parts / 校验与拆分）在 identifier.hpp，
     * 这里保留绑定声明的构造与收集机制（param_arg / collect）与自由函数 bind / bind_ident。
     */

    namespace detail
    {
        // ---- 收集机制 ----

        /// 追加 param_arg / identifier_arg；命名项同名时替换原位置的值，不留下重复项。
        template <typename T>
        inline void
        append_or_replace(std::vector<T>& out, T b)
        {
            if (b.name.empty())
            {
                out.push_back(std::move(b));
                return;
            }
            for (auto& existing : out)
            {
                if (existing.name == b.name)
                {
                    existing = std::move(b);
                    return;
                }
            }
            out.push_back(std::move(b));
        }

        /// 元素类型为 Element 的 range（用于一次收进 span / vector / array）。
        template <typename T, typename Element>
        concept range_of = std::ranges::range<T> && std::is_same_v<std::ranges::range_value_t<T>, Element>;

        /// 命名参数与位置参数混用：统一错误码与文案。
        [[noreturn]] inline void
        throw_mixed_parameters()
        {
            throw db_exception(make_error_code(error::mixed_parameters), "db: cannot mix positional and named parameters");
        }

        /// 从混合变参里收集 T 类型的绑定项（param_arg / identifier_arg 通用）：
        /// 非 T 跳过；命名项同名后者覆盖；也接受 T 的 range（`std::span` / `std::vector` 等），
        /// 逐个元素复用单元素分支。命名式与位置式不能混用，在单元素分支统一校验。
        template <typename T, typename E>
        void
        collect(std::vector<T>& out, E&& e)
        {
            using Item = std::decay_t<E>;
            if constexpr (std::is_same_v<Item, T>)
            {
                bool const incoming_named = !e.name.empty();
                bool const out_named = std::ranges::any_of(out, [](auto const& item) { return !item.name.empty(); });
                bool const out_positional = std::ranges::any_of(out, [](auto const& item) { return item.name.empty(); });
                if ((incoming_named && out_positional) || (!incoming_named && out_named))
                {
                    throw_mixed_parameters();
                }
                append_or_replace(out, std::forward<E>(e));
            }
            else if constexpr (range_of<Item, T>)
            {
                for (auto const& item : e)
                {
                    collect(out, item);
                }
            }
        }
    } // namespace detail

    // ---- 公共 API ----

    /// 位置式参数绑定（按出现顺序对应 `:name` 占位符）。
    template <typename T>
    inline detail::param_arg
    bind(T&& v)
    {
        return detail::make_param_arg(detail::to_param(std::forward<T>(v)));
    }

    /// 命名式参数绑定（对应 `:name` 占位符）。
    template <typename T>
    inline detail::param_arg
    bind(std::string_view name, T&& v)
    {
        return detail::make_param_arg(name, detail::to_param(std::forward<T>(v)));
    }

    /// 位置式标识符绑定（按出现顺序对应 `{name}` 占位符）。
    /// 只接受一个 identifier_parts；限定名按段传入，如
    /// `bind_ident(db::make_identifier_parts("users", "name"))` → `"users"."name"`。
    /// 每段必须是单个标识符，点号不是分隔符；段列表请用 \ref make_identifier_parts 构造。
    inline detail::identifier_arg
    bind_ident(identifier_parts parts)
    {
        return detail::make_identifier_arg({}, std::move(parts));
    }

    /// 命名式标识符绑定（对应 `{name}` 占位符），与位置式共用 \ref bind_ident 名字。
    /// 只接受一个 identifier_parts；要从字符串段构造请直接用 \ref make_identifier_arg
    /// 或下面的单字符串便捷重载。
    inline detail::identifier_arg
    bind_ident(std::string_view name, identifier_parts parts)
    {
        return detail::make_identifier_arg(name, std::move(parts));
    }

    /// 位置式便捷重载：`bind_ident("t.user")` 按点号拆段，等价于
    /// `bind_ident(db::make_identifier_parts("t", "user"))`；
    /// 段校验与多段版本一致。含反引号等特殊写法的标识符请直接传 identifier_parts。
    inline detail::identifier_arg
    bind_ident(std::string_view dotted)
    {
        return detail::make_identifier_arg({}, detail::split_identifier(dotted));
    }

    /// 命名式便捷重载：`bind_ident("c", "t.user")` 按点号拆段，等价于
    /// `bind_ident("c", db::make_identifier_parts("t", "user"))`。
    inline detail::identifier_arg
    bind_ident(std::string_view name, std::string_view dotted)
    {
        return detail::make_identifier_arg(name, detail::split_identifier(dotted));
    }

} // namespace httplib::db
