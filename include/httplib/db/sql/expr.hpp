#pragma once

/// \file
/// \brief SQL 表达式与条件构造聚合入口：列引用、字面量、函数、算术、位运算、CASE、子查询，
///        以及比较 / IN / BETWEEN / NULL / LIKE 与 AND / OR 组合。
/// \details
/// 表达式是**结构化**的（见 \ref expr_node.hpp）：只在执行时由方言渲染，因此标量子查询也能
/// 交给同一方言递归编译。表达式用于 \ref select_builder 的列 / GROUP BY / ORDER BY、
/// HAVING 条件、UPDATE 的 SET，以及 `where` / `cmp` 的比较操作数。
/// \n
/// **条件只有这一种类型**：`eq` / `cmp` / `in_` / `between` / `is_null` / `like` / `and_` /
/// `or_` / `&&` / `||` 全部收、返回 \ref expr，可直接交给 `where(expr)` / `having(expr)` /
/// `where_if(bool, expr)`。手写 SQL 仍可走 \ref db::fragment 逃生口
/// （`where(fragment)`、`_sql` 字面量、`wrap`）；片段本身不再是条件构造入口。
/// \n
/// 占位名在**渲染期**生成，因此同一个表达式在一条查询里出现两次也不会撞名。
/// \n
/// 具体声明按能力拆在 \c httplib/db/sql/expr/ 子目录：
/// - \c core.hpp：基础构造（`col` / `val` / `func`）、算术 / 一元运算、CASE、SET 赋值、子查询；
/// - \c functions.hpp：聚合、常用函数与时间函数（`date_add` / `from_unix_time`）；
/// - \c bitwise.hpp：位运算与 `& | ^ ~ << >>` 运算符；
/// - \c condition.hpp：比较、`in_` / `between` / `is_null`、`and_` / `or_` 与 `&&` / `||`；
/// - \c like.hpp：`like` / `not_like` 与 `escape_like` / `like_mode`。
/// 本头是聚合入口，一次拿全；只用到某类表达式时可直接包含对应子头。

#include "httplib/db/sql/expr/bitwise.hpp"
#include "httplib/db/sql/expr/condition.hpp"
#include "httplib/db/sql/expr/core.hpp"
#include "httplib/db/sql/expr/functions.hpp"
#include "httplib/db/sql/expr/like.hpp"
