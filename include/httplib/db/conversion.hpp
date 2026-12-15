#pragma once
/// \file
/// \brief DTO ↔ 数据库的转换原语：成员展开、列名解析与编译期校验。
///
/// 数据库侧所有按 DTO 推导的入口（`row::to`、`db::into`、`dto_columns`、`make_values`、
/// `update_builder::set(dto)`、`dto_eq` …）都通过这里的四个原语完成，因此「数据库列名怎么取」
/// 只有一份实现：先看 `httplib::dto_db` 作用域的别名，再回退通用别名，最后回退成员名。
/// JSON（`httplib/json/conversion.hpp`）与 query（`httplib/query/conversion.hpp`）的适配器
/// 同理，只是各自只看自己的作用域。
///
/// 集中在这一层还带来两点结构性收益：
/// - 新增一条按 DTO 推导的路径时不可能漏写 `dto_alias_scope::db`——它只出现在
///   \ref detail::member_name 里；
/// - 登记检查与数据库侧重名检查只维护一份诊断文案，各入口的报错完全一致。
///
/// 本头只依赖 `httplib/dto/alias.hpp`（Boost.Describe + 别名），不包含行、结果集或标识符
/// 类型，所以 `value/` 与 `sql/` 两层都可以包含它，`sql/` 也不必反向依赖 `value/`。

#include "httplib/dto/alias.hpp"

#include <boost/describe/members.hpp>
#include <boost/mp11/algorithm.hpp>
#include <cstddef>
#include <string_view>
#include <type_traits>

namespace httplib::db
{
    namespace detail
    {
        /**
         * \brief 该类型是否可按成员映射的 DTO：公共描述成员（含继承来的）至少一个。
         * \details 有意**不**检查登记：未登记的类型仍然命中 DTO 重载，由 \ref require_dto
         *          给出「先写 HTTPLIB_DTO」的诊断。若把登记写进约束，重载会静默消失，
         *          调用方只能看到「不支持的类型」，反而更难定位。
         */
        template <typename T, bool = boost::describe::has_describe_members<T>::value>
        inline constexpr bool is_dto_v = false;

        template <typename T>
        inline constexpr bool is_dto_v<T, true>
            = (boost::mp11::mp_size<boost::describe::describe_members<T, ::httplib::detail::dto_member_mods>>::value
               > 0);

        /// 成员在数据库侧的列名：`dto_db` 别名 > 通用别名 > 成员名。
        /// 全项目唯一取 `dto_alias_scope::db` 的地方。
        template <class Md>
        constexpr std::string_view
        member_name() noexcept
        {
            return ::httplib::detail::dto_field_name_of<Md, dto_alias_scope::db>();
        }

        /**
         * \brief 使用 DTO 前走一遍的固定检查：已登记，且数据库侧名字两两不冲突。
         * \details 登记是 ODR 保护（别名靠 ADL 查找，漏登记会让不同翻译单元算出不同列名）；
         *          重名检查会实例化带冲突成员名的诊断，见
         *          \ref httplib::detail::dto_require_unique_names_v。
         */
        template <typename T>
        constexpr void
        require_dto() noexcept
        {
            using dto_type = std::remove_cvref_t<T>;
            HTTPLIB_DTO_DETAIL_REQUIRE_REGISTERED(dto_type);
            if constexpr (is_dto_v<dto_type>)
            {
                static_assert(::httplib::detail::dto_require_unique_names_v<dto_type, dto_alias_scope::db>,
                              "httplib: duplicate database column name: an HTTPLIB_DTO_ALIAS alias collides "
                              "with another member name/alias of the same type");
            }
        }

        /// 按声明顺序展开全部公共描述成员：`fn(Md, name)`，`name` 是数据库侧列名。
        /// 各调用方只关心其中一半（只取名字、只绑定值或两样都要）时忽略另一个参数即可。
        template <typename T, typename Fn>
        constexpr void
        for_each_member(Fn&& fn)
        {
            require_dto<T>();
            boost::mp11::mp_for_each<
                boost::describe::describe_members<std::remove_cvref_t<T>, ::httplib::detail::dto_member_mods>>(
                [&fn](auto Md) { fn(Md, member_name<decltype(Md)>()); });
        }
    } // namespace detail

    /**
     * \brief 可按成员映射的 DTO（described 且有公共数据成员）。
     * \details 数据库侧所有按 DTO 推导的重载（`row::to`、`db::into`、各 builder 的 DTO 形态）
     *          都用它做重载约束；是否**登记**由函数体里的 \ref detail::require_dto 检查，
     *          这样漏登记时得到的是「先写 HTTPLIB_DTO」而不是「没有匹配的重载」。
     */
    template <typename T>
    concept dto_row = detail::is_dto_v<std::remove_cvref_t<T>>;

} // namespace httplib::db
