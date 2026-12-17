#pragma once
/// \brief DTO 别名作用域（数据库 / JSON / query）。
///
/// `HTTPLIB_DTO_ALIAS` 与 `HTTPLIB_ENUM_ALIAS` 共用同一套作用域标签：
/// 不写作用域时是通用别名 `all`，三个适配器都可见；写 `httplib::dto::db` /
/// `httplib::dto::json` / `httplib::dto::query` 只覆盖该场景，未覆盖的场景回退到通用别名。

namespace httplib::dto
{
    /**
     * \brief 别名作用域：同一成员或枚举值可以为数据库、JSON、query 各绑定一个名字。
     * \details 不写作用域的别名属于 `all`，三个适配器都可见；写作用域只覆盖该场景，
     *          未覆盖的场景继续看 `all`（连 `all` 都没有就用原名）。
     */
    enum class alias_scope
    {
        all,   ///< 通用别名：数据库、JSON、query 共用
        db,    ///< 只用于数据库
        json,  ///< 只用于 JSON
        query  ///< 只用于 query / 表单
    };

    /// \ref alias_scope::db 的简写，作为 `HTTPLIB_DTO_ALIAS` / `HTTPLIB_ENUM_ALIAS` 的作用域参数。
    inline constexpr alias_scope db = alias_scope::db;
    /// \ref alias_scope::json 的简写，作为 `HTTPLIB_DTO_ALIAS` / `HTTPLIB_ENUM_ALIAS` 的作用域参数。
    inline constexpr alias_scope json = alias_scope::json;
    /// \ref alias_scope::query 的简写，作为 `HTTPLIB_DTO_ALIAS` / `HTTPLIB_ENUM_ALIAS` 的作用域参数。
    inline constexpr alias_scope query = alias_scope::query;
} // namespace httplib::dto
