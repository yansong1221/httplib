#pragma once
/// \file
/// \brief 数据库模块公共入口（按层分布于 \c httplib/db/ 子目录）。
///
/// 只作为「一次拿全」的便利头；按需包含分层子头的编译更省。目录即分层：
/// - 根：\c fwd.hpp、\c error.hpp、\c options.hpp、\c retry.hpp、\c config.hpp，以及
///   DTO 转换原语 \c conversion.hpp；
/// - \c value/：读出来的数据 —— \ref db::temporal、\ref db::field、\ref db::row、
///   \ref db::result、成员映射 \ref db::map_column / \ref db::map_columns，以及提取器 \ref db::into；
/// - \c sql/：写出去的语句 —— \ref db::identifier_parts、\ref db::param、
///   \ref db::fragment，以及 \c db::sql 子命名空间里的表达式与条件；
/// - \c runtime/：连上之后 —— \ref db::session、\ref db::prepared_statement、
///   \ref db::connection_pool。
///
/// 头名是「能力名」而非类型名：\c value/into.hpp 里没有 \c into 类型（只有
/// \ref row::get 的提取器）、\c sql/dsl.hpp 里是片段拼装工具、\c runtime/pool.hpp
/// 里是 \ref db::connection_pool、\c runtime/statement.hpp 里是
/// \ref db::prepared_statement。头 ↔ 主要内容的对照：
///
/// | 头文件 | 主要内容 |
/// | --- | --- |
/// | \c fwd.hpp | 前向声明 |
/// | \c error.hpp | `db::error` / `db::db_exception` |
/// | \c options.hpp | `db::options` |
/// | \c retry.hpp | `db::retry_policy` / `db::retry_event` |
/// | \c config.hpp | `db::mysql_config` / `db::sqlite_config` / `db::odbc_config` |
/// | \c conversion.hpp | DTO 元数据读取层：`db::dto_row`、数据库侧列名解析、成员 / 键展开与表名读取（`row::to` / `db::into` / `sql/reflect.hpp` 共用；含 \c column.hpp / \c key.hpp / \c table.hpp 的元数据声明） |
/// | \c key.hpp | DTO 键元数据声明 `HTTPLIB_DTO_KEY`（`where_key` 与默认 upsert 冲突目标共用） |
/// | \c table.hpp | DTO 表名解析（默认取类名；可选 `HTTPLIB_DTO_TABLE` 别名覆盖）与 `sql::table_name<T>()` / 各 builder 的类型入口 |
/// | \c value/temporal.hpp | `db::date` / `db::datetime` / `db::time` / `db::timestamp` |
/// | \c value/field.hpp | `db::field` / `db::text` / `db::blob` / `db::column_type` |
/// | \c value/mapping.hpp | 成员指针映射 `db::column_mapping` / `db::map_column` / `db::map_columns` |
/// | \c value/row.hpp | `db::row` |
/// | \c value/result.hpp | `db::result` |
/// | \c value/into.hpp | `row::get<T>` 提取器（无独立类型） |
/// | \c sql/identifier.hpp | `db::identifier_parts` / `db::identifier_arg` |
/// | \c sql/param.hpp | `db::param` / `db::param_arg` / `db::to_param` |
/// | \c sql/bind.hpp | `db::bind()` / `db::bind_ident()` |
/// | \c sql/fragment.hpp | `db::fragment` / `db::literals` / `db::sql::join` |
/// | \c sql/dsl.hpp | 通用片段拼装工具（`order_by` / tuple 版 `values_clause` / `make_values` / 占位符；不含 DTO 反射） |
/// | \c sql/expr_node.hpp | `db::sql::expr` 句柄与表达式运算符枚举（节点结构已移入库内） |
/// | \c sql/expr.hpp | 表达式构造聚合入口（声明拆在 \c sql/expr/ 子头：`core.hpp` / `functions.hpp` / `bitwise.hpp` / `condition.hpp` / `like.hpp`；不含 DTO 反射） |
/// | \c sql/builder.hpp | `db::select_builder` / `insert_builder` / `update_builder` / `delete_builder` / `compound_builder`（聚合入口，声明拆在 `sql/builder/` 子头） |
/// | \c sql/reflect.hpp | DTO 反射唯一公共入口：名称解析 `col_name` / `table_name`、成员指针 `col`、列 / 值推导 `dto_columns` / `make_values(dto_rows)` / `values_clause(dto_rows)`、条件 `dto_eq` / `dto_key_eq` / `dto_null_mode` |
/// | \c sql/statement.hpp | `db::statement` / `db::cte_parts` / `db::insert_values`（不透明句柄；语句子句结构在库内隐藏）与 `sql::cte(...)` 工厂 |
/// | \c runtime/statement.hpp | `db::prepared_statement` |
/// | \c runtime/session.hpp | `db::session` / `db::query_log_entry` |
/// | \c runtime/pool.hpp | `db::connection_pool` / `db::pool_params` |
///
/// 命名空间基本保持扁平 `httplib::db`，不随目录分层；子命名空间只留给真正的子语言：
/// `db::literals`（SQL 字面量）与 `db::sql`（表达式与条件、语句组装入口、片段拼装与 `join`）。
///
/// \code
///     auto sess = co_await httplib::db::session::connect(ex, "sqlite", "db=:memory:");
///     auto rows = co_await sess.query("SELECT id FROM t WHERE state = :s", httplib::db::bind("OK"));
/// \endcode
///
/// 实现位于 \c lib/db/（同一套层名）与 \c lib/db/backend/{mysql,odbc,sqlite}/（各后端）。

// 根层
#include "httplib/db/config.hpp"
#include "httplib/db/conversion.hpp"
#include "httplib/db/error.hpp"
#include "httplib/db/fwd.hpp"
#include "httplib/db/options.hpp"
#include "httplib/db/retry.hpp"
#include "httplib/db/runtime/pool.hpp"
#include "httplib/db/runtime/session.hpp"
#include "httplib/db/runtime/statement.hpp"
#include "httplib/db/sql/bind.hpp"
#include "httplib/db/sql/builder.hpp"
#include "httplib/db/sql/dsl.hpp"
#include "httplib/db/sql/expr.hpp"
#include "httplib/db/sql/fragment.hpp"
#include "httplib/db/sql/identifier.hpp"
#include "httplib/db/sql/param.hpp"
#include "httplib/db/sql/reflect.hpp"
#include "httplib/db/sql/statement.hpp"
#include "httplib/db/table.hpp"
#include "httplib/db/value/field.hpp"
#include "httplib/db/value/into.hpp"
#include "httplib/db/value/mapping.hpp"
#include "httplib/db/value/result.hpp"
#include "httplib/db/value/row.hpp"
#include "httplib/db/value/temporal.hpp"
#include "httplib/dto/alias.hpp"

// 值层

// SQL 构造层

// 运行期层
