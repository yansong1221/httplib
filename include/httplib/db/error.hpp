#pragma once
#include "httplib/export.hpp"
#include <boost/system/error_code.hpp>
#include <stdexcept>
#include <string>
#include <type_traits>

namespace httplib::db
{

    /// \brief 数据库模块错误码。
    /// \details 描述数据层自身的语义错误（SQL/参数绑定、结果集访问、会话状态、连接池），
    /// 让调用方按 \ref db_exception::code() 分流而不必匹配错误消息。
    /// \n
    /// 少数驱动错误会被归类到本枚举（\ref deadlock / \ref lock_timeout /
    /// \ref connection_lost / \ref outcome_unknown），供重试与故障处理按语义分流；
    /// 其余后端 / 驱动 / 系统层面的错误（MySQL 错误号、SQLite rc、ODBC SQLSTATE、
    /// 文件 I/O）仍按各后端既有方式报告（大多通过 \ref db_exception::what()）。
    enum class error
    {
        /// 语句里的占位符没有对应的绑定值：命名参数未绑定，或完全没有绑定。
        unbound_parameter = 1,
        /// 位置参数的个数与语句中的占位符个数不一致（多或少；具体方向见 \ref db_exception::what()）。
        parameter_count_mismatch,
        /// 同一次执行里命名参数与位置参数混用。
        mixed_parameters,
        /// 合并 SQL 片段时出现同名命名参数。
        duplicate_parameter,
        /// 带参数的语句里包含多条 SQL（后端 prepare 只会执行第一条）。
        multi_statement_not_supported,
        /// 结果集中不存在所请求的列名。
        column_not_found,
        /// 取到的字段无法转换为请求的 C++ 类型：类型不符、超出表示范围或文本解析失败。
        type_mismatch,
        /// 需要非 NULL 的位置取到了 NULL（如 \ref into(vector) / \ref into(scalar)）。
        null_value,
        /// 结果集行数超过固定长度数组（`std::array` / C 数组）的容量。
        too_many_rows,
        /// 会话尚未连接，或语句尚未 prepare。
        not_initialized,
        /// 在 wait_timeout 内没有从连接池借到连接（含 fail-fast）。
        acquire_timeout,
        /// 请求了未注册的后端名。
        unknown_backend,
        /// 连接池已停止，无法再借出连接。
        pool_closed,
        /// 连接工厂返回空会话，建连未成功。
        connection_failed,
        /// 标识符（表名 / 列名）不合法或包含不允许的字符。
        invalid_identifier,
        /// 位置式标识符的个数与 `{name}` 占位符个数不一致。
        identifier_count_mismatch,
        /// `{name}` 命名标识符占位没有对应的 bind_ident(name, parts)。
        unbound_identifier,
        /// 合并 SQL 片段时出现同名命名标识符（`{name}`）。
        duplicate_identifier,
        /// 死锁 / 序列化失败（MySQL 1213、SQL Server 1205、SQLSTATE 40001、
        /// SQLite BUSY / LOCKED）：服务端已回滚，整条语句或整个事务可以安全重跑。
        deadlock,
        /// 锁等待超时（MySQL 1205、SQL Server 1222 等）：持锁方可能长时间占用，默认不重试。
        lock_timeout,
        /// 传输层断开或连接状态已不可信：语句是否生效未知，重试是 at-least-once。
        connection_lost,
        /// 提交（COMMIT）阶段断开连接：无法判断是否已提交，不能自动重试，需调用方核对。
        outcome_unknown,
        /// 在已打开的事务里传入语句级重试策略；事务内请用
        /// `with_transaction(f, db::retry_deadlock())` 重跑整段事务。
        invalid_retry_scope,
    };

    HTTPLIB_API boost::system::error_code make_error_code(error e);

    /**
     * \brief 数据库模块抛出的异常类型。
     * \details
     * 携带一个 boost::system::error_code，用于区分服务端错误与客户端/传输错误。
     */
    class db_exception : public std::runtime_error
    {
      public:
        db_exception(boost::system::error_code ec, std::string const& what) : std::runtime_error(what), ec_(ec) {}

        /// 返回错误码。
        boost::system::error_code const&
        code() const noexcept
        {
            return ec_;
        }

      private:
        boost::system::error_code ec_;
    };

} // namespace httplib::db

namespace boost::system
{
    /// 让 `error` 可直接隐式转换为 `boost::system::error_code`
    /// （如 `boost::system::error_code ec = httplib::db::error::type_mismatch;`），
    /// 与 httplib::client::error 的注册方式保持一致。
    template <>
    struct is_error_code_enum<httplib::db::error> : std::true_type
    {
    };
} // namespace boost::system
