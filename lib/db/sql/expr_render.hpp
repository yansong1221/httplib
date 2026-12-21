#pragma once

#include "httplib/db/sql/expr_node.hpp"
#include "httplib/db/sql/identifier.hpp"

namespace httplib::db
{
    class dialect;
}

namespace httplib::db::detail
{

    /// 表达式渲染上下文（库内部）。默认空上下文保持原有渲染行为。
    struct expr_render_context
    {
        /// 非空时，upsert 冲突更新表达式里的单段列引用 `sql::col("c")`
        /// 渲染为 `{qualifier}.{c}`，避免与本次插入行（MySQL `new` /
        /// SQL Server `source`）的同名未限定列产生歧义；已带限定的列保持原样。
        identifier_parts existing_row_qualifier;
    };

    /// 用给定方言把结构化表达式渲染成片段（标识符 / 值占位名在渲染期生成；
    /// 标量子查询交给同一方言递归 `compile`）。空表达式返回空片段。库内部使用。
    /// \param top_level 为根节点时省略最外层的括号：便于 \ref sql::expr::to_fragment 得到
    ///                  与 `to_fragment()` 一致的 `col = ?` 文本；执行期渲染一律传 `false`，
    ///                  保证嵌套子表达式始终带括号。
    /// \param ctx 渲染上下文；目前仅用于 upsert 更新表达式限定已有行列。
    fragment render_expr(sql::expr const& e,
                         dialect const& d,
                         bool top_level = false,
                         expr_render_context const& ctx = {});

} // namespace httplib::db::detail
