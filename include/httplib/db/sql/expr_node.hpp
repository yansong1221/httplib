#pragma once

#include "httplib/db/sql/fragment.hpp"
#include "httplib/export.hpp"
#include <memory>

/// \brief 结构化 SQL 表达式句柄与表达式词汇枚举。
/// \details
/// 与「预先渲染成 fragment」不同，\ref httplib::db::sql::expr 只保存**结构**（列 / 值 / 函数 /
/// 运算 / CASE / 标量子查询……）。执行时由会话后端的方言递归渲染：标识符与值占位名都在渲染期
/// 才生成，因此同一个表达式可以安全地在一个查询里出现多次；标量子查询也由同一方言编译。
/// \n
/// 表达式节点的具体结构与 `expr_node` 定义已移入库内，本头只暴露值语义句柄和公开的运算符
/// 枚举（`expr_bitwise::op` / `expr_interval_add::unit`）。构造入口（col / val / add /
/// case_when……）聚合在 \c expr.hpp，具体声明拆在 \c expr/ 子目录。

namespace httplib::db
{
    class statement;
}

namespace httplib::db::sql
{

    struct expr_node;
    class expr;

    namespace detail
    {
        /// 由节点构造表达式（库内工厂，节点结构不公开）。
        expr make_expr(std::shared_ptr<expr_node const> node);
    }

    /// \brief 结构化 SQL 表达式（值语义，内部共享不可变节点）。
    class HTTPLIB_API expr
    {
      public:
        expr() = default;

        /// 是否为空（未构造 / 空片段）。
        bool
        empty() const noexcept
        {
            return node_ == nullptr;
        }

        explicit
        operator bool() const noexcept
        {
            return node_ != nullptr;
        }

        /// 底层节点；空表达式返回 `nullptr`。不完整类型指针对外部调用方仅用于身份比较，
        /// 执行期方言渲染在库内进行。
        expr_node const*
        node() const noexcept
        {
            return node_.get();
        }

        /// 用默认（ANSI）方言渲染成片段。含标量子查询时同样会被编译。
        /// 主要供调试 / 旧代码取文本；正式执行请交给 builder + session。
        fragment to_fragment() const;

      private:
        friend expr detail::make_expr(std::shared_ptr<expr_node const> node);

        explicit expr(std::shared_ptr<expr_node const> node);

        std::shared_ptr<expr_node const> node_;
    };

    namespace detail
    {
        /// 把已封送的值包成表达式节点（`val` 模板的库内落点）。
        HTTPLIB_API expr make_value_expr(::httplib::db::param value);
    }

    /// 二元位运算：`&` / `|` / `^` / `<<` / `>>`。渲染交给方言，
    /// 以便 SQLite 展开没有原生运算符的 XOR、SQL Server 改用移位函数。
    struct expr_bitwise
    {
        enum class op
        {
            bit_and,
            bit_or,
            bit_xor,
            shift_left,
            shift_right,
        };
    };

    /// 时间加减 n 个单位：语义固定为「时间 + n 单位」，具体拼写由方言渲染
    /// （MySQL `DATE_ADD(base, INTERVAL n MINUTE)`、SQLite `datetime(base, n || ' minutes')`、
    /// SQL Server `DATEADD(minute, n, base)`）。`amount` 是绑定值，不拼字面量。
    struct expr_interval_add
    {
        /// 时间单位；只允许这几种，渲染时映射成固定字符串，不接受自由输入。
        enum class unit
        {
            second,
            minute,
            hour,
            day,
        };
    };

} // namespace httplib::db::sql
