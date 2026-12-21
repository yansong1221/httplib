#pragma once

/// \file
/// \brief 集合运算组装器 `db::compound_builder`。

#include "httplib/db/sql/dsl.hpp"
#include "httplib/db/sql/expr_node.hpp"
#include "httplib/db/sql/fragment.hpp"
#include "httplib/db/sql/statement.hpp"
#include "httplib/export.hpp"
#include <cstdint>
#include <initializer_list>
#include <memory>
#include <optional>
#include <string_view>
#include <type_traits>

namespace httplib::db
{

    /// \brief 集合运算组装器：`UNION [ALL]` / `INTERSECT [ALL]` / `EXCEPT [ALL]`。
    /// \details
    /// 第一条子语句由构造函数给出，之后用 `append` 或便捷方法追加。参与运算的子语句
    /// 必须是 SELECT 或另一个集合运算；整体可带 `ORDER BY` / `LIMIT` / `OFFSET` 与 CTE。
    class HTTPLIB_API compound_builder
    {
      public:
        explicit compound_builder(statement first);
        compound_builder(compound_builder const&);
        compound_builder(compound_builder&&) noexcept;
        compound_builder& operator=(compound_builder const&);
        compound_builder& operator=(compound_builder&&) noexcept;
        ~compound_builder();

        /// 追加一个集合运算（最通用形态）。
        compound_builder& append(set_op op, statement query);

        compound_builder& union_(statement query);
        compound_builder& union_all(statement query);
        compound_builder& intersect(statement query);
        compound_builder& intersect_all(statement query);
        compound_builder& except_(statement query);
        compound_builder& except_all(statement query);

        /// 整体结果的排序（语法由方言决定）。
        compound_builder& order_by(sql::order_keys keys);
        compound_builder& order_by(identifier_parts col, bool desc = false);
        compound_builder& order_by(sql::expr e, bool desc = false);

        /// 按 DTO 成员指针追加整体结果排序；列名走 \ref db::dto_column_name（别名优先）。
        /// `qualifier` 可作表限定前缀，`desc` 为真降序。
        template <auto Member>
        compound_builder&
        order_by(std::string_view qualifier = {}, bool desc = false)
        {
            return order_by(sql::detail::dto_column_identifier<Member>(qualifier), desc);
        }

        /// 仅接受 `bool` 的方向形式（`order_by<&T::m>(true)`），避免字符串字面量被当作方向。
        template <auto Member, typename Desc>
            requires std::is_same_v<std::remove_cvref_t<Desc>, bool>
        compound_builder&
        order_by(Desc desc)
        {
            return order_by(sql::detail::dto_column_identifier<Member>({}), static_cast<bool>(desc));
        }

        /// 整体结果的分页（语法由方言决定）。
        compound_builder& limit(std::int64_t count);
        compound_builder& offset(std::int64_t count);

        /// 追加 CTE；执行时渲染成 `WITH name AS (...) <compound>`。
        compound_builder& with(cte_parts cte);
        compound_builder& with(std::initializer_list<cte_parts> ctes);
        compound_builder& with_recursive(cte_parts cte);

        /// 组装为 \ref db::statement。没有任何右操作数时抛 `std::invalid_argument`。
        statement build() const;

        /// 等价于 \ref build()：session 的 query / stmt / render 可直接接收 builder。
        operator statement() const
        {
            return build();
        }

      private:
        struct impl;
        friend std::unique_ptr<impl>& get_impl(compound_builder& self);
        friend std::unique_ptr<impl> const& get_impl(compound_builder const& self);
        std::unique_ptr<impl> impl_;
    };

    namespace sql
    {
        /// 以 \p first 为第一条子语句开始一个集合运算。
        HTTPLIB_API compound_builder compound(statement first);
    } // namespace sql

} // namespace httplib::db
