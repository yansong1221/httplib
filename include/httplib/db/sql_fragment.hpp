#pragma once

#include "binder.hpp"
#include "httplib/config.hpp"
#include <cstddef>
#include <initializer_list>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace httplib::db
{

    /**
     * \brief 一段可组合的 SQL 文本和它的绑定参数。
     * \details
     * 文本里的 `:name` 占位符由调用方写在 `+=` 里；`bind()` 只登记值，不改写文本。
     * 拼好的片段可直接传给 \ref session::query 或 \ref session::stmt，文本与参数会一起绑定。
     * \n
     * 构造只接受 `std::string_view`（内部深拷贝成 `std::string`）。`char const*` / `std::string`
     * 转换成 `sql_fragment` 需要两次用户定义转换，因此不会与 `session::query(std::string_view)`
     * 等重载产生二义性；字面量写法见 \ref literals。
     * \n
     * 命名参数与位置参数不能混用：在同一个片段内 `bind()` 混用、或两个片段 `+=` 合并时混用，
     * 都会立即抛 \ref error::mixed_parameters；片段内命名参数重名时后者覆盖，跨片段合并时
     * 重名则抛 \ref error::duplicate_parameter。位置参数按合并顺序消费。
     * \n
     * 多段拼接可用 \ref join。交给 `session::query` / `session::stmt` 执行时，会先按该后端的
     * 词法规则（注释、引号）解析占位符：SQL 里的命名占位符缺绑定值会抛
     * \ref error::unbound_parameter，位置参数个数与占位符对不上会抛
     * \ref error::parameter_count_mismatch；反过来，`bind()` 了但 SQL 里没出现的命名参数会被忽略。
     * \n
     * \warning 片段只对**绑定值**做参数化；表名/列名等标识符按原文拼接，不会被转义。用外部输入
     *          拼接标识符时，调用方必须自行校验或加引号（本类型不防标识符注入）。
     * \warning blob 参数以非拥有视图存储，调用方需保证缓冲区在 `query` / `stmt` 返回前有效
     *          （与 \ref bind 一致）。
     */
    class HTTPLIB_API sql_fragment
    {
      public:
        sql_fragment() = default;
        sql_fragment(std::string_view text);

        /// 追加原始 SQL 文本（不插入空格，也不解析占位符）。
        sql_fragment& operator+=(std::string_view text);

        /// 合并另一段的文本与参数；命名重名抛 \ref error::duplicate_parameter，
        /// 命名/位置混用抛 \ref error::mixed_parameters。
        sql_fragment& operator+=(sql_fragment const& other);

        /// 绑定参数：`name` 非空为命名绑定，空 `name` 为位置绑定（按占位符出现顺序消费）。
        /// 同一个片段内重复绑定同名参数会覆盖旧值；命名/位置混用会立即抛 \ref error::mixed_parameters。
        template <typename T>
        sql_fragment&
        bind(std::string_view name, T&& value)
        {
            auto v = detail::to_param(std::forward<T>(value));
            if (name.empty())
            {
                return bind_positional(std::move(v));
            }
            return bind_named(name, std::move(v));
        }

        /// 追加一个位置参数（按 `:name` 占位符出现顺序消费）；命名/位置混用会立即抛异常。
        template <typename T>
        sql_fragment&
        bind(T&& value)
        {
            return bind_positional(detail::to_param(std::forward<T>(value)));
        }

        std::string const& text() const;

        std::span<detail::binder const> binds() const;

      private:
        friend class prepared_statement;

        sql_fragment& bind_positional(detail::param v);

        sql_fragment& bind_named(std::string_view name, detail::param v);

        std::string text_;
        std::vector<detail::binder> binds_;
    };

    inline sql_fragment
    operator+(sql_fragment lhs, sql_fragment const& rhs)
    {
        lhs += rhs;
        return lhs;
    }

    inline sql_fragment
    operator+(sql_fragment lhs, std::string_view rhs)
    {
        lhs += rhs;
        return lhs;
    }

    inline sql_fragment
    operator+(std::string_view lhs, sql_fragment const& rhs)
    {
        sql_fragment out(lhs);
        out += rhs;
        return out;
    }

    /// 用 `sep` 连接多个片段；空序列返回空片段。文本与参数按顺序合并，
    /// 冲突规则与 \ref sql_fragment::operator+= 相同。
    inline sql_fragment
    join(std::string_view sep, std::span<sql_fragment const> parts)
    {
        sql_fragment out;
        bool first = true;
        for (auto const& p : parts)
        {
            if (!first)
            {
                out += sep;
            }
            out += p;
            first = false;
        }
        return out;
    }

    /// 同 \ref join，便于 `join(", ", {a, b})` 写法。
    inline sql_fragment
    join(std::string_view sep, std::initializer_list<sql_fragment> parts)
    {
        return join(sep, std::span<sql_fragment const>(parts.begin(), parts.size()));
    }

    /// SQL 字面量：`using namespace httplib::db::literals; auto q = "SELECT ..."_sql;`
    namespace literals
    {
        inline sql_fragment
        operator""_sql(char const* text, std::size_t len)
        {
            return sql_fragment { std::string_view(text, len) };
        }
    } // namespace literals

} // namespace httplib::db
