#pragma once

#include "field.hpp"
#include "httplib/config.hpp"
#include "temporal.hpp"
#include <boost/json/serialize.hpp>
#include <boost/json/value.hpp>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace httplib::db
{

    /**
     * \brief 参数绑定声明（bind）：持有参数值，可传给 \ref session::query 或 \ref prepared_statement。
     * \details
     * `bind(v)` 为位置绑定，`bind("name", v)` 为命名绑定（对应 SQL 里的 `:name` 占位符）。
     * `bind_ident(...)` / `bind_ident_named(...)` 同理绑定 `{name}` 标识符占位符（表名、列名等），
     * 渲染时按后端方言引用后内联，不进入值参数。
     * \n
     * `std::optional<T>` 可作语法糖：有值 → 绑定值，nullopt → 绑定 NULL。
     * \n
     * \warning blob（std::span<const std::byte>）以非拥有视图存储，调用方需保证缓冲区在 `query`/`execute`
     *          返回前有效。
     */

    namespace detail
    {
        /// 参数值：与 \ref field 同一类型；monostate 表示 NULL，text/blob 为拥有或借用，
        /// timestamp 延迟到渲染时做时区换算。
        using param = field;

        /// 参数绑定声明：name 为空表示位置绑定，否则为命名绑定。
        struct binder
        {
            std::string name;
            param value;
        };

        /// 标识符绑定声明：name 为空表示位置绑定，否则为命名绑定；parts 是限定名的各段
        /// （`users` + `name` → `"users"."name"`），渲染时按方言引用后内联进 SQL。
        struct identifier_arg
        {
            std::string name;
            std::vector<std::string> parts;
        };

        // ---- 值 → param ----
        inline param
        to_param(std::string_view v)
        {
            return text(std::string(v));
        }
        inline param
        to_param(std::string const& v)
        {
            return text(v);
        }
        inline param
        to_param(char const* v)
        {
            return text(std::string(v));
        }
        inline param
        to_param(int64_t v)
        {
            return v;
        }
        inline param
        to_param(uint64_t v)
        {
            return v;
        }
        inline param
        to_param(int v)
        {
            return static_cast<int64_t>(v);
        }
        inline param
        to_param(unsigned v)
        {
            return static_cast<uint64_t>(v);
        }
        inline param
        to_param(short v)
        {
            return static_cast<int64_t>(v);
        }
        inline param
        to_param(unsigned short v)
        {
            return static_cast<uint64_t>(v);
        }
        inline param
        to_param(double v)
        {
            return v;
        }
        inline param
        to_param(float v)
        {
            return static_cast<double>(v);
        }
        inline param
        to_param(bool v)
        {
            return static_cast<int64_t>(v ? 1 : 0);
        }
        inline param
        to_param(std::nullptr_t)
        {
            return std::monostate {};
        }
        inline param
        to_param(date v)
        {
            return v;
        }
        inline param
        to_param(datetime v)
        {
            return v;
        }
        inline param
        to_param(time v)
        {
            return v;
        }
        inline param
        to_param(std::span<std::byte const> v)
        {
            return blob(v);
        }
        inline param
        to_param(boost::json::value const& v)
        {
            return text(boost::json::serialize(v));
        }
        inline param
        to_param(timestamp tp)
        {
            return tp;
        }

        /// std::optional：有值 → 值；nullopt → NULL。
        template <typename T>
        param
        to_param(std::optional<T> v)
        {
            if (v)
            {
                return to_param(std::move(*v));
            }
            return std::monostate {};
        }

        /// 追加 binder；命名参数同名时替换原位置的值，不留下重复项。
        inline void
        append_or_replace(std::vector<binder>& out, binder b)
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

        /// 从混合变参里收集 binder（非 binder 跳过；命名参数同名后者覆盖）。
        /// 也接受 binder 的 range（`std::span` / `std::vector` 等），用于合并各层参数。
        template <typename E>
        void
        collect_binder(std::vector<binder>& out, E&& e)
        {
            using T = std::decay_t<E>;
            if constexpr (std::is_same_v<T, binder>)
            {
                append_or_replace(out, std::forward<E>(e));
            }
            else if constexpr (range_of<T, binder>)
            {
                for (auto const& b : e)
                {
                    append_or_replace(out, b);
                }
            }
        }

        /// 追加 identifier_arg；命名标识符同名时替换原位置的值，不留下重复项。
        inline void
        append_or_replace(std::vector<identifier_arg>& out, identifier_arg a)
        {
            if (a.name.empty())
            {
                out.push_back(std::move(a));
                return;
            }
            for (auto& existing : out)
            {
                if (existing.name == a.name)
                {
                    existing = std::move(a);
                    return;
                }
            }
            out.push_back(std::move(a));
        }

        /// 从混合变参里收集标识符绑定（非 identifier_arg 跳过；命名同名后者覆盖）。
        /// 也接受 identifier_arg 的 range（`std::span` / `std::vector` 等）。
        template <typename E>
        void
        collect_identifier(std::vector<identifier_arg>& out, E&& e)
        {
            using T = std::decay_t<E>;
            if constexpr (std::is_same_v<T, identifier_arg>)
            {
                append_or_replace(out, std::forward<E>(e));
            }
            else if constexpr (range_of<T, identifier_arg>)
            {
                for (auto const& a : e)
                {
                    append_or_replace(out, a);
                }
            }
        }
    } // namespace detail

    /// 公共别名：参数类型与转换函数（构造异构数组绑定时可显式使用）。
    using detail::param;
    using detail::to_param;

    /// 位置式参数绑定（按出现顺序对应 `:name` 占位符）。
    template <typename T>
    inline detail::binder
    bind(T&& v)
    {
        return { {}, detail::to_param(std::forward<T>(v)) };
    }

    /// 命名式参数绑定（对应 `:name` 占位符）。
    template <typename T>
    inline detail::binder
    bind(std::string_view name, T&& v)
    {
        return { std::string(name), detail::to_param(std::forward<T>(v)) };
    }

    /// 位置式标识符绑定（按出现顺序对应 `{name}` 占位符）。
    /// 多个参数表示限定名：`bind_ident("users", "name")` → `"users"."name"`。
    template <typename... Ts>
        requires(sizeof...(Ts) > 0)
    inline detail::identifier_arg
    bind_ident(Ts&&... parts)
    {
        return { {}, { std::string(std::forward<Ts>(parts))... } };
    }

    /// 命名式标识符绑定（对应 `{name}` 占位符）。
    /// 多个参数表示限定名：`bind_ident_named("c", "users", "name")` → `"users"."name"`。
    template <typename... Ts>
        requires(sizeof...(Ts) > 0)
    inline detail::identifier_arg
    bind_ident_named(std::string_view name, Ts&&... parts)
    {
        return { std::string(name), { std::string(std::forward<Ts>(parts))... } };
    }

} // namespace httplib::db
