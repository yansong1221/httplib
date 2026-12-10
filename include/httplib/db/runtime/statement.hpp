#pragma once

#include "httplib/db/sql/bind.hpp"
#include "httplib/db/value/into.hpp"
#include "httplib/db/fwd.hpp"
#include "httplib/forward.hpp"
#include "httplib/db/value/result.hpp"
#include "httplib/db/retry.hpp"
#include "httplib/db/sql/fragment.hpp"
#include <boost/asio/awaitable.hpp>
#include <boost/json/value.hpp>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace httplib::db
{

    /**
     * \brief 预编译语句。
     * \details
     * 由 \ref session::stmt 创建，使用命名占位符 `:name`（内部重写为 `?`）。
     * \n
     * `execute()` 复用 session 的 LRU 语句缓存；\ref session::query 系列不缓存，需要重复执行
     * 同一条 SQL 请改用本类。
     * \n
     * 参数分两层，执行之间互不影响：
     * - `bind(...)` / `bind_ident(...)` 设置「默认参数」，对后续每次 `execute()` 都生效；
     * - `execute(db::bind(...), ...)` 传入「本次参数」，只对这一次执行生效，不写回语句。
     * \n
     * 合并顺序为 `stmt(sql_fragment)` 的预置参数 → `bind()` 默认参数 → 本次参数；命名参数同名时
     * 在合并阶段替换原值，不留下重复项，位置参数按顺序追加。`execute()` 不会消费或复位参数；
     * 要重新开始一组默认参数，调用 \ref reset() 清空 `bind()` 追加的部分
     * （`stmt(sql_fragment)` 的预置参数保留）。
     * \n
     * `:name` 占位符既可按名字绑定（`bind("name", v)`），也可按出现顺序做位置绑定（`bind(v)`）；
     * 同一语句内不能混用两种方式，混用会在 `bind()` 时立即抛 \ref error::mixed_parameters。
     * \n
     * `{name}` 标识符占位符同理，默认值由 \ref bind_ident 提供（这种语句可用
     * 字符串构造：`sess.stmt("SELECT {c} FROM {t}")`）；`execute(db::bind_ident(...))` 则只对
     * 这一次执行生效。三层顺序为片段预置 → `bind_ident*()` 默认 → 本次，命名同名后者覆盖、
     * 位置式按顺序追加。
     * \n
     * 绑定值多给不会报错：SQL 里没有出现的命名参数直接忽略；反之，SQL 里的命名占位符没有
     * 绑定值会在执行时抛 \ref error::unbound_parameter，位置参数个数与占位符对不上会抛
     * \ref error::parameter_count_mismatch（都发生在访问数据库之前）。
     * \n
     * \warning 语句是 \ref session::stmt 创建的临时视图：请勿保存到 session 之外，session 销毁后
     *          语句即失效。
     */
    class HTTPLIB_API prepared_statement
    {
      public:
        prepared_statement(prepared_statement&&) noexcept;
        prepared_statement& operator=(prepared_statement&&) noexcept;
        ~prepared_statement();

        prepared_statement(prepared_statement const&) = delete;
        prepared_statement& operator=(prepared_statement const&) = delete;

        /** 追加一个默认位置参数，按占位符出现顺序消费。
         *  暂不支持 `std::vector` / `std::array` 自动展开；`IN (...)` 请用 \ref join 显式拼接。 */
        template <typename T>
        prepared_statement&
        bind(T&& v)
        {
            return bind_param(detail::to_param(std::forward<T>(v)));
        }

        /** 设置默认命名参数（对应 `:name` 占位符，同名覆盖）。 */
        template <typename T>
        prepared_statement&
        bind(std::string_view name, T&& v)
        {
            return bind_param(name, detail::to_param(std::forward<T>(v)));
        }

        /** 追加一个默认位置标识符，按 `{name}` 占位符出现顺序消费。
         *  只接受一个 identifier_parts：`bind_ident(db::make_identifier_parts("users", "name"))`。 */
        prepared_statement&
        bind_ident(identifier_parts parts)
        {
            return bind_ident_impl({}, std::move(parts));
        }

        /** 设置默认命名标识符（对应 `{name}` 占位符，同名覆盖）。
         *  只接受一个 identifier_parts：
         *  `bind_ident("c", db::make_identifier_parts("users", "name"))`。 */
        prepared_statement&
        bind_ident(std::string_view name, identifier_parts parts)
        {
            return bind_ident_impl(name, std::move(parts));
        }

        /// 清空 `bind()` / `bind_ident*()` 追加的默认参数，回到 `stmt()` 创建时的状态
        /// （sql_fragment 的预置参数保留）。
        void reset();

        /// 用默认参数执行语句。
        net::awaitable<result> execute();

        /// 用默认参数 + 本次参数执行语句，并把结果提取到变量。
        /// 参数里的 `db::bind(...)` / `db::bind_ident(...)` 只对本次执行有效，不会写回语句；
        /// 需要重试时再传一个 `db::retry_deadlock()`（默认不重试）。
        template <typename... Ex>
        net::awaitable<result>
        execute(Ex&&... ex)
        {
            std::vector<detail::param_arg> extra;
            std::vector<detail::identifier_arg> extra_idents;
            retry_policy retry_options;
            (detail::collect(extra, std::forward<Ex>(ex)), ...);
            (detail::collect(extra_idents, std::forward<Ex>(ex)), ...);
            (detail::collect_retry(retry_options, std::forward<Ex>(ex)), ...);
            auto res = co_await execute_with(std::move(extra), std::move(extra_idents), std::move(retry_options));
            detail::apply_extractors(res, std::forward<Ex>(ex)...);
            co_return res;
        }

        struct impl;
        explicit prepared_statement(session& sess, std::string sql);
        /// 用 \ref sql_fragment 的文本与参数创建语句（参数作为语句的默认值，reset() 保留）。
        prepared_statement(session& sess, sql_fragment const& q);
        /// 同上，接管片段的文本与参数（避免拷贝）。
        prepared_statement(session& sess, sql_fragment&& q);

      private:
        prepared_statement& bind_param(detail::param v);
        prepared_statement& bind_param(std::string_view name, detail::param v);
        prepared_statement& bind_ident_impl(std::string_view name, identifier_parts parts);
        net::awaitable<result> execute_with(std::vector<detail::param_arg> extra,
                                            std::vector<detail::identifier_arg> extra_idents,
                                            retry_policy policy);

        std::unique_ptr<impl> impl_;
    };

} // namespace httplib::db
