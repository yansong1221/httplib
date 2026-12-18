#pragma once

/// \file
/// \brief 语句内部结构（AST parts）。
/// \details
/// 本头只允许 \c lib/ 内部与白盒测试包含。公共 \c httplib/db/sql/statement.hpp
/// 只暴露不透明 `statement` / `cte_parts` / `insert_values`，内部子句增删字段不会影响 ABI；
/// 库内通过各句柄类的友元 `get_impl` 访问本文件中的 `impl` 结构。

#include "httplib/db/sql/expr_node.hpp"
#include "httplib/db/sql/fragment.hpp"
#include "httplib/db/sql/identifier.hpp"
#include "httplib/db/sql/statement.hpp"
#include <cstdint>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace httplib::db
{

    /// 行锁模式。`share` 即 MySQL/PG 的 `FOR SHARE`。
    enum class lock_mode
    {
        update,
        share,
    };

    /// 行锁意图：模式 + 等待行为。语法由方言决定（`FOR UPDATE [NOWAIT|SKIP LOCKED]` 等）。
    struct lock_parts
    {
        lock_mode mode = lock_mode::update;
        bool nowait = false;
        bool skip_locked = false;
    };

    /// 子查询条件种类。
    enum class subquery_kind
    {
        exists, ///< `[NOT] EXISTS (subquery)`
        in,     ///< `{col} [NOT] IN (subquery)`
    };

    /// 一条结构化子查询条件。嵌套语句以 shared_ptr 持有，避免
    /// `statement -> parts -> subquery_condition -> statement` 的值递归。
    struct subquery_condition
    {
        subquery_kind kind = subquery_kind::exists;
        bool negate = false;
        /// `in` 的左侧列；`exists` 忽略。
        identifier_parts column;
        /// 嵌套语句（结构化，执行时才由方言编译）。
        std::shared_ptr<statement const> query;
    };

    /// 一个表引用：普通表（可带别名）、派生表（子查询）或原始 SQL 表来源（表函数 / 索引提示等）。
    /// \details
    /// `raw` 非空即为原始表来源（原样渲染后按需追加别名）；
    /// 否则 `query` 非空即为派生表，此时 `name` 忽略且 `alias` 必填；
    /// 三者都空视为非法，由方言在编译时报错。派生表在执行时才由同一方言递归编译。
    struct table_source
    {
        identifier_parts name;
        std::shared_ptr<statement const> query;
        std::string alias;
        fragment raw;
    };

    /// JOIN 的结构化描述：类型 + 表来源 + `ON` / `USING` 二选一。
    struct join_parts
    {
        join_type type = join_type::inner;
        table_source source;
        /// 结构化 ON 条件；空表达式时不输出 ON（如 CROSS JOIN）。
        sql::expr on;
        /// 非空时渲染 `USING (...)`；否则渲染 `ON`（`on` 为空则不输出，如 CROSS JOIN）。
        std::vector<identifier_parts> using_columns;
    };

    /// SELECT 列：表达式 + 可选别名。
    struct select_item
    {
        sql::expr value;
        std::string alias;
    };

    /// ORDER BY 键：表达式 + 方向。
    struct order_item
    {
        sql::expr value;
        bool desc = false;
    };

    /// WHERE 子句：结构化条件 + `EXISTS` / `IN` 子查询条件。
    struct where_parts
    {
        std::vector<sql::expr> conditions;
        /// 结构化子查询条件（EXISTS / IN），执行时由方言递归编译。
        std::vector<subquery_condition> subqueries;
    };

    /// 语句尾部的排序与分页：`ORDER BY` / `LIMIT` / `OFFSET`。
    struct tail_parts
    {
        std::vector<order_item> order;
        std::optional<std::int64_t> limit;
        std::optional<std::int64_t> offset;
    };

    /// SELECT 的结构化子句。
    struct select_parts
    {
        bool distinct = false;
        std::vector<select_item> columns;
        /// FROM 表来源（普通表或派生表）。
        std::optional<table_source> from;
        std::vector<join_parts> joins;
        where_parts where;
        std::vector<sql::expr> group_by;
        std::vector<sql::expr> having;
        tail_parts tail;
        /// 行锁意图（`FOR UPDATE` / `FOR SHARE`）；语法由方言决定。
        std::optional<lock_parts> lock;
    };

    /// upsert 冲突时的动作。这是 SQL 的封闭集合，不随后端增加而变化。
    enum class upsert_action
    {
        update,  ///< `DO UPDATE` / `ON DUPLICATE KEY UPDATE`
        nothing, ///< `DO NOTHING` / 无操作更新
    };

    /// upsert 意图：冲突键 + 冲突时要更新的列 + 冲突动作。
    struct upsert_parts
    {
        /// 冲突键（主键 / 唯一约束的列）。空表示交给后端隐含处理。
        std::vector<identifier_parts> target;

        /// 冲突时要更新的列；`action == nothing` 时忽略。只是 `updates` 的便捷写法：
        /// `build()` 会把它展开成 `assign(col, incoming(col))`。
        std::vector<identifier_parts> update;

        /// 冲突动作：更新，或什么都不做。
        upsert_action action = upsert_action::update;

        /// 冲突时要执行的赋值表达式（如 `assign(col, add(incoming(col), val(1)))`）。
        std::vector<sql::expr> updates;
    };

    /// INSERT 的结构化子句。`upsert` 有值即为 upsert 语义。
    struct insert_parts
    {
        table_source table;

        /// 目标列清单（可空：`INSERT INTO t VALUES (...)` 时不带列名）。
        std::vector<identifier_parts> columns;

        /// 结构化 VALUES（推荐）：方言可整体重排。
        std::optional<insert_values> values;

        /// 原始 VALUES 片段（`.values(fragment)` 的兼容路径）。
        std::vector<fragment> raw_values;

        /// `INSERT ... SELECT ...` 的来源查询。
        std::shared_ptr<statement const> select_source;

        /// 手写 SQL 的尾部片段（`insert_builder::tail`），原样接在 VALUES 之后。
        std::vector<fragment> raw_tail;

        std::optional<upsert_parts> upsert;

        /// `RETURNING` / `OUTPUT` 的列（方言决定语法与位置）。
        std::vector<fragment> returning;
    };

    /// UPDATE 的结构化子句。
    struct update_parts
    {
        table_source table;
        std::vector<sql::expr> sets;
        /// 多表来源（`UPDATE ... FROM ...`；MySQL 渲染成逗号列表）。空表示单表。
        std::vector<table_source> from_sources;
        where_parts where;
        tail_parts tail;
        /// `RETURNING` / `OUTPUT` 的列。
        std::vector<fragment> returning;
    };

    /// DELETE 的结构化子句。
    struct delete_parts
    {
        table_source table;
        /// 多表来源（`DELETE FROM ... USING ...`）。空表示单表。
        std::vector<table_source> using_sources;
        where_parts where;
        tail_parts tail;
        /// `RETURNING` / `OUTPUT` 的列。
        std::vector<fragment> returning;
    };

    /// `WITH [RECURSIVE] cte, ...` 前缀。属于整条语句，而不是某个 parts。
    struct with_parts
    {
        bool recursive = false;
        std::vector<cte_parts> ctes;
    };

    /// 集合运算的一个右操作数：运算符 + 子语句（执行时由同一方言递归编译）。
    struct compound_operand
    {
        set_op op = set_op::union_;
        std::shared_ptr<statement const> query;
    };

    /// 集合运算的结构化子句：`<first> <op> <query> ... [ORDER BY ...] [LIMIT/OFFSET]`。
    struct compound_parts
    {
        std::shared_ptr<statement const> first;
        std::vector<compound_operand> rest;
        tail_parts tail;
    };

    struct statement::impl
    {
        std::optional<with_parts> with;
        // 顺序必须与 statement_kind 一致（index 即 kind）。
        std::variant<select_parts, insert_parts, update_parts, delete_parts, compound_parts> parts;
    };

    struct cte_parts::impl
    {
        identifier_parts name;
        std::vector<identifier_parts> columns;
        std::shared_ptr<statement const> query;
    };

    struct insert_values::impl
    {
        std::vector<std::vector<fragment>> rows;
    };

} // namespace httplib::db
