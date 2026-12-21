#pragma once
/// \brief DTO 的描述与登记（数据库整行映射与 JSON 别名共用）。
///
/// `HTTPLIB_DTO(TYPE, BASES, MEMBERS)` 一次完成 `BOOST_DESCRIBE_STRUCT` 与登记；
/// 已描述过的类型（例如类里用了 `BOOST_DESCRIBE_CLASS`）用 `HTTPLIB_DTO_REGISTER(TYPE)`
/// 单独登记。登记必须是 ADL 能找到的重载，所以两个宏都写在 **TYPE 所在的命名空间里**。
///
/// 数据库（`httplib::db`）与 JSON（`httplib::json`）共用同一份登记：写一次，两边都可用；
/// 字段别名由 `HTTPLIB_DTO_ALIAS` 统一提供（不写作用域时三个场景共用，写
/// `httplib::dto::db` / `httplib::dto::json` / `httplib::dto::query` 只覆盖该场景）。
///
/// \code
///     struct user { int64_t id = 0; std::string name; };
///     HTTPLIB_DTO(user, (), (id, name))          // 描述 + 登记
///
///     HTTPLIB_DTO_ALIAS(user, id, "user_id")         // 可选：三个场景共用
/// \endcode

#include "httplib/dto/enum.hpp"
#include <boost/describe/class.hpp>
#include <boost/describe/members.hpp>
#include <string_view>
#include <type_traits>

namespace httplib::dto
{
    namespace detail
    {
        /// 登记函数的形参标签：以被登记类型为模板参数，确保只匹配「恰好是该类型」的重载
        /// （避免 `derived*` 经 `base*` 转换命中基类的登记）。
        template <typename T>
        struct register_tag
        {
        };

        /// 永不定义的占位声明。有了它，下面的未限定调用在「没登记」时也能解析到一个函数，
        /// 于是「是否登记」表达为 requires 的真假，而不是硬编译错误。
        void httplib_dto_register();

        /// 是否已在 \c T 所在命名空间里声明登记重载（只能由 \ref HTTPLIB_DTO 产生）。
        template <typename T>
        constexpr bool has_registration() noexcept
        {
            return requires { httplib_dto_register(static_cast<register_tag<T>*>(nullptr)); };
        }

        /// 兜底：登记宏同时声明类型名重载；未登记时返回空（调用方先做登记检查）。
        template <typename T>
        constexpr std::string_view
        httplib_dto_type_name(register_tag<T>) noexcept
        {
            return {};
        }

        /// 登记时写下的类型名（宏参数原样字符串化，如 `"user"` / `"app::user"`）。
        /// 与登记一样靠 ADL 找到 \ref HTTPLIB_DTO / \ref HTTPLIB_DTO_REGISTER 生成的重载，
        /// 保证所有翻译单元看到同一份名字；数据库侧把它去掉命名空间后作为默认表名。
        template <typename T>
        constexpr std::string_view
        dto_type_name() noexcept
        {
            return httplib_dto_type_name(register_tag<std::remove_cvref_t<T>> {});
        }
    } // namespace detail

    /**
     * \brief 类型是否已登记为参与成员名映射的 DTO（数据库整行映射与 JSON 别名共用）。
     * \details 由 \ref HTTPLIB_DTO 在类型所在命名空间里声明一个登记重载后为 `true`
     *          （ADL 查找）。`row::to<T>()`（无显式列映射）、`db::into(...)` 的整行重载、
     *          `httplib::json::value_from` / `value_to` 都要求映射中**每个** described 类型
     *          已登记，否则编译期 `static_assert` 失败。
     *
     *          这条要求是 ODR 保护。别名是靠 ADL 找到的 `constexpr` 重载：若某个翻译单元
     *          没有看到别名声明，它会静默按成员名读写，并与看到别名的翻译单元生成行为不同的
     *          同一模板实例（违反 ODR、行为未定义，且没有任何诊断）。强制登记把这个事故变成
     *          编译错误。显式 `db::map_columns(...)` 不按成员名推导，因此不检查登记。
     */
    template <typename T>
    struct registered : std::bool_constant<detail::has_registration<std::remove_cvref_t<T>>()>
    {
    };

    /// \ref registered 的变量模板形式。
    template <typename T>
    inline constexpr bool registered_v = registered<T>::value;

} // namespace httplib::dto

/**
 * \brief 描述并登记一个 DTO 类型（数据库整行映射与 JSON 别名共用）。
 * \param TYPE    结构体类型（要在它所在的作用域里调用本宏）。
 * \param BASES   基类列表，照抄 `BOOST_DESCRIBE_STRUCT` 的写法，无基类写 `()`。
 * \param MEMBERS 公有数据成员列表，照抄 `BOOST_DESCRIBE_STRUCT` 的写法，
 *                如 `HTTPLIB_DTO(user, (), (id, name))`。
 * \note 等价于 `BOOST_DESCRIBE_STRUCT(TYPE, BASES, MEMBERS)` + \ref HTTPLIB_DTO_REGISTER。
 *       必须写在 **TYPE 所在的命名空间里**（全局类型就写在全局作用域）：`BOOST_DESCRIBE_STRUCT`
 *       依赖 ADL 找描述函数，登记本身也是 ADL 找到的重载，两者都只在类型所在命名空间生效。
 * \note 必须写在该类型的 \ref HTTPLIB_DTO_ALIAS 之前（后者会检查登记是否已生效），并放在**所有**
 *       使用 DTO 映射的翻译单元都能看到的头文件里。
 * \note 只做显式 `db::map_columns(...)` 映射时不需要登记。
 */
#define HTTPLIB_DTO(TYPE, BASES, MEMBERS)                                                           \
    BOOST_DESCRIBE_STRUCT(TYPE, BASES, MEMBERS)                                                     \
    HTTPLIB_DTO_DETAIL_REGISTER(TYPE)

/**
 * \brief 只登记一个已描述过的 DTO 类型（等价于 \ref HTTPLIB_DTO 去掉描述那一步）。
 * \param TYPE 结构体 / 类类型；必须已经被 `BOOST_DESCRIBE_STRUCT` 或 `BOOST_DESCRIBE_CLASS`
 *             描述过。类里只能用 `BOOST_DESCRIBE_CLASS`（它在类内展开），这时就用本宏单独登记。
 * \note 其余要求与 \ref HTTPLIB_DTO 相同：写在类型所在命名空间，且在字段别名宏之前。
 *       漏写时相关映射编译期报错，而不是静默回退成员名
 *       （详见 \ref httplib::dto::registered）。
 */
#define HTTPLIB_DTO_REGISTER(TYPE) HTTPLIB_DTO_DETAIL_REGISTER(TYPE)

/**
 * \brief \ref HTTPLIB_DTO 的实现：在类型所在命名空间声明登记重载。
 * \details 形参是 `detail::register_tag<TYPE>*`，因此只有精确匹配该类型的重载才算数（基类不会顶替）。
 *          `inline` 保证跨翻译单元同一个重载，`[[maybe_unused]]` 让匿名命名空间里的登记不告警。
 */
#define HTTPLIB_DTO_DETAIL_REGISTER(TYPE)                                                           \
    static_assert(::boost::describe::has_describe_members<TYPE>::value,                             \
                  "httplib: HTTPLIB_DTO(" #TYPE ") requires BOOST_DESCRIBE_STRUCT/CLASS for " #TYPE \
                  " (describe the type before registering it)");                                    \
    [[maybe_unused]] inline void httplib_dto_register(::httplib::dto::detail::register_tag<TYPE>*)  \
    {                                                                                               \
    }                                                                                               \
    [[maybe_unused]] inline constexpr ::std::string_view                                            \
        httplib_dto_type_name(::httplib::dto::detail::register_tag<TYPE>) noexcept                  \
    {                                                                                               \
        return #TYPE;                                                                               \
    }

/**
 * \brief 内部用：在需要 DTO 映射的函数体里断言「类型已登记」。
 * \details 文案只维护这一份，`row::to<T>()`、`db::into(...)` 的整行重载与
 *          `httplib::json` 的适配器共用。
 */
#define HTTPLIB_DTO_DETAIL_REQUIRE_REGISTERED(TYPE)                                                 \
    static_assert(::httplib::dto::registered<TYPE>::value,                                          \
                  "httplib: DTO type is not registered with HTTPLIB_DTO: write HTTPLIB_DTO(<type>) " \
                  "in the namespace that declares the type, or HTTPLIB_DTO_REGISTER(<type>) after "    \
                  "BOOST_DESCRIBE_CLASS, and keep that header visible to every translation unit that " \
                  "uses the mapping")
