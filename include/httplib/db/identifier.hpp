#pragma once

#include "httplib/db/error.hpp"
#include "httplib/db/exception.hpp"
#include "httplib/util/misc.hpp"
#include <algorithm>
#include <cctype>
#include <cstddef>
#include <initializer_list>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

/// \brief 标识符：段列表类型 \ref identifier_parts、绑定声明 \ref identifier_arg、
/// 构造工厂 \ref make_identifier_parts / \ref make_identifier_arg 与校验、点分拆分。
/// \details
/// 收集机制（append_or_replace / collect）与自由函数 bind / bind_ident 在 binder.hpp；
/// 值封送（param / param_arg / to_param）在 param.hpp。

namespace httplib::db
{

    namespace detail
    {
        // ---- 类型 ----

        /// 标识符段列表：限定名按段传入，如 `make_identifier_parts("users", "name")`
        /// 渲染为 `"users"."name"`；每段必须是单个标识符，点号不是分隔符。
        /// 调用方统一用 \ref make_identifier_parts 构造，避免依赖内部结构。
        using identifier_parts = std::vector<std::string>;

        /// 标识符绑定声明：name 为空表示位置绑定，否则为命名绑定；parts 是限定名的各段
        /// （`users` + `name` → `"users"."name"`），渲染时按方言引用后内联进 SQL。
        struct identifier_arg
        {
            std::string name;
            identifier_parts parts;
        };

        // ---- 校验 ----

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

        // ---- 构造 ----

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

        /// 从字符串段构造，与 \ref make_identifier_arg(name, identifier_parts) 共用校验。
        inline identifier_arg
        make_identifier_arg(std::string_view name, std::initializer_list<std::string_view> parts)
        {
            return make_identifier_arg(name, make_identifier_parts(parts));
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
    } // namespace detail

    // ---- 公共 API ----

    /// 公共别名：标识符段列表、构造工厂与绑定声明构造
    /// （用户可直接用 make_identifier_parts / make_identifier_arg，不必进 detail）。
    using detail::identifier_parts;
    using detail::make_identifier_parts;
    using detail::make_identifier_arg;

} // namespace httplib::db
