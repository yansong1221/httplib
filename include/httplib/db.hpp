#pragma once
/// \brief 数据库模块公共入口（类型分布于 \c httplib/db/ 子目录）。
///
/// 只作为「一次拿全」的便利头；按需包含子头的编译更省。核心组成：
/// - 连接与执行：\ref db::session、\ref db::prepared_statement、\ref db::connection_pool；
/// - 参数绑定：\ref db::bind / \ref db::bind_ident / \ref db::identifier_parts；
/// - 结果读取：\ref db::result / \ref db::row / \ref db::field，提取器 \ref db::into；
/// - SQL 片段：\ref db::sql_fragment（文本 + 绑定）与 \ref db::sql_conditions.hpp 里的条件 DSL；
/// - 后端配置：\ref db::mysql_config / \ref db::sqlite_config / \ref db::odbc_config。
///
/// \code
///     auto sess = co_await httplib::db::session::connect(ex, "sqlite", "db=:memory:");
///     auto rows = co_await sess.query("SELECT id FROM t WHERE state = :s", httplib::db::bind("OK"));
/// \endcode
///
/// 实现位于 \c lib/db/（共享层）与 \c lib/db/backend/{mysql,odbc,sqlite}/（各后端）。

#include "httplib/db/binder.hpp"
#include "httplib/db/config.hpp"
#include "httplib/db/connection_pool.hpp"
#include "httplib/db/error.hpp"
#include "httplib/db/extractor.hpp"
#include "httplib/db/field.hpp"
#include "httplib/db/fwd.hpp"
#include "httplib/db/identifier.hpp"
#include "httplib/db/options.hpp"
#include "httplib/db/param.hpp"
#include "httplib/db/prepared_statement.hpp"
#include "httplib/db/result.hpp"
#include "httplib/db/retry.hpp"
#include "httplib/db/row.hpp"
#include "httplib/db/session.hpp"
#include "httplib/db/sql_conditions.hpp"
#include "httplib/db/sql_fragment.hpp"
#include "httplib/db/temporal.hpp"
