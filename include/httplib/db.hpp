#pragma once
/// \brief 数据库模块公共入口（按层分布于 \c httplib/db/ 子目录）。
///
/// 只作为「一次拿全」的便利头；按需包含分层子头的编译更省。目录即分层：
/// - 根：\c fwd.hpp、\c error.hpp、\c options.hpp、\c retry.hpp、\c config.hpp；
/// - \c value/：读出来的数据 —— \ref db::temporal、\ref db::field、\ref db::row、
///   \ref db::result，以及提取器 \ref db::into；
/// - \c sql/：写出去的语句 —— \ref db::identifier_parts、\ref db::param、
///   \ref db::sql_fragment 与条件 DSL（\c sql/dsl.hpp 里的自由函数）；
/// - \c runtime/：连上之后 —— \ref db::session、\ref db::prepared_statement、
///   \ref db::connection_pool。
///
/// \code
///     auto sess = co_await httplib::db::session::connect(ex, "sqlite", "db=:memory:");
///     auto rows = co_await sess.query("SELECT id FROM t WHERE state = :s", httplib::db::bind("OK"));
/// \endcode
///
/// 实现位于 \c lib/db/（同一套层名）与 \c lib/db/backend/{mysql,odbc,sqlite}/（各后端）。

// 根层
#include "httplib/db/config.hpp"
#include "httplib/db/error.hpp"
#include "httplib/db/fwd.hpp"
#include "httplib/db/options.hpp"
#include "httplib/db/retry.hpp"

// 值层
#include "httplib/db/value/field.hpp"
#include "httplib/db/value/into.hpp"
#include "httplib/db/value/result.hpp"
#include "httplib/db/value/row.hpp"
#include "httplib/db/value/temporal.hpp"

// SQL 构造层
#include "httplib/db/sql/bind.hpp"
#include "httplib/db/sql/dsl.hpp"
#include "httplib/db/sql/fragment.hpp"
#include "httplib/db/sql/identifier.hpp"
#include "httplib/db/sql/param.hpp"

// 运行期层
#include "httplib/db/runtime/pool.hpp"
#include "httplib/db/runtime/session.hpp"
#include "httplib/db/runtime/statement.hpp"
