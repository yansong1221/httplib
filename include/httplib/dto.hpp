#pragma once
/// \file
/// \brief DTO 描述/登记/别名模块公共入口。
///
/// 用 `HTTPLIB_DTO(TYPE, BASES, MEMBERS)` 一行完成 `BOOST_DESCRIBE_STRUCT` 与登记，
/// 用 `HTTPLIB_DTO_ALIAS(TYPE, MEMBER, NAME[, SCOPE])` 给成员绑定一个名字（不写作用域时
/// 数据库列名、JSON 字段名、query key 共用，写 `httplib::dto::db` / `dto::json` / `dto::query`
/// 只覆盖该场景），用 `HTTPLIB_DTO_COLUMN(TYPE, MEMBER, FLAGS)` 声明成员在某个适配器下跳过
/// 哪些读写操作（标志在 `httplib/{db,json,query}/column.hpp`），或用
/// `HTTPLIB_DTO_REGISTER(TYPE)` 登记一个已描述过的类型。三个宏都写在类型所在命名空间、
/// 紧跟类型定义。数据库整行映射（`row::to` / `db::into`）、JSON 适配器
/// （`httplib::json::value_from` / `value_to`）与 query 适配器共用这份登记、别名与参与标志。
///
/// 枚举类型用 `HTTPLIB_ENUM(TYPE, ENUMERATORS)`（类内嵌套枚举用 `HTTPLIB_NESTED_ENUM`）描述；
/// 它同时生成 Boost.Describe 描述与 httplib 登记，直接写 `BOOST_DESCRIBE_ENUM` /
/// `BOOST_DESCRIBE_NESTED_ENUM` 不会被三个适配器接受。三个适配器都按枚举名文本读写；
/// 用 `HTTPLIB_ENUM_ALIAS(TYPE, ENUMERATOR, NAME[, SCOPE])`
/// 可以给枚举值绑定文本别名（可带 `db` / `json` / `query` 作用域，省略时三个场景共用），
/// 用 `HTTPLIB_ENUM_NUMERIC(TYPE[, SCOPE])` 把某个作用域切换成按底层整数读写
/// （与同作用域文本别名互斥，编译期拒绝）。
///
/// \code
///     struct user { int64_t id = 0; std::string name; enum class role { guest, admin }; };
///     HTTPLIB_DTO(user, (), (id, name))
///     HTTPLIB_ENUM(user::role, guest, admin)
///     HTTPLIB_DTO_ALIAS(user, id, "user_id")                     // 三个场景共用
///     HTTPLIB_DTO_ALIAS(user, id, "userId", httplib::dto::json)   // JSON 另叫 userId
///     HTTPLIB_DTO_COLUMN(user, name, httplib::db::skip_update) // 数据库不更新 name
/// \endcode

#include "httplib/dto/alias.hpp"
#include "httplib/dto/column.hpp"
#include "httplib/dto/enum.hpp"
#include "httplib/dto/registration.hpp"
