#pragma once

#include "httplib/db/sql/fragment.hpp"
#include "httplib/db/sql/identifier.hpp"
#include "httplib/export.hpp"
#include <cstdint>
#include <initializer_list>
#include <memory>
#include <vector>

/// \brief 不透明的结构化语句与被 builder / DSL 共用的值对象（含 `sql::cte` 工厂）。
/// \details
/// `statement` 由 \ref select_builder / \ref insert_builder / \ref update_builder /
/// \ref delete_builder / \ref compound_builder 的 `build()` 产生，内部子句结构全部隐藏在
/// 库内，后续增删子句字段不改变公共头布局。调用方只通过 `kind()` 识别语句种类，
/// 把它交给 `session::query` / `session::stmt` / `session::render` 即可。
/// \n
/// `cte_parts` 由 `sql::cte(...)` 构造，交给各类语句 builder 的 `with` / `with_recursive`。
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
    enum class statement_kind : std::uint8_t
    {
        select,
        insert,
        update,
        delete_, // `delete` 是 C++ 关键字
        compound ///< 集合运算（`UNION` / `INTERSECT` / `EXCEPT`）
    };

    /// JOIN 类型；只提供标准连接，不含 FULL / NATURAL / LATERAL。
    enum class join_type : std::uint8_t
    {
        inner,
        left,
        right,
        cross,
    };

    /// 集合运算符。标准 SQL 的封闭集合；SQLite / SQL Server 全支持，MySQL 只支持 UNION。
    enum class set_op : std::uint8_t
    {
        union_,
        union_all,
        intersect,
        intersect_all,
        except_,
        except_all,
    };

    /// 一条 CTE（`WITH` 子句中的一项），由 `sql::cte(...)` 构造，内部布局不公开。
    class HTTPLIB_API cte_parts
    {
      public:
        cte_parts();
        cte_parts(cte_parts const&);
        cte_parts(cte_parts&&) noexcept;
        cte_parts& operator=(cte_parts const&);
        cte_parts& operator=(cte_parts&&) noexcept;
        ~cte_parts();

      private:
        struct impl;
        friend std::shared_ptr<impl>& get_impl(cte_parts& self);
        friend std::shared_ptr<impl> const& get_impl(cte_parts const& self);

        std::shared_ptr<impl> impl_;
    };

    /// INSERT 的结构化行值，由 `sql::make_values(...)` 构造；内部布局不公开。
    class HTTPLIB_API insert_values
    {
      public:
        insert_values();
        insert_values(insert_values const&);
        insert_values(insert_values&&) noexcept;
        insert_values& operator=(insert_values const&);
        insert_values& operator=(insert_values&&) noexcept;
        ~insert_values();

        /// 追加一行（每列一个已绑定占位符的片段）；空行也是合法的一行，由 builder 校验。
        insert_values& append_row(std::vector<fragment> cells);

      private:
        struct impl;
        friend std::unique_ptr<impl>& get_impl(insert_values& self);
        friend std::unique_ptr<impl> const& get_impl(insert_values const& self);
        std::unique_ptr<impl> impl_;
    };

    class HTTPLIB_API statement
    {
      public:
        statement();
        statement(statement const&);
        statement(statement&&) noexcept;
        statement& operator=(statement const&);
        statement& operator=(statement&&) noexcept;
        ~statement();

        /// 当前语句种类（默认构造为空 SELECT）。
        statement_kind kind() const noexcept;

      private:
        friend class select_builder;
        friend class insert_builder;
        friend class update_builder;
        friend class delete_builder;
        friend class compound_builder;

        struct impl;
        explicit statement(std::shared_ptr<impl const> impl) noexcept;
        friend std::shared_ptr<impl const>& get_impl(statement& self);
        friend std::shared_ptr<impl const> const& get_impl(statement const& self);

        std::shared_ptr<impl const> impl_;
    };

    namespace sql
    {
        /// 构造一条 CTE：`name [(columns)] AS (query)`，交给各类语句 builder 的
        /// `with` / `with_recursive`。
        HTTPLIB_API cte_parts cte(identifier_parts name, statement query);

        /// 同上，带列别名。
        HTTPLIB_API cte_parts cte(identifier_parts name,
                                  std::initializer_list<identifier_parts> columns,
                                  statement query);
    } // namespace sql

} // namespace httplib::db
