#pragma once
#include <atomic>
#include <deque>
#include <mutex>
#include <type_traits>
#include <utility>

namespace httplib::detail
{
    /**
     * @brief 低频更新的不可变快照槽：读侧无锁，写侧整体发布并保留旧快照。
     *
     * 与 RCU / Envoy 的只读快照发布模式一致：update() 在互斥锁下复制当前快照、
     * 应用修改后把新快照追加到 deque 并原子发布裸指针；读侧只做一次 acquire 读取，
     * 不触碰引用计数。deque 在尾部插入不失效元素引用，旧快照保留到槽位析构，
     * 因此并发读者可以安全地继续使用已拿到的快照，无需 hazard pointer 或回收线程。
     *
     * 契约：
     * - T 必须可拷贝构造，供 update() 在旧快照基础上构造新版本；
     * - 只适合低频写（配置替换等）；旧快照不会释放，高频 update() 会持续增长内存；
     * - 槽位析构时必须保证没有并发 load() 读者，返回的指针不得缓存到槽位生命周期之外。
     */
    template <typename T>
    class snapshot_store
    {
        static_assert(std::is_copy_constructible_v<T>, "snapshot_store<T> requires copy-constructible T");

      public:
        explicit snapshot_store(T initial) : snapshots_(1, std::move(initial))
        {
            current_.store(&snapshots_.back(), std::memory_order_release);
        }

        snapshot_store(snapshot_store const&) = delete;
        snapshot_store& operator=(snapshot_store const&) = delete;

        /// 热路径：借用当前快照；不得缓存到槽位生命周期之外，也不得修改所指对象。
        T const*
        load() const noexcept
        {
            return current_.load(std::memory_order_acquire);
        }

        /// 写侧：复制当前快照、应用修改后发布新快照。
        template <typename Fn>
        void
        update(Fn&& mutate)
        {
            std::lock_guard<std::mutex> lock(mutex_);
            T next = snapshots_.back();
            std::forward<Fn>(mutate)(next);
            snapshots_.push_back(std::move(next));
            current_.store(&snapshots_.back(), std::memory_order_release);
        }

      private:
        mutable std::mutex mutex_;
        std::deque<T> snapshots_;
        std::atomic<T const*> current_ { nullptr };
    };
} // namespace httplib::detail
