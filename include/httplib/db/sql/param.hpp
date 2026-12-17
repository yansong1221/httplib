#pragma once

#include "httplib/db/value/field.hpp"
#include "httplib/db/value/temporal.hpp"
#include "httplib/dto/enum.hpp"
#include <boost/json/serialize.hpp>
#include <boost/json/value.hpp>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>

/// \brief 值封送：绑定值类型 \ref param、绑定声明 \ref param_arg 与任意值 → param 的
/// \ref to_param 封送。
/// \details
/// 收集机制（append_or_replace / collect）与自由函数 bind / bind_ident 在 bind.hpp；
/// 标识符域（identifier_parts / 校验 / 拆分）在 identifier.hpp。
/// \n
/// to_param 是开放的重载集：为自定义类型提供绑定，只需在**该类型所在命名空间**定义
/// `to_param(MyType const&)`，\ref bind 的非限定调用会经 ADL 找到它；不要往
/// httplib::db 里补重载——模板定义点之后的普通查找看不到。

namespace httplib::db
{
    // ---- 类型 ----

    /// 参数值：与 \ref field 同一类型；monostate 表示 NULL，text/blob 为拥有或借用，
    /// timestamp 延迟到渲染时做时区换算。
    using param = field;

    /// 参数绑定声明：name 为空表示位置绑定，否则为命名绑定。
    /// 构造入口即类型本身：所有 param_arg 都经下述构造生成，避免聚合初始化绕过语义。
    struct param_arg
    {
        std::string name;
        param value;

        /// 位置绑定。
        explicit param_arg(param v)
            : value(std::move(v))
        {
        }

        /// 命名绑定；name 为空时与位置式等价。
        param_arg(std::string_view n, param v)
            : name(n), value(std::move(v))
        {
        }

        /// 是否命名绑定（name 非空）。
        bool
        is_named() const noexcept
        {
            return !name.empty();
        }
    };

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

    /// 枚举：需用 `HTTPLIB_ENUM` / `HTTPLIB_NESTED_ENUM` 描述。文本模式按文本名绑定
    /// （`HTTPLIB_ENUM_ALIAS` 别名优先，没有别名用枚举名），未匹配的枚举值退回底层整数文本；
    /// 数字模式（`HTTPLIB_ENUM_NUMERIC`）直接绑定底层整数（按有符号 / 无符号类型）。
    template <typename E>
        requires ::httplib::dto::detail::described_enum_v<E>
    inline param
    to_param(E v)
    {
        using enum_type = std::remove_cvref_t<E>;
        using underlying = std::underlying_type_t<enum_type>;
        if constexpr (::httplib::dto::detail::enum_numeric_v<E, ::httplib::dto::alias_scope::db>)
        {
            if constexpr (::httplib::dto::detail::enum_underlying_unsigned_v<E>)
            {
                return static_cast<uint64_t>(static_cast<underlying>(v));
            }
            else
            {
                return static_cast<int64_t>(static_cast<underlying>(v));
            }
        }
        else
        {
            if (auto name = ::httplib::dto::detail::enum_name_of<E, ::httplib::dto::alias_scope::db>(v);
                !name.empty())
            {
                return text(std::string(name));
            }
            if constexpr (std::is_same_v<underlying, bool>)
            {
                return text(std::string(static_cast<bool>(v) ? "1" : "0"));
            }
            else
            {
                return text(std::to_string(static_cast<underlying>(v)));
            }
        }
    }

    /// 仅用 `BOOST_DESCRIBE_ENUM` / `BOOST_DESCRIBE_NESTED_ENUM` 描述的枚举：参数绑定路径给出
    /// 明确的编译期诊断，而不是让调用方在重载解析里收到难以定位的“无匹配函数”。
    template <typename E>
        requires ::httplib::dto::detail::unregistered_enum_v<E>
    inline param
    to_param(E)
    {
        HTTPLIB_ENUM_DETAIL_REQUIRE_DESCRIBED(E);
        return {};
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

} // namespace httplib::db
