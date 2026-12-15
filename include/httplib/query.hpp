#pragma once
/// \file
/// \brief 查询参数模块公共入口：\ref params 容器 + `httplib::query` 的 DTO 适配器。
///
/// 模块布局与 `db` / `dto` / `jwt` 同构（门面 + 同名子目录，类型都在子目录里）：
/// - `query/params.hpp`：\ref params —— URL 查询串与表单体的共用容器；
/// - `query/conversion.hpp`：`httplib::query::from` / `try_from` / `to`，按 `HTTPLIB_DTO`
///   描述、`HTTPLIB_DTO_ALIAS` 别名与 `HTTPLIB_DTO_COLUMN` 的 query 参与标志整组读写。
///
/// 只需要容器就包含 `httplib/query/params.hpp`（不拉进 Boost.Describe）；只需要 DTO 适配
/// 就包含 `httplib/query/conversion.hpp`（它会一并带上容器）。
///
/// \code
///     #include <httplib/query.hpp>
///     auto q = httplib::query::from<page_query>(req.query_params());
///     httplib::query::params back = httplib::query::to(q);
/// \endcode

#include "httplib/query/conversion.hpp"
#include "httplib/query/params.hpp"
