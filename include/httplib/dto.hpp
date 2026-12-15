#pragma once
/// \file
/// \brief DTO 描述/登记/别名模块公共入口。
///
/// 用 `HTTPLIB_DTO(TYPE, BASES, MEMBERS)` 一行完成 `BOOST_DESCRIBE_STRUCT` 与登记，
/// 用 `HTTPLIB_DTO_ALIAS(TYPE, MEMBER, NAME[, SCOPE])` 给成员绑定一个名字（不写作用域时
/// 数据库列名、JSON 字段名、query key 共用，写 `httplib::dto_db` / `dto_json` / `dto_query`
/// 只覆盖该场景），或用 `HTTPLIB_DTO_REGISTER(TYPE)` 登记一个已描述过的类型。两个宏都写在
/// 类型所在命名空间、紧跟类型定义。数据库整行映射（`row::to` / `db::into`）、JSON 别名
/// （`httplib::json::value_from` / `value_to`）与 query 适配器共用这份登记与别名。
///
/// \code
///     struct user { int64_t id = 0; std::string name; };
///     HTTPLIB_DTO(user, (), (id, name))
///     HTTPLIB_DTO_ALIAS(user, id, "user_id")                     // 三个场景共用
///     HTTPLIB_DTO_ALIAS(user, id, "userId", httplib::dto_json)   // JSON 另叫 userId
/// \endcode

#include "httplib/dto/alias.hpp"
#include "httplib/dto/registration.hpp"
