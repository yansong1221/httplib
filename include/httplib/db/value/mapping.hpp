#pragma once
/// \brief 成员指针映射：把 DTO 成员绑定到结果集列名（\ref row::to / \ref into 的映射参数）。
///
/// 与 `HTTPLIB_DTO_ALIAS` 的分工：别名给成员一个「全局默认列名」，要求类型已用
/// `HTTPLIB_DTO` 描述并登记；这里的映射是**调用点**的显式列清单，不依赖
/// `BOOST_DESCRIBE` 与登记，因此可以只映射部分成员，也可以让同一成员在不同查询里
/// 使用不同的列名（联表别名、多来源表、迁移期新旧列名）。
///
/// \code
///     auto u = res[0].to<user>(db::map_columns(db::map_column<&user::id>("user_id"),
///                                              db::map_column<&user::name>("nick")));
/// \endcode

#include <string_view>
#include <tuple>
#include <type_traits>

namespace httplib::db
{

    /**
     * \brief 映射项：DTO 成员 ↔ 结果集列名。
     * \details \c Member 是目标类型的成员指针（`&T::member`），\c name 是查询结果里的列名。
     *          用 \ref map_columns 组合成映射表后，即可用 \ref row::to 或 \ref into 一次读出整个 DTO。
     */
    template <auto Member>
    struct column_mapping
    {
        /// 目标成员指针（原样保留，供 \ref row::to 展开）。
        static constexpr auto member = Member;
        /// 该成员对应的结果集列名。
        std::string_view name;
    };

    /**
     * \brief 声明「DTO 成员 `Member` 对应列 `name`」。
     * \details 例：`db::map_column<&Panel::id>("id")`。
     * \note 与 `row::column(name)`（按列名取行内下标）不同：这里建立的是**成员 ↔ 列名**映射。
     */
    template <auto Member>
    constexpr column_mapping<Member>
    map_column(std::string_view name) noexcept
    {
        static_assert(std::is_member_object_pointer_v<decltype(Member)>,
                      "db: map_column<> requires a data member pointer such as &T::member");
        return column_mapping<Member> { name };
    }

    /// 把若干 \ref map_column 组合成映射表（`std::tuple`），作为 \ref row::to / \ref into 的映射参数。
    template <typename... Cols>
    constexpr std::tuple<Cols...>
    map_columns(Cols... cols) noexcept
    {
        return std::tuple<Cols...> { cols... };
    }

} // namespace httplib::db
