#pragma once

#include "httplib/db/error.hpp"
#include "httplib/db/exception.hpp"
#include "httplib/util/misc.hpp"
#include <algorithm>
#include <cctype>
#include <concepts>
#include <cstddef>
#include <initializer_list>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

/// \brief 标识符：段列表类型 \ref identifier_parts、绑定声明 \ref identifier_arg、
/// 构造工厂 \ref make_identifier_parts / \ref make_identifier_arg 与校验。
/// \details
/// 收集机制（append_or_replace / collect）与自由函数 bind / bind_ident 在 binder.hpp；
/// 值封送（param / param_arg / to_param）在 param.hpp。

namespace httplib::db
{

    namespace detail
    {
        // ---- 类型 ----

        /// 标识符段列表：限定名的各段，渲染时每段按方言引用后用 `.` 连接。
        /// 两种构造：
        /// - 点分字符串（隐式转换）：任何收 identifier_parts 的地方都可直接传
        ///   `"t.user"` → ["t", "user"]；空串或空段（`"t."` / `".t"` / `"t..u"`）
        ///   构造时即抛 invalid_identifier；
        /// - 段列表：`identifier_parts{"t", "user"}`；列表形式不拆点号，
        ///   段里出现点号会在绑定时抛 invalid_identifier。
        /// 也可继续用 \ref make_identifier_parts 工厂；只读访问与
        /// `std::vector<std::string>` 同形（begin / size / empty / operator[]）。
        class identifier_parts
        {
          public:
            identifier_parts() = default;

            /// 点分字符串构造（主版本）：按 '.' 拆段；空串或空段抛 invalid_identifier。
            identifier_parts(std::string_view dotted)
            {
                // util::split 会静默丢弃开头/结尾的分隔符，用
                // "段数 == 点号数 + 1" 的一致性校验兜住畸形输入。
                auto const raw = httplib::util::split(dotted, ".", false);
                auto const dots = static_cast<std::size_t>(
                    std::count(dotted.begin(), dotted.end(), '.'));
                if (raw.empty() || raw.size() != dots + 1)
                {
                    throw db_exception(make_error_code(error::invalid_identifier),
                                       "db: invalid SQL identifier '" + std::string(dotted) + "'");
                }
                parts_.reserve(raw.size());
                for (auto const part : raw)
                {
                    if (part.empty())
                    {
                        // 中间空段（"t..u"）不会触发上面的段数校验，这里兜住
                        throw db_exception(make_error_code(error::invalid_identifier),
                                           "db: invalid SQL identifier '" + std::string(dotted) + "'");
                    }
                    parts_.emplace_back(part);
                }
            }

            /// 字符串隐式转换构造：const char* / std::string / string_view 到此
            /// 都只经过一次用户定义转换（若经由 string_view 中转会变成两次，
            /// 字面量将无法隐式转换到 identifier_parts）。
            template <typename S>
                requires(std::convertible_to<S const&, std::string_view>
                         && !std::same_as<std::decay_t<S>, identifier_parts>)
            identifier_parts(S&& dotted)
                : identifier_parts(std::string_view(dotted))
            {
            }

            /// 段列表构造：各段即限定名的各段，不做点号拆分。
            identifier_parts(std::initializer_list<std::string_view> parts)
            {
                parts_.reserve(parts.size());
                for (auto part : parts)
                {
                    parts_.emplace_back(part);
                }
            }

            // ---- 只读访问（与 std::vector<std::string> 同形）----

            auto
            begin() const noexcept
            {
                return parts_.begin();
            }

            auto
            end() const noexcept
            {
                return parts_.end();
            }

            std::size_t
            size() const noexcept
            {
                return parts_.size();
            }

            bool
            empty() const noexcept
            {
                return parts_.empty();
            }

            std::string const&
            operator[](std::size_t index) const
            {
                return parts_[index];
            }

            // ---- 构建（工厂与内部拆分用）----

            void
            push_back(std::string_view part)
            {
                parts_.emplace_back(part);
            }

            void
            reserve(std::size_t n)
            {
                parts_.reserve(n);
            }

            friend bool
            operator==(identifier_parts const& lhs, identifier_parts const& rhs)
            {
                return lhs.parts_ == rhs.parts_;
            }

            friend bool
            operator!=(identifier_parts const& lhs, identifier_parts const& rhs)
            {
                return lhs.parts_ != rhs.parts_;
            }

          private:
            std::vector<std::string> parts_;
        };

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
            return identifier_parts(parts);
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
    } // namespace detail

    // ---- 公共 API ----

    /// 公共别名：标识符段列表、构造工厂与绑定声明构造
    /// （用户可直接用 make_identifier_parts / make_identifier_arg，不必进 detail）。
    using detail::identifier_parts;
    using detail::make_identifier_parts;
    using detail::make_identifier_arg;

} // namespace httplib::db
