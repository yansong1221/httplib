#pragma once
/// \file
/// \brief DTO ↔ 数据库的转换原语：成员展开、列名解析、列参与标志过滤与编译期校验。
///
/// 数据库侧所有按 DTO 推导的入口（`row::to`、`db::into`、`dto_columns`、`make_values`、
/// `insert_builder::values(dto)`、`update_builder::set(dto, mode)`、`dto_eq` …）都通过这里完成，
/// 因此以下规则只有一份实现：
/// - 「数据库列名怎么取」：先看 `httplib::dto::db` 作用域的别名，再回退通用别名，最后回退成员名；
/// - 「表名怎么取」：`HTTPLIB_DTO_TABLE` 别名优先，否则取登记时记录的类名（去掉命名空间）；
/// - 「枚举在数据库侧怎么转换」：按 `httplib::dto::db` 作用域的别名 / 数字模式（读写共用）；
/// - 「哪些成员参与哪类操作」：由类型所在命名空间里的 \ref HTTPLIB_DTO_COLUMN 声明，
///   按 `httplib::db::skip_insert` / `httplib::db::skip_update` / `httplib::db::skip_select` 过滤。
///
/// 参与标志本身（`column`、`column_operation`、`httplib::db::skip_*` 与按操作的
/// 跳过判定）定义在 `httplib/db/column.hpp`，通用的 ADL 声明机制在 `httplib/dto/column.hpp`；
/// 键成员声明（`HTTPLIB_DTO_KEY`）与表名声明（`HTTPLIB_DTO_TABLE`）分别在
/// `httplib/db/key.hpp` / `httplib/db/table.hpp`；本头把数据库侧的成员名解析、表名解析、
/// 枚举作用域转换、登记/重名检查、过滤展开与键成员展开串起来，也是数据库侧唯一读取
/// `httplib::dto::alias_scope::db` 的地方。
///
/// 本头只依赖 `httplib/db/{column,key,table}.hpp` 与 `httplib/dto/enum.hpp`
/// （Boost.Describe + 别名 + 数据库侧参与标志 + 键元数据 + 表名元数据 + 枚举元数据），
/// 不包含行、结果集或标识符类型，所以 `value/` 与 `sql/` 两层都可以包含它，
/// `sql/` 也不必反向依赖 `value/`。

#include "httplib/db/column.hpp"
#include "httplib/db/key.hpp"
#include "httplib/db/table.hpp"
#include "httplib/dto/enum.hpp"

#include <boost/describe/members.hpp>
#include <boost/mp11/algorithm.hpp>
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <string_view>
#include <type_traits>
#include <utility>

namespace httplib::db
{
    namespace detail
    {
        /// 成员在数据库侧的列名：`dto::db` 别名 > 通用别名 > 成员名。
        /// 数据库侧列名解析统一在这里取 `::httplib::dto::alias_scope::db`
        /// （描述符形式 \ref member_name 与成员指针形式 \ref col_name_of 共用同一规则）。
        template <class Md>
        constexpr std::string_view
        member_name() noexcept
        {
            return ::httplib::dto::detail::field_name_of<Md, ::httplib::dto::alias_scope::db>();
        }

        /// 成员指针 → 数据库侧列名（`&T::member` 形式）：与 \ref member_name 同一解析规则
        /// （`dto::db` 作用域别名 > 通用别名 > 成员名）。非成员对象指针或未描述的成员返回空，
        /// 登记与诊断由公共入口 `sql::col_name` 负责。
        template <auto Member>
        constexpr std::string_view
        col_name_of() noexcept
        {
            return ::httplib::dto::detail::field_name_of_member<Member, ::httplib::dto::alias_scope::db>();
        }

        /**
         * \brief 使用 DTO 前走一遍的固定检查：已登记，且数据库侧名字两两不冲突。
         * \details 登记是 ODR 保护（别名靠 ADL 查找，漏登记会让不同翻译单元算出不同列名）；
         *          重名检查会实例化带冲突成员名的诊断，见
         *          \ref httplib::dto::detail::require_unique_names_v。
         */
        template <typename T>
        constexpr void
        require_dto() noexcept
        {
            using dto_type = std::remove_cvref_t<T>;
            HTTPLIB_DTO_DETAIL_REQUIRE_REGISTERED(dto_type);
            if constexpr (::httplib::dto::detail::has_described_members_v<dto_type>)
            {
                static_assert(::httplib::dto::detail::require_unique_names_v<dto_type, ::httplib::dto::alias_scope::db>,
                              "httplib: duplicate database column name: an HTTPLIB_DTO_ALIAS alias collides "
                              "with another member name/alias of the same type");
            }
        }

        /// 把登记宏参数里的类型名规范成简单类名：去掉首尾空白、模板实参与命名空间前缀，
        /// 例如 `"app::user"` → `"user"`、`"app::box<user>"` → `"box"`。返回值指向原字符串。
        constexpr std::string_view
        simple_type_name(std::string_view raw) noexcept
        {
            auto trim = [](std::string_view s) noexcept
            {
                while (!s.empty() && (s.front() == ' ' || s.front() == '\t'))
                {
                    s.remove_prefix(1);
                }
                while (!s.empty() && (s.back() == ' ' || s.back() == '\t'))
                {
                    s.remove_suffix(1);
                }
                return s;
            };
            raw = trim(raw);
            if (auto const open = raw.find('<'); open != std::string_view::npos)
            {
                raw = raw.substr(0, open);
            }
            if (auto const sep = raw.rfind("::"); sep != std::string_view::npos)
            {
                raw = raw.substr(sep + 2);
            }
            return trim(raw);
        }

        /// T 的表名：显式别名（\ref HTTPLIB_DTO_TABLE）优先，否则用登记时记录的类名
        /// （去掉命名空间）。未登记的 T 没有类名元数据，这里返回空，由公共入口
        /// （如 `sql::table_name<T>()`）先做登记检查。
        template <typename T>
        constexpr std::string_view
        table_name_of() noexcept
        {
            using type = std::remove_cvref_t<T>;
            constexpr std::string_view alias = table_alias_of<type>();
            if constexpr (!alias.empty())
            {
                return alias;
            }
            else
            {
                return simple_type_name(::httplib::dto::detail::dto_type_name<type>());
            }
        }

        /// 枚举在数据库作用域下是否按底层整数读写（数字模式）。
        template <typename E>
        inline constexpr bool enum_numeric_db_v
            = ::httplib::dto::detail::enum_numeric_v<E, ::httplib::dto::alias_scope::db>;

        /// 枚举值 → 数据库作用域下的文本名（别名优先，没有别名用枚举名）；未匹配返回空。
        template <typename E>
        constexpr std::string_view
        enum_name_of_db(E v) noexcept
        {
            return ::httplib::dto::detail::enum_name_of<E, ::httplib::dto::alias_scope::db>(v);
        }

        /// 数据库作用域下的文本名 → 枚举值（接受别名与原枚举名，别名优先）。
        template <typename E>
        bool
        enum_from_text_db(std::string_view name, E& out) noexcept
        {
            return ::httplib::dto::detail::enum_from_text<E, ::httplib::dto::alias_scope::db>(name, out);
        }

        /// 数字 → 枚举值（有符号底层类型）；只接受已描述的枚举值。
        template <typename E>
        bool
        enum_from_int64_db(int64_t raw, E& out) noexcept
        {
            return ::httplib::dto::detail::enum_from_int64<E, ::httplib::dto::alias_scope::db>(raw, out);
        }

        /// 数字 → 枚举值（无符号底层类型）；只接受已描述的枚举值。
        template <typename E>
        bool
        enum_from_uint64_db(uint64_t raw, E& out) noexcept
        {
            return ::httplib::dto::detail::enum_from_uint64<E, ::httplib::dto::alias_scope::db>(raw, out);
        }

        /// 按声明顺序展开全部公共描述成员：`fn(Md, name)`，`name` 是数据库侧列名。
        /// 各调用方只关心其中一半（只取名字、只绑定值或两样都要）时忽略另一个参数即可。
        /// 不受 `HTTPLIB_DTO_COLUMN` 标志影响（供显式列名的入口如 `dto_eq` 使用）。
        template <typename T, typename Fn>
        constexpr void
        for_each_member(Fn&& fn)
        {
            require_dto<T>();
            boost::mp11::mp_for_each<
                boost::describe::describe_members<std::remove_cvref_t<T>, ::httplib::dto::detail::member_mods>>(
                [&fn](auto Md) { fn(Md, member_name<decltype(Md)>()); });
        }

        /// 同上，但按数据库操作过滤掉声明了对应 skip 标志的成员。
        /// 过滤后没有任何成员可用时抛 `std::invalid_argument`（避免生成空 INSERT / SET / SELECT）。
        template <typename T, typename Fn>
        void
        for_each_member(::httplib::db::column_operation op, Fn&& fn)
        {
            require_dto<T>();
            std::size_t visited = 0;
            boost::mp11::mp_for_each<
                boost::describe::describe_members<std::remove_cvref_t<T>, ::httplib::dto::detail::member_mods>>(
                [&](auto Md)
                {
                    if (dto_db_skips<decltype(Md)::pointer>(op))
                    {
                        return;
                    }
                    ++visited;
                    fn(Md, member_name<decltype(Md)>());
                });
            if (visited == 0)
            {
                throw std::invalid_argument(
                    "db: every DTO member is skipped for this operation (see HTTPLIB_DTO_COLUMN)");
            }
        }

        /// 按声明顺序展开 DTO 的键成员（\ref HTTPLIB_DTO_KEY）：`fn(Md, name)`，`name` 是
        /// 数据库侧列名。`HTTPLIB_DTO_COLUMN` 的 skip 标志不影响键成员。没有任何键声明时
        /// 抛 `std::invalid_argument`（运行期错误：键是类型上的可选元数据）。
        template <typename T, typename Fn>
        void
        for_each_key(Fn&& fn)
        {
            std::size_t visited = 0;
            for_each_member<T>(
                [&](auto Md, std::string_view name)
                {
                    if constexpr (::httplib::db::detail::dto_has_key<decltype(Md)::pointer>())
                    {
                        ++visited;
                        fn(Md, name);
                    }
                });
            if (visited == 0)
            {
                throw std::invalid_argument(
                    "db: DTO has no key members (declare keys with HTTPLIB_DTO_KEY)");
            }
        }
    } // namespace detail

    /**
     * \brief 可按成员映射的 DTO（described 且有公共数据成员）。
     * \details 数据库侧所有按 DTO 推导的重载（`row::to`、`db::into`、各 builder 的 DTO 形态）
     *          都用它做重载约束；是否**登记**由函数体里的 \ref detail::require_dto 检查，
     *          这样漏登记时得到的是「先写 HTTPLIB_DTO」而不是「没有匹配的重载」。
     */
    template <typename T>
    concept dto_row = ::httplib::dto::detail::has_described_members_v<T>;

} // namespace httplib::db
