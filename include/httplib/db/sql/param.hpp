#pragma once

#include "httplib/db/value/field.hpp"
#include "httplib/db/value/temporal.hpp"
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
/// 收集机制（append_or_replace / collect）与自由函数 bind / bind_ident 在 binder.hpp；
/// 标识符域（identifier_parts / 校验 / 拆分）在 identifier.hpp。

namespace httplib::db
{

    namespace detail
    {
        // ---- 类型 ----

        /// 参数值：与 \ref field 同一类型；monostate 表示 NULL，text/blob 为拥有或借用，
        /// timestamp 延迟到渲染时做时区换算。
        using param = field;

        /// 参数绑定声明：name 为空表示位置绑定，否则为命名绑定。
        struct param_arg
        {
            std::string name;
            param value;
        };

        // ---- 构造 ----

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
    } // namespace detail

    // ---- 公共 API ----

    /// 公共别名：参数值类型、绑定声明构造与值封送
    /// （用户可直接用 make_param_arg / to_param，不必进 detail）。
    using detail::param;
    using detail::make_param_arg;
    using detail::to_param;

} // namespace httplib::db
