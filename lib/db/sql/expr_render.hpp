#pragma once

#include "httplib/db/sql/expr_node.hpp"

namespace httplib::db
{
    class dialect;
}

namespace httplib::db::detail
{

    /// 用给定方言把结构化表达式渲染成片段（标识符 / 值占位名在渲染期生成；
    /// 标量子查询交给同一方言递归 `compile`）。空表达式返回空片段。库内部使用。
    /// \param top_level 为根节点时省略最外层的括号：便于 \ref sql::expr::to_fragment 得到
    ///                  与 `to_fragment()` 一致的 `col = ?` 文本；执行期渲染一律传 `false`，
    ///                  保证嵌套子表达式始终带括号。
    fragment render_expr(sql::expr const& e, dialect const& d, bool top_level = false);

} // namespace httplib::db::detail
