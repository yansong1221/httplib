#pragma once
/// \file
/// \brief session 的实现体：后端句柄、prepared statement 缓存、活跃度与事务标志。
/// \details
/// 单列成头是因为「渲染/执行」与「重试驱动」分两个 TU 实现（session.cpp / session_retry.cpp），
/// 两边都要访问这同一份状态。成员全部在类内定义，不会产生额外的链接符号。

#include "db/dialect/backend.hpp"
#include "httplib/db/runtime/session.hpp"
#include "httplib/forward.hpp"
#include "httplib/util/string_hash.hpp"
#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/co_spawn.hpp>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <list>
#include <memory>
#include <string>
#include <string_view>

namespace httplib::db
{
    struct session::impl : public std::enable_shared_from_this<impl>
    {
        net::any_io_executor ex_;
        std::unique_ptr<detail::backend> backend;
        bool in_transaction = false;
        bool live = true;
        session::query_logger query_logger;

        /// prepared statement 统一缓存（LRU；capacity 0 表示不缓存）。
        struct cached_statement
        {
            detail::statement_handle handle;
            std::list<std::string>::iterator lru_it;
        };
        util::string_map<cached_statement> stmt_cache;
        std::list<std::string> stmt_lru;
        size_t stmt_cache_capacity = 64;

        std::chrono::steady_clock::time_point last_active = std::chrono::steady_clock::now();
        std::chrono::steady_clock::time_point last_ping;

        void
        touch()
        {
            last_active = std::chrono::steady_clock::now();
        }

        /// 后端失效时标记会话死亡；返回后端是否已失效。
        bool
        mark_dead_if_needed()
        {
            if (backend->alive())
            {
                return false;
            }
            live = false;
            return true;
        }

        /// 释放所有缓存语句并清空缓存（连接失效 / 重连 / 析构路径复用）。
        net::awaitable<void>
        clear_stmt_cache()
        {
            for (auto& [key, cs] : stmt_cache)
            {
                co_await backend->close_statement(cs.handle);
            }
            stmt_cache.clear();
            stmt_lru.clear();
            co_return;
        }

        /// 析构/归还路径：把自身交给后台协程，异步 close 所有缓存语句后自毁。
        void
        close_statements_async()
        {
            if (stmt_cache.empty())
            {
                return;
            }
            net::co_spawn(
                ex_,
                [self = shared_from_this()]() -> net::awaitable<void> { co_await self->clear_stmt_cache(); },
                [](std::exception_ptr) {});
        }

        /// 取缓存语句；未命中则 prepare 并按 LRU 逐出后插入。
        net::awaitable<detail::statement_handle>
        acquire_cached(std::string_view sql)
        {
            if (auto it = stmt_cache.find(sql); it != stmt_cache.end())
            {
                stmt_lru.splice(stmt_lru.begin(), stmt_lru, it->second.lru_it);
                co_return it->second.handle;
            }

            auto h = co_await backend->prepare(sql);
            while (stmt_cache.size() >= stmt_cache_capacity)
            {
                auto evict_key = std::move(stmt_lru.back());
                stmt_lru.pop_back();
                auto evict_it = stmt_cache.find(evict_key);
                if (evict_it == stmt_cache.end())
                {
                    break;
                }
                co_await backend->close_statement(evict_it->second.handle);
                stmt_cache.erase(evict_it);
            }
            stmt_lru.emplace_front(sql);
            stmt_cache.emplace(sql, cached_statement { h, stmt_lru.begin() });
            co_return h;
        }

        /// 记录一次查询日志（query_logger 为空时跳过）。
        void
        log_query(std::string_view sql,
                  std::chrono::steady_clock::duration duration,
                  size_t row_count,
                  uint64_t affected_rows,
                  bool is_parameterized) const
        {
            if (!query_logger)
            {
                return;
            }
            query_log_entry entry;
            entry.sql = std::string(sql);
            entry.duration = duration;
            entry.row_count = row_count;
            entry.affected_rows = affected_rows;
            entry.is_parameterized = is_parameterized;
            query_logger(entry);
        }
    };

} // namespace httplib::db
