#pragma once

#include "db/dialect/param_args.hpp"
#include "dialect.hpp"
#include "httplib/db/sql/bind.hpp"
#include "httplib/db/value/result.hpp"
#include "httplib/forward.hpp"
#include "db/dialect/lexer.hpp"
#include <boost/asio/awaitable.hpp>
#include <cstddef>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace httplib::db::detail
{

    /// 后端 prepared statement 句柄（不透明）。由统一层（session）缓存并回传给后端执行/关闭。
    /// 用 std::shared_ptr<void> 持有后端特定资源（后端可带自定义 deleter），
    /// 句柄按值拷贝/析构自动增减引用；close_statement 显式释放（如 MySQL 需先异步关闭服务端语句），
    /// 即使未调用 close_statement，缓存析构也会兜底释放底层资源。
    struct statement_handle
    {
        std::shared_ptr<void> state;
    };

    /**
     * \brief 数据库后端接口（每条连接一个实例）。
     * \details
     * 统一层（session / prepared_statement）只与本接口交互，不感知具体数据库。
     * \n
     * - 参数化语句统一由 session 层 prepare → 缓存 / 执行 → close，后端只提供原语：
     *   \ref prepare() 服务器端 prepare，\ref execute_statement() 绑定并执行，\ref close_statement() 释放；
     * - 占位符文本由 \ref placeholder() 提供，渲染层只维护编号、按序号向后端取值；
     * - time_point 参数的时区换算由各后端自行消化（MySQL 用会话 UTC 偏移，SQLite 视为 UTC）。
     * \n
     * 接口用协程签名：MySQL 后端内部 `co_await` 网络操作；SQLite 后端把同步的 sqlite3 调用
     * 投递到共享 `net::thread_pool` 上、每条连接独立的 strand 执行，完成后切回调用方 executor
     * 恢复协程，不阻塞 io 线程。
     */
    struct backend
    {
        virtual ~backend() = default;

        /// 第 index 个（0 起）绑定占位符的文本；name 为参数名（位置绑定时为空串）。
        /// 默认 `?`（MySQL / SQLite）；PostgreSQL 用 `$N`，命名风格后端可直接用 name。
        virtual std::string
        placeholder(size_t index, std::string_view name) const
        {
            (void)index;
            (void)name;
            return "?";
        }

        /// 标识符（表名 / 列名）的引用文本。默认标准 SQL `"name"`。
        /// \ref validate_identifier 已保证 id 只含字母/数字/下划线，无需再转义引号。
        virtual std::string
        quote_identifier(std::string_view id) const
        {
            validate_identifier(id);
            std::string out;
            out.reserve(id.size() + 2);
            out.push_back('"');
            out.append(id);
            out.push_back('"');
            return out;
        }

        /// 一次渲染期间使用的 SQL 词法规则快照。默认按 SQL 标准；
        /// 后端自行构造并返回自己的规则（如 MySQL 的 `#` 与 `--` 空白规则）。
        virtual sql_lex_rules
        lex_rules() const
        {
            return {};
        }

        /// 该后端的 SQL 方言（分页 / upsert 等片段由它生成）。默认通用方言。
        /// 具体后端覆盖以返回自己的方言；session 执行 \ref statement 时用它渲染意图。
        virtual dialect const&
        sql_dialect() const
        {
            return ansi_dialect();
        }

        /// 建立连接 / 打开数据库文件。
        virtual net::awaitable<void> connect() = 0;

        /// 断开并重新建立连接（保留原配置）。默认等价于 connect()。
        virtual net::awaitable<void>
        reconnect()
        {
            co_await connect();
        }

        /// 底层连接当前是否可用（出错后由各后端标记）。
        virtual bool
        alive() const
        {
            return true;
        }

        /// 探测存活；失败返回 false 并标记连接失效。
        virtual net::awaitable<bool> ping() = 0;

        /// 执行纯文本 SQL（无参数）。
        virtual net::awaitable<result> execute(std::string_view sql) = 0;

        /// 服务器端 prepare 一条语句，返回句柄（由统一层缓存，最终必须 close_statement）。
        virtual net::awaitable<statement_handle> prepare(std::string_view sql) = 0;

        /// 绑定参数并执行已 prepare 的语句（参数按占位符出现顺序排列）。
        virtual net::awaitable<result> execute_statement(statement_handle h, std::vector<param> const& params) = 0;

        /// 释放语句句柄（缓存逐出 / 连接重置时）。不得抛异常，错误由后端内部消化。
        virtual net::awaitable<void> close_statement(statement_handle h) noexcept = 0;

        virtual net::awaitable<void> begin() = 0;
        virtual net::awaitable<void> commit() = 0;
        virtual net::awaitable<void> rollback() = 0;
    };

} // namespace httplib::db::detail
