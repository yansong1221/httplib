#pragma once

/// \file
/// \brief 语句组装器聚合入口：SELECT / INSERT / UPDATE / DELETE / 集合运算。
/// \details
/// 每个 builder 只累积**结构化子句**（列 / FROM / JOIN / WHERE / 分页 / upsert / CTE……），
/// `build()` 返回 \ref db::statement，builder 也可隐式转换为 statement（`sess.query(builder)`
/// 等价于 `sess.query(builder.build())`）。把 statement 交给 `session::query` / `session::stmt` 时，
/// 由会话后端的 `dialect::compile` 在执行前把子句渲染成该后端的 SQL（如 MySQL / SQLite 的
/// `LIMIT ? OFFSET ?`、SQL Server 的 `OFFSET ... FETCH`）。因此 builder、statement 都与具体
/// 数据库无关，调用方不需要知道后端类型；方言也能拿到子句结构，从而整句重写（如 MERGE）。
/// \n
/// 所有标识符（表/列/别名/CTE 名）都走 `{name}` 占位，渲染时由执行后端按方言引用；
/// 值参数走 `:name` 占位。计算列用 \ref db::sql::expr（\c expr.hpp）。
/// \n
/// 每个 builder 只持有自己的不透明实现（`build()` 直接把它转成 \ref db::statement），
/// 内部子句结构（SELECT / INSERT / UPDATE / DELETE / 集合运算各自的 parts，以及共享的 WHERE、
/// 排序分页）全部定义在 `lib/db/sql/` 内，不进入公共头；字段增删不改变公共类型布局。
/// builder 与 statement 保持值语义：拷贝、赋值、移动均受支持。
/// \n
/// 动态条件推荐用 \ref select_builder::where 与 \ref select_builder::where_if：
/// 前者把非空片段按 AND 追加，后者仅在条件成立时追加。
/// \n
/// 具体声明按能力拆在 \c httplib/db/sql/builder/ 子目录：
/// - \c select.hpp / \c insert.hpp / \c update.hpp / \c delete.hpp：四类 DML 组装器；
/// - \c compound.hpp：集合运算组装器。
/// DTO 反射条件 `db::sql::dto_eq`（按显式传入的 `db::sql::dto_null_mode` 选择精确或过滤式等值）
/// 与键条件 `db::sql::dto_key_eq`（按 `HTTPLIB_DTO_KEY` 声明的键成员）是自由函数，声明在
/// \c sql/reflect.hpp；本头不转出它们（`where_eq` / `where_key` 需要的那份声明由各 builder
/// 头自己包含）。
/// 本头是聚合入口，一次拿全；只用到某类语句时可直接包含对应子头。

#include "httplib/db/sql/builder/compound.hpp"
#include "httplib/db/sql/builder/delete.hpp"
#include "httplib/db/sql/builder/insert.hpp"
#include "httplib/db/sql/builder/select.hpp"
#include "httplib/db/sql/builder/update.hpp"
#include "httplib/db/sql/expr.hpp"
