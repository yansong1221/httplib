#pragma once

#include "httplib/db/sql/expr_node.hpp"
#include "httplib/db/sql/fragment.hpp"
#include "httplib/export.hpp"
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <variant>
#include <vector>

/// \brief 一条由 builder 描述的待执行语句。
/// \details
/// 与「意图信封」不同，\ref statement 保留的是**结构化子句**（列 / FROM / JOIN / WHERE /
/// 分页 / upsert / RETURNING / 行锁 / 子查询 / CTE……），而不是一段拼好的 SQL。执行时由会话
/// 后端的私有 `dialect::compile` 把这些子句渲染成该后端的 SQL：方言因此可以重排甚至整句重写
/// （例如 SQL Server 的 MERGE），而不只是往尾部追加。
/// \n
/// 调用方不需要传方言、也不需要知道后端类型：`co_await sess.query(builder)` 即可（builder 会
/// 隐式转换为 statement，`build()` 仍是显式入口）。
/// 该类型仅由 \ref select_builder / \ref insert_builder / \ref update_builder /
/// \ref delete_builder / \ref compound_builder 的 `build()` 产生，不应手工构造。
/// \n
/// 同一条 statement 可嵌入子查询 / 派生表 / CTE，也可在不同查询中重复使用；但**同一条实例
/// （以及同一个 \ref cte_parts / \ref fragment）在一次编译中只能出现一次**：占位符按进程内
/// 唯一名登记，同一次编译里嵌入两次会在执行时抛 \ref error::duplicate_identifier。
/// 需要在同一查询里多处使用同一段子查询时，请分别 `build()` 出多份（拷贝 statement 不换名，
/// 仍会撞）。

namespace httplib::db
{

    class statement;
    class select_builder;
    class insert_builder;
    class update_builder;
    class delete_builder;
    class compound_builder;

    /// 语句种类。这是 SQL 的封闭动词集合，**不随后端增加而变化**：
    /// 新增后端不会改动它，只有新增一种语句（如未来 MERGE）才会。
    enum class statement_kind
    {
        select,
        insert,
        update,
        delete_, // `delete` 是 C++ 关键字
        compound ///< 集合运算（`UNION` / `INTERSECT` / `EXCEPT`）
    };

    /// JOIN 类型；只提供标准连接，不含 FULL / NATURAL / LATERAL。
    enum class join_type
    {
        inner,
        left,
        right,
        cross,
    };

    /// 一个表引用：普通表（可带别名）、派生表（子查询）或原始 SQL 表来源（表函数 / 索引提示等）。
    /// \details
    /// SELECT 的 FROM / JOIN、UPDATE / DELETE / INSERT 的目标表以及多表 DML 的来源都用它，
    /// 因此“表怎么引用”只有一种表示。`raw` 非空即为原始表来源（原样渲染后按需追加别名）；
    /// 否则 `query` 非空即为派生表，此时 `name` 忽略且 `alias` 必填；
    /// 三者都空视为非法，由方言在编译时报错。派生表在执行时才由同一方言递归编译。
    struct table_source
    {
        identifier_parts name;
        std::shared_ptr<statement const> query;
        fragment raw;
        std::string alias;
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
    /// 执行时由同一方言递归编译，因此子查询同样享受方言的渲染规则。
    struct subquery_condition
    {
        subquery_kind kind = subquery_kind::exists;
        bool negate = false;
        /// `in` 的左侧列；`exists` 忽略。
        identifier_parts column;
        /// 嵌套语句（结构化，执行时才由方言编译）。
        std::shared_ptr<statement const> query;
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
    /// \details
    /// 两类条件语义相同（都按 AND 合并），只是子查询要多一层递归编译，所以放在一起、
    /// 由方言按顺序合并渲染。SELECT / UPDATE / DELETE 共用本结构。
    struct where_parts
    {
        std::vector<sql::expr> conditions;
        /// 结构化子查询条件（EXISTS / IN），执行时由方言递归编译。
        std::vector<subquery_condition> subqueries;
    };

    /// 语句尾部的排序与分页：`ORDER BY` / `LIMIT` / `OFFSET`。
    /// \details
    /// 只是意图，语法由方言决定（如 SQL Server 的 `OFFSET ... FETCH`）。SELECT / UPDATE /
    /// DELETE / 集合运算共用本结构；INSERT 没有这几个子句，因此不持有它。
    struct tail_parts
    {
        std::vector<order_item> order;
        std::optional<std::int64_t> limit;
        std::optional<std::int64_t> offset;
    };

    /// SELECT 的结构化子句。所有 identifier / 值占位都已登记在片段里，
    /// 方言 writer 据此组装；分页 / 行锁只是意图，由方言决定语法。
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
    /// \details
    /// 只描述「要什么」，语法由后端方言决定（`ON DUPLICATE KEY UPDATE` / `ON CONFLICT
    /// (target) DO UPDATE|DO NOTHING` / `MERGE ... ON`）。用结构体而不是并列参数，是为了
    /// 以后加「冲突谓词」「更新表达式」等字段时**不改各后端签名**。
    struct upsert_parts
    {
        /// 冲突键（主键 / 唯一约束的列）。空表示交给后端隐含处理：MySQL 用主键，
        /// SQLite 作用于任意唯一约束；需要 `MERGE ... ON` 的后端则要求非空。
        std::vector<identifier_parts> target;

        /// 冲突时要更新的列；`action == nothing` 时忽略。只是 \ref updates 的便捷写法：
        /// `build()` 会把它展开成 `assign(col, incoming(col))`。
        std::vector<identifier_parts> update;

        /// 冲突动作：更新，或什么都不做。
        upsert_action action = upsert_action::update;

        /// 冲突时要执行的赋值表达式（如 `assign(col, add(incoming(col), val(1)))`）。
        /// 非空时优先于 \ref update；`update` 的列清单只是它的便捷写法，
        /// `build()` 会把列清单规范成 `assign(col, incoming(col))` 放进这里，方言只渲染这里。
        std::vector<sql::expr> updates;
    };

    /// INSERT 的结构化行值（列清单在 \ref insert_parts::columns）。
    struct insert_values
    {
        std::vector<std::vector<fragment>> rows;
    };

    /// INSERT 的结构化子句。`upsert` 有值即为 upsert 语义。
    struct insert_parts
    {
        table_source table;

        /// 目标列清单（可空：`INSERT INTO t VALUES (...)` 时不带列名）。
        /// 结构化 VALUES 与 `INSERT ... SELECT` 共用这一份列清单。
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

    /// 一条 CTE（`WITH` 子句中的一项）。
    struct cte_parts
    {
        identifier_parts name;
        /// 可选列别名：`name (col, ...) AS (...)`。
        std::vector<identifier_parts> columns;
        std::shared_ptr<statement const> query;
    };

    /// `WITH [RECURSIVE] cte, ...` 前缀。属于整条语句，而不是某个 parts。
    struct with_parts
    {
        bool recursive = false;
        std::vector<cte_parts> ctes;
    };

    /// 集合运算符。标准 SQL 的封闭集合；SQLite / SQL Server 全支持，MySQL 只支持 UNION。
    enum class set_op
    {
        union_,
        union_all,
        intersect,
        intersect_all,
        except_,
        except_all,
    };

    /// 集合运算的一个右操作数：运算符 + 子语句（执行时由同一方言递归编译）。
    struct compound_operand
    {
        set_op op = set_op::union_;
        std::shared_ptr<statement const> query;
    };

    /// 集合运算的结构化子句：`<first> <op> <query> ... [ORDER BY ...] [LIMIT/OFFSET]`。
    /// 参与运算的子语句必须是 SELECT / 集合运算；排序与分页作用于整个结果集。
    struct compound_parts
    {
        std::shared_ptr<statement const> first;
        std::vector<compound_operand> rest;
        tail_parts tail;
    };

    class HTTPLIB_API statement
    {
      public:
        statement() = default;

        /// 当前语句种类（与 `parts_` 的 variant 索引一一对应）。
        statement_kind
        kind() const noexcept
        {
            return static_cast<statement_kind>(parts_.index());
        }

        /// `WITH` 前缀；无 CTE 时为空。
        std::optional<with_parts> const&
        with_clause() const noexcept
        {
            return with_;
        }

        select_parts const&
        as_select() const
        {
            return std::get<select_parts>(parts_);
        }

        insert_parts const&
        as_insert() const
        {
            return std::get<insert_parts>(parts_);
        }

        update_parts const&
        as_update() const
        {
            return std::get<update_parts>(parts_);
        }

        delete_parts const&
        as_delete() const
        {
            return std::get<delete_parts>(parts_);
        }

        compound_parts const&
        as_compound() const
        {
            return std::get<compound_parts>(parts_);
        }

      private:
        friend class select_builder;
        friend class insert_builder;
        friend class update_builder;
        friend class delete_builder;
        friend class compound_builder;

        // 顺序必须与 statement_kind 一致（index 即 kind）。
        std::variant<select_parts, insert_parts, update_parts, delete_parts, compound_parts> parts_;
        std::optional<with_parts> with_;
    };

} // namespace httplib::db
