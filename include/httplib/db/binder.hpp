#pragma once

#include "field.hpp"
#include "httplib/config.hpp"
#include "httplib/db/error.hpp"
#include "httplib/db/exception.hpp"
#include "httplib/util/misc.hpp"
#include "temporal.hpp"
#include <boost/json/serialize.hpp>
#include <boost/json/value.hpp>
#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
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
     * `bind_ident(parts)` / `bind_ident(name, parts)` 同理绑定 `{name}` 标识符占位符（表名、列名等），
     * 渲染时按后端方言引用后内联，不进入值参数。
     * \n
     * `std::optional<T>` 可作语法糖：有值 → 绑定值，nullopt → 绑定 NULL。
     * \n
     * \warning blob（std::span<const std::byte>）以非拥有视图存储，调用方需保证缓冲区在 `query`/`execute`
     *          返回前有效。
     */

    /// 标识符段列表：限定名按段传入，如 `make_identifier_parts("users", "name")`
    /// 渲染为 `"users"."name"`；每段必须是单个标识符，点号不是分隔符。
    /// 调用方统一用 \ref make_identifier_parts 构造，避免依赖内部结构。
    using identifier_parts = std::vector<std::string>;

    /// 构造标识符段列表；以后替换 identifier_parts 的内部结构时只需改这里。
    inline identifier_parts
    make_identifier_parts(std::initializer_list<std::string_view> parts)
    {
        identifier_parts ps;
        ps.reserve(parts.size());
        for (auto part : parts)
        {
            ps.emplace_back(part);
        }
        return ps;
    }

    template <typename... Ts>
        requires(sizeof...(Ts) > 0)
    inline identifier_parts
    make_identifier_parts(Ts&&... parts)
    {
        return make_identifier_parts({ std::string_view(std::forward<Ts>(parts))... });
    }

    namespace detail
    {
        /// 参数值：与 \ref field 同一类型；monostate 表示 NULL，text/blob 为拥有或借用，
        /// timestamp 延迟到渲染时做时区换算。
        using param = field;

        /// 参数绑定声明：name 为空表示位置绑定，否则为命名绑定。
        struct param_arg
        {
            std::string name;
            param value;
        };

        /// 构造一次值绑定：所有 param_arg 都应经此入口生成，空 name 表示位置绑定。
        inline param_arg
        make_param_arg(param value)
        {
            return param_arg { {}, std::move(value) };
        }

        /// 构造一次命名值绑定；name 为空时与位置式等价。
        inline param_arg
        make_param_arg(std::string_view name, param value)
        {
            return param_arg { std::string(name), std::move(value) };
        }

        /// 标识符绑定声明：name 为空表示位置绑定，否则为命名绑定；parts 是限定名的各段
        /// （`users` + `name` → `"users"."name"`），渲染时按方言引用后内联进 SQL。
        struct identifier_arg
        {
            std::string name;
            identifier_parts parts;
        };

        /// 是否标识符形态：字母/下划线开头，其余字母/数字/下划线。
        /// 绑定侧用它校验标识符；SQL 扫描器也复用同一判断，
        /// 区分 `{name}` 占位与普通花括号文本（ODBC 转义 `{fn NOW()}` 等）。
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
        inline void
        validate_identifier(std::string_view id)
        {
            if (!is_identifier_text(id))
            {
                throw db_exception(make_error_code(error::invalid_identifier),
                                   "db: invalid SQL identifier '" + std::string(id) + "'");
            }
        }

        /// 构造一次标识符绑定：所有 identifier_arg 都应经此入口生成，逐段校验。
        inline identifier_arg
        make_identifier_arg(std::string_view name, identifier_parts parts)
        {
            for (auto const& part : parts)
            {
                validate_identifier(part);
            }
            return identifier_arg { std::string(name), std::move(parts) };
        }

        /// 把点分限定名拆成段（`t.user` → ["t", "user"]），供 bind_ident 的单字符串
        /// 便捷重载使用；复用 \ref util::split（compress=false，不 trim）。
        /// 注意 util::split 会静默丢弃开头/结尾的分隔符，这里用
        /// "段数 == 点号数 + 1" 的一致性校验兜住，保证 `t.` / `.t` / `t..u` 这类
        /// 畸形输入抛 invalid_identifier 而不是被静默截断；
        /// 每段的合法性仍由 make_identifier_arg 统一校验。
        /// 含反引号等特殊写法的标识符请直接传 identifier_parts，不走拆分。
        inline identifier_parts
        split_identifier(std::string_view dotted)
        {
            auto const parts = httplib::util::split(dotted, ".", false);
            auto const dots = static_cast<std::size_t>(
                std::count(dotted.begin(), dotted.end(), '.'));
            if (parts.empty() || parts.size() != dots + 1)
            {
                throw db_exception(make_error_code(error::invalid_identifier),
                                   "db: invalid SQL identifier '" + std::string(dotted) + "'");
            }
            identifier_parts out;
            out.reserve(parts.size());
            for (auto const part : parts)
            {
                out.emplace_back(part);
            }
            return out;
        }

        /// 从字符串段构造，与 \ref make_identifier_arg(name, identifier_parts) 共用校验。
        inline identifier_arg
        make_identifier_arg(std::string_view name, std::initializer_list<std::string_view> parts)
        {
            return make_identifier_arg(name, make_identifier_parts(parts));
        }

        // ---- 值 → param ----
        template <typename T>
            requires(std::is_same_v<std::decay_t<T>, param>)
        inline param
        to_param(T&& v)
        {
            return std::forward<T>(v);
        }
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

    /// 公共别名：参数类型、转换函数与标识符构造工厂（用户可直接用 make_identifier_arg 构造命名标识符）。
    using detail::param;
    using detail::to_param;
    using detail::make_identifier_arg;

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
    /// 或下面的单段便捷重载。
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
