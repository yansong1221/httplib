#pragma once

#include "db/sql/statement_parts.hpp"
#include "httplib/db/sql/fragment.hpp"
#include <cstdint>
#include <optional>
#include <span>
#include <stdexcept>
#include <string_view>
#include <vector>

/// \brief SQL 方言 writer（库内部）。
/// \details
/// builder 只记录**结构化子句**（列 / FROM / JOIN / 分页 / upsert / CTE / 嵌套语句……，
/// 见 `db::statement`）；真正随数据库变化的 SQL 由本接口在**执行时**渲染 —— session 用后端自己的
/// `backend::sql_dialect()` 把 statement 编译成 \ref fragment，再走原有执行链路。
/// 因此调用方不需要、也拿不到方言对象。
/// \n
/// 新增后端只需实现一个 \ref dialect 子类并让后端返回其单例，改动完全在 \c lib/ 内，
/// 不触及公共头、不新增枚举。默认（未特化的后端）使用 \ref ansi_dialect。

namespace httplib::db
{

    /// 方言 writer（模板方法）：\ref compile 是唯一入口，默认按 \ref statement 的结构化子句
    /// 组装标准 SQL；需要整句重写的方言（如 SQL Server 的 MERGE）可覆写 \ref compile 本身。
    /// 新增一种方言差异子句时，只需在基类加一个带默认实现的钩子，只有真正需要不同语法的
    /// 方言才覆写它。
    class dialect
    {
      public:
        virtual ~dialect();

        /// 把一条 \ref statement 的结构化子句编译成可执行的 \ref fragment。
        /// 默认为标准 SQL writer；方言可整体覆写以重排 / 替换整句。
        virtual fragment
        compile(statement const& st) const;

        /// 渲染函数调用；默认 `NAME(arg, ...)`。方言可覆写以实现不同拼写
        /// （如 SQLite 把 `CONCAT(a, b)` 渲染成 `a || b`）。库内部使用。
        virtual fragment
        render_function(std::string_view name, std::vector<fragment> const& args) const;

        /// 渲染「时间 + n 单位」（\ref db::sql::date_add）。`base`/`amount` 已渲染成片段
        /// （`amount` 通常是绑定占位）。默认给 ANSI 形式 `(base + amount * INTERVAL '1' UNIT)`，
        /// MySQL / SQLite / SQL Server 各自覆写。库内部使用。
        virtual fragment
        render_date_add(fragment const& base, fragment const& amount, sql::expr_interval_add::unit unit) const;

        /// 渲染「Unix 秒 → 当前会话/服务器时区的本地墙上时间」（\ref db::sql::from_unix_time）。
        /// `seconds` 已渲染成片段（通常是绑定占位）。默认给 ANSI 形式（UTC 时间点经 `AT LOCAL`
        /// 转会话时区），MySQL / SQLite / SQL Server 各自覆写。库内部使用。
        virtual fragment
        render_from_unix_time(fragment const& seconds) const;

        /// 渲染二元位运算（\ref db::sql::bit_and 等）。默认直接拼 `lhs & rhs` / `lhs << rhs`；
        /// SQLite 没有 `^` 运算符、SQL Server 没有移位运算符，由各自方言覆写。库内部使用。
        virtual fragment
        render_bitwise(sql::expr_bitwise::op op, fragment const& lhs, fragment const& rhs) const;

        /// 渲染 upsert 更新表达式里的“本次插入值”引用（\ref db::sql::incoming）。
        /// 默认 `excluded.{col}`（SQLite / PostgreSQL）；MySQL 覆写为 `new.{col}`。库内部使用。
        virtual fragment
        render_incoming(identifier_parts const& column) const;

      protected:
        /// 生成 SELECT 主体末尾的分页子句（文本含前导空格）；无分页时返回空片段。
        /// \param has_order 查询是否已有 ORDER BY：标准 SQL / SQL Server 的 OFFSET 语法要求它。
        /// \throws std::invalid_argument 语法要求无法满足（如 SQL Server 无 ORDER BY、MySQL 只有 OFFSET）。
        virtual fragment
        pagination(std::optional<std::int64_t> limit,
                   std::optional<std::int64_t> offset,
                   bool has_order) const = 0;

        /// 生成 INSERT 的 upsert 尾部（拼在 VALUES 之后）；方言不支持时抛 `std::invalid_argument`。
        /// \param intent 冲突键 + 要更新的列 + 冲突动作；以后新增的 upsert 意图字段都加在
        ///               \ref upsert_parts，因此本钩子的签名不需要随字段增加而变化。
        virtual fragment
        on_conflict_update(upsert_parts const& intent) const = 0;

        /// 生成 INSERT 前缀（位于 `INSERT` 与 `INTO` 之间，含尾随空格，默认空）。
        /// MySQL 用它在 `DO NOTHING` 时输出 `INSERT IGNORE INTO`；其他方言保持空。
        virtual fragment
        insert_prefix(insert_parts const& parts) const;

        /// 生成 `RETURNING` / `OUTPUT` 子句（含前导空格）；空列返回空片段。
        /// 默认输出标准 ` RETURNING {col}, ...`；不支持的方言覆写为抛错，
        /// SQL Server 覆写为 ` OUTPUT inserted/deleted.{col}, ...`（按语句种类选伪表）。
        virtual fragment
        returning(statement_kind kind, std::vector<fragment> const& columns) const;

        /// `RETURNING` / `OUTPUT` 是否位于语句主体之前（SQL Server 的 `OUTPUT` 必须在
        /// `VALUES` / `SET` / `FROM` / `WHERE` 之前）；默认 false（放在语句末尾）。
        virtual bool
        returning_before_body() const;

        /// 生成 SELECT 的行锁子句（含前导空格），如 ` FOR UPDATE SKIP LOCKED`。
        /// 默认输出标准语法；不支持尾部行锁的方言可覆写为抛错或返回空，
        /// 改由 \ref row_lock_on_sources / \ref row_lock_hint 在表来源上输出表提示。
        virtual fragment
        row_lock(lock_parts const& lock) const;

        /// 行锁是否以表来源提示的形式输出（SQL Server `WITH (UPDLOCK, ROWLOCK)`）。
        /// 默认 false：调用 \ref row_lock 输出标准尾部子句。
        virtual bool
        row_lock_on_sources() const;

        /// 生成附加在 FROM / JOIN 表来源之后的锁提示（含前导空格）；仅在
        /// \ref row_lock_on_sources 返回 true 时调用。
        virtual fragment
        row_lock_hint(lock_parts const& lock) const;

        /// 生成 UPDATE / DELETE 的 `ORDER BY` / `LIMIT` / `OFFSET` 尾部（含前导空格）。
        /// 标准 SQL 不允许对 DML 排序或限制：默认在任一子句出现时抛错；支持的方言（如 MySQL）覆写。
        /// \param tail 排序与分页意图（\ref db::tail_parts）。
        /// \param multi_table 是否带 `FROM` / `USING` 多表来源（部分方言的多表 DML 不支持排序 / 限制）。
        virtual fragment
        update_delete_tail(tail_parts const& tail, bool multi_table) const;

        /// UPDATE 的目标部分（`UPDATE ` 之后、`SET` 之前）。默认只有目标表；
        /// 把来源放进逗号列表的方言（MySQL）覆写为 `{table}, {source}, ...`；
        /// SQL Server 带别名/多表时只输出别名（目标表在 FROM 里以别名出现）。
        virtual fragment
        update_target(update_parts const& parts) const;

        /// UPDATE 的来源部分，插在 `SET ...` 之后（含前导空格）。
        /// 默认渲染标准 ` FROM {source}, ...`；来源已在 \ref update_target 输出的方言覆写为空；
        /// SQL Server 把目标表及别名一并放进 `FROM`，满足 `UPDATE x ... FROM t AS x`。
        virtual fragment
        update_from(update_parts const& parts) const;

        /// DELETE 的动词前缀（默认 `DELETE FROM `）。SQL Server 带别名/多表时用 `DELETE `，
        /// 目标引用放在 \ref delete_target，实际表来源放在 \ref delete_from。
        virtual fragment
        delete_prefix(delete_parts const& parts) const;

        /// DELETE 的目标引用部分（前缀之后、`WHERE` 之前）。
        /// 默认 `{table}[ USING {source}, ...]`；不支持的方言覆写为抛错或改用 \ref delete_from。
        virtual fragment
        delete_target(delete_parts const& parts) const;

        /// DELETE 的来源部分（目标引用之后、`WHERE` 之前，含前导空格）。
        /// 默认空片段（标准方言的 `USING` 已由 \ref delete_target 输出）；
        /// SQL Server 带别名/多表时输出 ` FROM {table}, {source}, ...`。
        virtual fragment
        delete_from(delete_parts const& parts) const;

        /// 渲染 `WITH [RECURSIVE] ...` 前缀（含尾随空格）；供覆写 \ref compile 的方言复用。
        fragment render_with_clause(with_parts const& with) const;

        /// 渲染一个表来源（普通表 / 派生表 + 别名），供方言钩子复用。
        fragment render_table_source(table_source const& src) const;
    };

    /// 通用 / 标准方言：分页用 `LIMIT ? OFFSET ?`（MySQL、SQLite 均支持），不支持 upsert。
    /// 未实现自身方言的后端使用它。
    dialect const&
    ansi_dialect();

    /// \ref db::sql::date_add 的时间单位映射成 SQL 关键字文本；未知值抛 std::invalid_argument。
    /// 供各方言渲染 \ref dialect::render_date_add 复用（只接受固定枚举，无注入面）。
    inline std::string_view
    interval_unit_text(sql::expr_interval_add::unit unit)
    {
        switch (unit)
        {
            case sql::expr_interval_add::unit::second:
                return "SECOND";
            case sql::expr_interval_add::unit::minute:
                return "MINUTE";
            case sql::expr_interval_add::unit::hour:
                return "HOUR";
            case sql::expr_interval_add::unit::day:
                return "DAY";
        }
        throw std::invalid_argument("db: unknown interval unit");
    }

} // namespace httplib::db
