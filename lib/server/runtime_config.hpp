#pragma once
#include "httplib/http/form_data.hpp"
#include "httplib/server/server.hpp"
#include <atomic>
#include <deque>
#include <memory>
#include <mutex>
#include <spdlog/spdlog.h>
#include <utility>

namespace httplib::server
{
    /**
     * @brief 服务端运行期可替换配置的不可变快照。
     *
     * 标量配置（超时、header/body 限制）直接使用原子量；本结构只收拢需要整体
     * 发布的指针/函数/结构体配置。一个请求开始时取一次快照指针，整个请求内
     * 看到的是同一份一致配置。
     */
    struct runtime_config
    {
        std::shared_ptr<spdlog::logger> logger;
        http_server::compress_predicate compress;
        httplib::form_data::param form_data;
    };

    /**
     * @brief 运行期配置槽：读侧无锁，写侧整体发布并保留旧快照。
     *
     * 与 RCU / Envoy 的只读快照发布模式一致：setter 在互斥锁下复制当前配置、
     * 修改后把新快照追加到 deque 并原子发布裸指针；读侧只做一次 acquire 读取，
     * 不触碰引用计数。deque 在尾部插入不失效元素引用，旧快照保留到槽位析构，
     * 因此并发请求可以安全地继续使用自己拿到的快照，无需 hazard pointer 或
     * 回收线程（配置替换是极低频操作）。
     */
    class runtime_config_store
    {
      public:
        explicit runtime_config_store(runtime_config initial) : snapshots_(1, std::move(initial))
        {
            current_.store(&snapshots_.back(), std::memory_order_release);
        }

        runtime_config_store(runtime_config_store const&) = delete;
        runtime_config_store& operator=(runtime_config_store const&) = delete;

        /// 热路径：借用当前快照；不得缓存到槽位生命周期之外，也不得修改所指对象。
        runtime_config const*
        load() const noexcept
        {
            return current_.load(std::memory_order_acquire);
        }

        /// 写侧：复制当前配置、应用修改后发布新快照。
        template <typename Fn>
        void
        update(Fn&& mutate)
        {
            std::lock_guard<std::mutex> lock(mutex_);
            auto next = snapshots_.back();
            std::forward<Fn>(mutate)(next);
            snapshots_.push_back(std::move(next));
            current_.store(&snapshots_.back(), std::memory_order_release);
        }

      private:
        mutable std::mutex mutex_;
        std::deque<runtime_config> snapshots_;
        std::atomic<runtime_config const*> current_ { nullptr };
    };
} // namespace httplib::server
