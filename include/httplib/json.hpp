#pragma once
/// \file
/// \brief JSON 模块公共入口（类型分布于 json/ 子目录）。
///
/// 在 Boost.JSON 之上提供 DTO 字段名自定义：`HTTPLIB_DTO` 一次完成
/// `BOOST_DESCRIBE_STRUCT` 描述与登记（数据库整行映射共用同一份登记），
/// `HTTPLIB_DTO_ALIAS` 给成员绑定字段名（不写作用域时三个场景共用，写 `httplib::dto::json`
/// 才会覆盖 JSON 字段名；与 `HTTPLIB_DTO` 同一位置，写在类型所在命名空间），
/// `HTTPLIB_DTO_COLUMN` 可声明 `httplib::json::skip_read` / `httplib::json::skip_write`
/// 跳过反序列化 / 序列化，`httplib::json::value_from` / `httplib::json::value_to`
/// 在读写时使用别名与参与标志，
/// 其余转换仍委托 Boost.JSON，行为与直接调用 `value_from` / `value_to` 一致。
/// 别名按类型递归生效（嵌套 described 类型、optional、常见序列容器、字符串键 map）。
///
/// \code
///     struct user { int64_t id = 0; std::string name; };
///     HTTPLIB_DTO(user, (), (id, name))             // 描述 + 登记；漏写时 value_from 编译期报错
///     HTTPLIB_DTO_ALIAS(user, id, "user_id")            // 三个场景共用
///     HTTPLIB_DTO_ALIAS(user, id, "userId", httplib::dto::json)  // 只改 JSON 字段名
///
///     auto jv = httplib::json::value_from(u);       // {"userId":...,"name":...}
///     user u2 = httplib::json::value_to<user>(jv);
/// \endcode

#include "httplib/dto.hpp"
#include "httplib/json/conversion.hpp"
