#pragma once
#include "httplib/forward.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <boost/asio/awaitable.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/strand.hpp>
#include <boost/intrusive/list.hpp>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

namespace httplib::server
{
    /** 时间轮参数；默认 10ms tick × 4096 槽，约 41s 一圈，覆盖默认 30s
     * 超时而不回绕。覆盖参数主要供单元测试缩小时间尺度。
     *
     * 定义在类外，避开 GCC 对嵌套类默认成员初始化器作为默认实参的限制。
     */
    struct timeout_scheduler_options
    {
        std::chrono::steady_clock::duration tick_duration { std::chrono::milliseconds(10) };
        std::size_t slot_count { 4096 };
        /// 仅供排程、取消、到期回调以及 start()/stop() 全部保证在同一个单线程
        /// 执行器上执行时开启（如每核单线程 worker），可省去分片锁；默认 false，
        /// 保持多线程执行器下的线程安全。开启时构造传入的执行器必须由单线程驱动，
        /// 且 entry 的排程、取消与析构也须在该线程进行；跨线程启停应使用
        /// async_start()/async_stop()。
        bool single_threaded { false };
        /// 分片数（2 的幂）；多线程执行器下用于分散锁争用，单线程每核 worker 用 1
        /// 即可省掉全部多余分片的时间轮 bucket、strand 与 tick timer。
        std::size_t shard_count { 16 };
    };

    /** 服务端连接超时用的分片哈希时间轮。
     *
     * 连接在阶段状态里内嵌一个 @ref entry。排程与取消都是 O(1) 的侵入式链表
     * 操作，不产生逐次 I/O 的堆分配。连接按 entry 地址散列到不同分片，每个
     * 分片有独立的锁和 tick 计时器，避免全局锁争用与单点到期风暴。
     *
     * 时间轮覆盖不设上限：超出单圈槽位的超时以 rounds 计数，在槽位每次转回
     * 时递减。到期时只在分片锁内摘除节点、锁定 owner 并复制回调信息，回调在
     * 锁外执行，因此回调里不会持有时间轮锁，owner 在回调期间保持存活。
     *
     * 分片按需唤醒：空闲分片不持有 tick 计时器，只在有节点排入时才开始逐
     * tick 推进，排空后自动停下，不产生空转唤醒。
     *
     * 同一 tick 内的重复排程在分片锁内只更新 token，避免链表摘插；适用于逐块
     * 读写反复刷新同一超时的场景。单线程执行器下可通过 @ref timeout_scheduler_options
     * 关闭分片锁。
     *
     * 精度：超时向上取整到 tick 粒度，实际触发时刻落在
     * [deadline, deadline + tick_duration) 区间；非正超时等价于下一 tick 到期。
     */
    class timeout_scheduler : public std::enable_shared_from_this<timeout_scheduler>
    {
      public:
        using clock = std::chrono::steady_clock;
        using duration = clock::duration;
        using time_point = clock::time_point;
        /// 时间轮参数别名，见 @ref timeout_scheduler_options。
        using options = timeout_scheduler_options;

        /** 可内嵌到连接对象中的时间轮节点。
         *
         * 析构时若仍在时间轮中会自动取消；因此持有 entry 的对象不得比
         * @ref timeout_scheduler 活得更久（连接持有的 server_impl 拥有调度器）。
         */
        class entry
        {
          public:
            /// 到期回调：owner 为 bind() 传入的 weak_ptr 在到期时锁定得到的对象。
            using callback = void (*)(void* owner, std::uint64_t token);

            explicit entry(timeout_scheduler& scheduler) noexcept : scheduler_(&scheduler) {}
            ~entry();

            entry(entry const&) = delete;
            entry& operator=(entry const&) = delete;
            entry(entry&&) = delete;
            entry& operator=(entry&&) = delete;

            /// 绑定到期回调与对象生命周期；必须在首次 schedule() 前设置。
            void
            bind(std::weak_ptr<void> owner, callback cb) noexcept
            {
                owner_ = std::move(owner);
                callback_ = cb;
            }

            /// 把节点排到 deadline 到期；重复调用会先摘除旧排程。
            void schedule(time_point deadline, std::uint64_t token);
            /// 把节点排到 delay 之后到期；同 tick 内重复排程仅更新 token。
            void schedule_after(duration delay, std::uint64_t token);
            /// 取消节点排程；未排程时为空操作。
            void cancel() noexcept;

          private:
            friend class timeout_scheduler;
            using hook_t
                = boost::intrusive::list_member_hook<boost::intrusive::link_mode<boost::intrusive::auto_unlink>>;

            hook_t hook_;
            using bucket_t = boost::intrusive::list<entry,
                                                    boost::intrusive::member_hook<entry, hook_t, &entry::hook_>,
                                                    boost::intrusive::constant_time_size<false>>;
            timeout_scheduler* scheduler_;
            std::weak_ptr<void> owner_;
            callback callback_ = nullptr;
            /// 当前排程的绝对到期 tick，0 表示未排程；与 token_ 一起由分片锁保护，
            /// 供 schedule_after 在锁内完成同 tick 合并。
            std::atomic<std::uint64_t> expire_tick_ { 0 };
            std::atomic<std::uint64_t> token_ { 0 };
            std::uint32_t rounds_ = 0;
        };

        explicit timeout_scheduler(net::any_io_executor ex, options opt = {});
        ~timeout_scheduler();

        timeout_scheduler(timeout_scheduler const&) = delete;
        timeout_scheduler& operator=(timeout_scheduler const&) = delete;

        /// 启动调度器；与 stop() 配对，可在服务端 run 周期内重复调用。
        /// single_threaded 模式下必须在该调度器所属的单线程执行器线程上调用。
        void start();
        /// 停止调度器并清空所有排程；挂起的 tick 在分片 strand 上取消后自然退出。
        /// single_threaded 模式下同样必须在该调度器所属的单线程执行器线程上调用。
        void stop();
        /// 异步启动调度器；single_threaded 模式下会投递到调度器所属执行器线程
        /// 执行并等待完成，可从任意执行器协程调用。
        net::awaitable<void> async_start();
        /// 异步停止调度器；语义与 stop() 相同，single_threaded 模式下会投递到
        /// 调度器所属执行器线程执行并等待完成。
        net::awaitable<void> async_stop();

      private:
        struct expired_callback
        {
            std::shared_ptr<void> owner;
            entry::callback callback;
            std::uint64_t token;

            void
            invoke() const
            {
                callback(owner.get(), token);
            }
        };

        /// 单线程模式下不执行任何加锁操作，多线程模式下退化为普通互斥锁。
        struct shard_mutex
        {
            explicit shard_mutex(bool enabled) noexcept : enabled_(enabled) {}

            void
            lock()
            {
                if (enabled_)
                {
                    mutex_.lock();
                }
            }

            void
            unlock()
            {
                if (enabled_)
                {
                    mutex_.unlock();
                }
            }

            bool enabled_ = true;
            std::mutex mutex_;
        };

        struct shard
        {
            shard(net::any_io_executor const& strand_ex, std::size_t slots, bool single_threaded)
                : strand(strand_ex)
                , timer(strand)
                , mutex(!single_threaded)
                , buckets(std::make_unique<entry::bucket_t[]>(slots))
            {
            }

            // single_threaded 时直接是所属 io_context 的执行器，不另建 strand。
            net::any_io_executor strand;
            net::steady_timer timer;
            mutable shard_mutex mutex;
            std::unique_ptr<entry::bucket_t[]> buckets;
            /// 排在本分片 bucket 中的节点数，用于按需唤醒与空闲停机；由 mutex 保护。
            std::size_t pending = 0;
            /// 最后一个已处理的 tick 序号（epoch 起算的 tick 数）；由 mutex 保护。
            std::uint64_t now_tick = 0;
            /// 当前是否有挂起的 async_wait；只在分片 strand 上访问。
            bool wait_pending = false;
            /// tick 到期回调的临时收集缓冲；只在分片 strand 上访问，不持锁调用。
            std::vector<expired_callback> expired;
        };

        void schedule(entry& e, time_point deadline, std::uint64_t token);
        void schedule_after(entry& e, duration delay, std::uint64_t token);
        void cancel(entry& e) noexcept;

        std::uint64_t floor_tick(time_point tp) const noexcept;
        std::uint64_t ceil_tick(time_point tp) const noexcept;
        time_point tick_time(std::uint64_t tick) const noexcept;
        std::size_t shard_for(entry const& e) const noexcept;

        /// 在分片 strand 上为分片挂起下一 tick 的计时器；分片空闲时不挂。
        void arm(std::size_t index);
        /// 在分片 strand 上处理到期 bucket 并调用回调，随后按需补挂下一 tick。
        void on_tick(std::size_t index, boost::system::error_code const& ec, std::uint64_t generation);

        /// 调度器是否已启动且未在停止。
        bool
        running() const noexcept
        {
            return started_.load(std::memory_order_acquire) && !stopping_.load(std::memory_order_acquire);
        }

        net::any_io_executor executor_;
        options opt_;
        clock::time_point epoch_;
        std::vector<std::unique_ptr<shard>> shards_;
        std::atomic<std::uint64_t> generation_ { 0 };
        std::atomic<bool> stopping_ { true };
        std::atomic<bool> started_ { false };
    };

    inline void
    timeout_scheduler::entry::schedule(time_point deadline, std::uint64_t token)
    {
        scheduler_->schedule(*this, deadline, token);
    }

    inline void
    timeout_scheduler::entry::schedule_after(duration delay, std::uint64_t token)
    {
        scheduler_->schedule_after(*this, delay, token);
    }

    inline void
    timeout_scheduler::entry::cancel() noexcept
    {
        scheduler_->cancel(*this);
    }

    // 排程/取消是每请求热路径：定义留在头文件里，让调用方 TU 能内联掉
    // 跨 TU 调用、分片散列与（单线程模式下的）空锁分支。
    inline void
    timeout_scheduler::schedule(entry& e, time_point deadline, std::uint64_t token)
    {
        schedule_after(e, deadline - clock::now(), token);
    }

    inline void
    timeout_scheduler::schedule_after(entry& e, duration delay, std::uint64_t token)
    {
        auto const deadline = clock::now() + delay;
        auto const want_tick = ceil_tick(deadline);
        auto const index = shard_for(e);
        auto& s = *shards_[index];

        bool wake = false;
        {
            std::lock_guard lock(s.mutex);
            // 同一 tick 内重复排程且节点仍在轮中：只更新 token，省掉摘插链表。
            // 必须在分片锁内完成：on_tick 摘除节点时也在同一把锁下读 token，
            // 若无锁先写 token、再发现 expire_tick_ 已被清零并退回重排，旧 tick
            // 的到期回调会带着新 token 触发，误杀刚刚刷新过超时的连接。
            if (want_tick != 0 && e.hook_.is_linked() && e.expire_tick_.load(std::memory_order_relaxed) == want_tick)
            {
                e.token_.store(token, std::memory_order_relaxed);
                return;
            }
            if (e.hook_.is_linked())
            {
                e.hook_.unlink();
            }
            else
            {
                ++s.pending;
                wake = (s.pending == 1);
            }
            // 至少排到下一个待处理 tick，避免 deadline 落在已处理 tick 后错过一圈。
            auto const target_tick = std::max(want_tick, s.now_tick + 1);
            auto const delta = target_tick - s.now_tick;

            e.token_.store(token, std::memory_order_relaxed);
            e.expire_tick_.store(target_tick, std::memory_order_relaxed);
            e.rounds_ = static_cast<std::uint32_t>((delta - 1) / opt_.slot_count);
            // 与 timeout_scheduler.cpp 的 slot_index 一致；slot_count 构造时已校验为 2 的幂。
            s.buckets[static_cast<std::size_t>(target_tick & (opt_.slot_count - 1))].push_back(e);
        }

        // 分片由空闲变为有排程时按需唤醒；已在运行的 tick 会自然扫到新节点。
        if (wake && running())
        {
            if (opt_.single_threaded)
            {
                // single_threaded 模式下排程本身就在调度器所属线程上执行，
                // 直接挂载计时器，避免 net::post 的多余分配与投递。
                arm(index);
            }
            else if (auto self = weak_from_this().lock())
            {
                net::post(s.strand, [self, index]() { self->arm(index); });
            }
        }
    }

    inline void
    timeout_scheduler::cancel(entry& e) noexcept
    {
        auto& s = *shards_[shard_for(e)];
        std::lock_guard lock(s.mutex);
        if (e.hook_.is_linked())
        {
            e.expire_tick_.store(0, std::memory_order_relaxed);
            e.hook_.unlink();
            --s.pending;
        }
    }

    inline std::uint64_t
    timeout_scheduler::floor_tick(time_point tp) const noexcept
    {
        if (tp <= epoch_)
        {
            return 0;
        }
        return static_cast<std::uint64_t>((tp - epoch_) / opt_.tick_duration);
    }

    inline std::uint64_t
    timeout_scheduler::ceil_tick(time_point tp) const noexcept
    {
        if (tp <= epoch_)
        {
            return 0;
        }
        auto const elapsed = tp - epoch_;
        auto ticks = elapsed / opt_.tick_duration;
        if (ticks * opt_.tick_duration < elapsed)
        {
            ++ticks;
        }
        return static_cast<std::uint64_t>(ticks);
    }

    inline timeout_scheduler::time_point
    timeout_scheduler::tick_time(std::uint64_t tick) const noexcept
    {
        return epoch_ + opt_.tick_duration * tick;
    }

    inline std::size_t
    timeout_scheduler::shard_for(entry const& e) const noexcept
    {
        auto x = reinterpret_cast<std::uintptr_t>(&e);
        x ^= x >> 16;
        x *= 0x7feb352dU;
        x ^= x >> 15;
        return static_cast<std::size_t>(x) & (shards_.size() - 1);
    }
} // namespace httplib::server
