#pragma once
#include "httplib/forward.hpp"
#include <atomic>
#include <boost/asio/awaitable.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/intrusive/list.hpp>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

namespace httplib::server
{
    /**
     * @brief 服务端连接超时用的时间轮参数。
     *
     * 默认 10ms tick × 1024 槽，约 10.24s 一圈；默认 30s 超时跨约 3 圈，
     * 由 rounds 计数处理。覆盖参数主要供单元测试缩小时间尺度。
     *
     * @par 约束
     * - `tick_duration > duration::zero()`；
     * - `slot_count` 为 2 的幂且不小于 2；
     * - `shard_count` 为 2 的幂且不小于 1。
     *
     * 不满足约束时 @ref timeout_scheduler 的构造函数抛出 `std::invalid_argument`。
     */
    struct timeout_scheduler_options
    {
        /// 单个 tick 的时长，必须为正。
        std::chrono::steady_clock::duration tick_duration { std::chrono::milliseconds(10) };
        /// 每圈槽位数，必须为 2 的幂且不小于 2。
        std::size_t slot_count { 1024 };
        /**
         * @brief 关闭分片锁（仅单线程执行器可用）。
         *
         * 仅供排程、取消、到期回调以及 start()/stop() 全部保证在同一个单线程
         * 执行器上执行时开启（如每核单线程 worker），可省去分片锁；默认 false，
         * 保持多线程执行器下的线程安全。开启时构造传入的执行器必须由单线程驱动，
         * 且 entry 的排程、取消与析构也须在该线程进行；跨线程启停应使用
         * @ref async_start "async_start()" / @ref async_stop "async_stop()"。
         */
        bool single_threaded { false };
        /**
         * @brief 分片数，必须为 2 的幂。
         *
         * 多线程执行器下用于分散锁争用；单线程每核 worker 用 1
         * 即可省掉全部多余分片的时间轮 bucket、strand 与 tick timer。
         */
        std::size_t shard_count { 16 };
    };

    /**
     * @brief 服务端连接超时用的分片哈希时间轮。
     *
     * 连接在阶段状态里内嵌一个 @ref entry。排程与取消都是 O(1) 的侵入式链表
     * 操作，不产生逐次 I/O 的堆分配。多线程执行器下连接按 entry 地址散列到不同
     * 分片，每个分片有独立的锁和 tick 计时器，避免全局锁争用与单点到期风暴；
     * 每核单线程 worker 下使用单分片且关闭分片锁。
     *
     * 超出单圈槽位的超时以 rounds 计数（uint32_t，约 497 天一圈），在槽位每次
     * 转回时递减。到期时只在分片锁内摘除节点、锁定 owner 并复制回调信息，回调在
     * 锁外执行，因此回调里不会持有时间轮锁，owner 在回调期间保持存活。
     *
     * 分片按需唤醒：空闲分片不持有 tick 计时器，只在有节点排入时才开始逐
     * tick 推进，排空后自动停下，不产生空转唤醒。
     *
     * 分片的 now_tick 始终对齐真实时间：start() 把所有分片对齐到当前 tick，
     * 并把已过期节点挪到下一 tick、未过期节点按新的 now_tick 重算 rounds；
     * on_tick() 因此不需要为停机期间补 tick。
     *
     * 同一 tick 内的重复排程在分片锁内只更新 token，避免链表摘插；适用于逐块
     * 读写反复刷新同一超时的场景。单线程执行器下可通过 @ref timeout_scheduler_options
     * 关闭分片锁。
     *
     * @par 精度
     * 超时向上取整到 tick 粒度，实际触发时刻落在
     * `[deadline, deadline + tick_duration)` 区间；非正超时等价于下一 tick 到期。
     *
     * @pre 必须由 `std::shared_ptr` 管理：tick 回调与按需唤醒都通过
     * `weak_from_this()` 保活。
     */
    class timeout_scheduler : public std::enable_shared_from_this<timeout_scheduler>
    {
      public:
        /// 计时器使用的单调时钟。
        using clock = std::chrono::steady_clock;
        /// 与 @ref clock 配套的时间间隔类型。
        using duration = clock::duration;
        /// 与 @ref clock 配套的时间点类型。
        using time_point = clock::time_point;
        /// 时间轮参数别名，见 @ref timeout_scheduler_options。
        using options = timeout_scheduler_options;

        /**
         * @brief 可内嵌到连接对象中的时间轮节点。
         *
         * 析构时若仍在时间轮中会自动取消；因此持有 entry 的对象不得比
         * @ref timeout_scheduler 活得更久（连接持有的 server_impl 拥有调度器）。
         */
        class entry
        {
          public:
            /**
             * @brief 到期回调签名。
             *
             * @param owner bind() 传入的弱引用在到期时锁定得到的对象；已失效则不调用。
             * @param token 最后一次排程时传入的标识。
             */
            using callback = void (*)(void* owner, std::uint64_t token);

            /**
             * @brief 构造并绑定到指定调度器。
             *
             * @param scheduler 所属的调度器，必须比本节点活得久。
             */
            explicit entry(timeout_scheduler& scheduler) noexcept;
            /// 析构时自动取消尚未触发的排程。
            ~entry();

            entry(entry const&) = delete;
            entry& operator=(entry const&) = delete;
            entry(entry&&) = delete;
            entry& operator=(entry&&) = delete;

            /**
             * @brief 绑定到期回调与对象生命周期；必须在首次排程前设置。
             *
             * @param owner 到期时锁定的对象弱引用。
             * @param cb 到期回调函数指针。
             */
            void bind(std::weak_ptr<void> owner, callback cb) noexcept;

            /**
             * @brief 把节点排到 deadline 到期；重复调用会先摘除旧排程。
             *
             * @param deadline 绝对到期时刻；不晚于当前时刻时按下一 tick 到期。
             * @param token 透传给到期回调的标识，同 tick 内重复排程以最后一次为准。
             */
            void schedule(time_point deadline, std::uint64_t token);
            /**
             * @brief 把节点排到 delay 之后到期；同 tick 内重复排程仅更新 token。
             *
             * @param delay 相对当前时刻的延迟；非正延迟等价于下一 tick 到期。
             * @param token 透传给到期回调的标识。
             */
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
            /// 当前排程的绝对到期 tick；只在节点已入轮（hook_.is_linked()）时有意义，
            /// 由分片锁保护，供 schedule_after 在锁内完成同 tick 合并。
            std::uint64_t expire_tick_ = 0;
            std::uint64_t token_ = 0;
            std::uint32_t rounds_ = 0;
        };

        /**
         * @brief 构造时间轮。
         *
         * @param ex 驱动 tick 计时器的执行器；single_threaded 模式下必须为单线程执行器。
         * @param opt 时间轮参数，见 @ref timeout_scheduler_options。
         *
         * @throws std::invalid_argument opt 不满足参数约束时。
         */
        explicit timeout_scheduler(net::any_io_executor ex, options opt = {});
        /// 析构时停止调度器；挂起的 tick 随分片析构自动取消。
        ~timeout_scheduler();

        timeout_scheduler(timeout_scheduler const&) = delete;
        timeout_scheduler& operator=(timeout_scheduler const&) = delete;

        /**
         * @brief 启动调度器；与 stop() 配对，可在服务端 run 周期内重复调用。
         *
         * @pre single_threaded 模式下必须在该调度器所属的单线程执行器线程上调用。
         */
        void start();
        /**
         * @brief 停止调度器并清空所有排程；挂起的 tick 在分片执行器上取消后自然退出。
         *
         * @pre single_threaded 模式下必须在该调度器所属的单线程执行器线程上调用。
         */
        void stop();
        /**
         * @brief 异步启动调度器。
         *
         * single_threaded 模式下会投递到调度器所属执行器线程执行并等待完成，
         * 可从任意执行器协程调用。
         */
        net::awaitable<void> async_start();
        /**
         * @brief 异步停止调度器。
         *
         * 语义与 stop() 相同；single_threaded 模式下会投递到调度器所属执行器线程
         * 执行并等待完成，可从任意执行器协程调用。
         */
        net::awaitable<void> async_stop();

      private:
        /// 在分片锁外待调用的到期回调信息（已锁定 owner）。
        struct expired_callback
        {
            std::shared_ptr<void> owner;
            entry::callback callback;
            std::uint64_t token;

            void invoke() const;
        };

        /// 单线程模式下不执行任何加锁操作，多线程模式下退化为普通互斥锁。
        struct shard_mutex
        {
            explicit shard_mutex(bool enabled) noexcept;
            void lock();
            void unlock();

            bool enabled_ = true;
            std::mutex mutex_;
        };

        /// 单个分片的轮盘、锁与 tick 计时器状态。
        struct shard
        {
            shard(net::any_io_executor const& shard_ex, std::size_t slots, bool single_threaded);

            // single_threaded 时直接是所属 io_context 的执行器，不另建 strand。
            net::any_io_executor executor;
            net::steady_timer timer;
            shard_mutex mutex;
            std::unique_ptr<entry::bucket_t[]> buckets;
            /// 排在本分片 bucket 中的节点数，用于按需唤醒与空闲停机；由 mutex 保护。
            std::size_t pending = 0;
            /// 最后一个已处理的 tick 序号（epoch 起算的 tick 数）；由 mutex 保护。
            std::uint64_t now_tick = 0;
            /// 当前是否有挂起的 async_wait；只在分片执行器上访问。
            bool wait_pending = false;
            /// tick 到期回调的临时收集缓冲；只在分片执行器上访问，不持锁调用。
            std::vector<expired_callback> expired;
        };

        void schedule(entry& e, time_point deadline, std::uint64_t token);
        void schedule_after(entry& e, duration delay, std::uint64_t token);
        /// 两条排程入口的汇合点；want_tick 早于当前 tick 时按下一 tick 到期。
        void schedule_tick(entry& e, std::uint64_t want_tick, std::uint64_t token);
        void cancel(entry& e) noexcept;

        std::uint64_t floor_tick(time_point tp) const noexcept;
        std::uint64_t ceil_tick(time_point tp) const noexcept;
        time_point tick_time(std::uint64_t tick) const noexcept;
        std::size_t shard_for(entry const& e) const noexcept;

        static std::size_t slot_index(std::uint64_t tick, std::size_t slot_count) noexcept;

        /// 把 arm(index) 投递到分片执行器；调度器已析构时为空操作。
        void post_arm(std::size_t index);

        /// 把生命周期方法投递到所属单线程执行器执行；多线程模式下直接调用。
        net::awaitable<void> run_on_owner_executor(void (timeout_scheduler::*fn)());

        /// 在分片执行器上为分片挂起下一 tick 的计时器；分片空闲时不挂。
        void arm(std::size_t index);
        /// 在分片执行器上处理到期 bucket 并调用回调，随后按需补挂下一 tick。
        void on_tick(std::size_t index, boost::system::error_code const& ec);

        /// 生命周期：stopped → starting（仅 start() 重排期间，对排程不可见为运行中）
        /// → running；stop() 直接回到 stopped。
        enum class lifecycle
        {
            stopped,
            starting,
            running,
        };

        /// 调度器是否已启动且未在停止。
        bool running() const noexcept;

        net::any_io_executor executor_;
        options opt_;
        clock::time_point epoch_;
        std::vector<std::unique_ptr<shard>> shards_;
        std::atomic<lifecycle> state_ { lifecycle::stopped };
    };

    /**
     * @brief 为一次 I/O 阶段挂上时间轮超时的 RAII 守卫。
     *
     * 构造时把超时排到 @p entry 上并把 @p token_slot 递增后作为本次排程的 token；
     * 析构时取消排程并再次递增 token，使已经投递但尚未处理的旧回调因 token 不匹配
     * 被忽略。协议前端（@ref protocol_detector 的探测/握手读超时、@ref http1_session
     * 的写超时）共用同一语义，因此单独提取而非各自内嵌。
     *
     * @par 并发
     * 仅在连接所属核线程上构造与析构；entry 的排程、取消必须与连接同一执行器模型
     * （见 @ref timeout_scheduler_options::single_threaded）。
     *
     * @warning 守卫必须比被保护的异步操作短命（作用域内），且 entry 必须比本对象
     * 活得久。
     */
    class timeout_scope
    {
      public:
        /**
         * @brief 排程一次超时。
         *
         * @param entry 连接阶段内嵌的时间轮节点。
         * @param token_slot 连接维护的 token 计数，构造与析构都会递增。
         * @param timeout 本次 I/O 阶段的超时；非正超时等价于下一 tick 到期。
         */
        timeout_scope(timeout_scheduler::entry& entry,
                      std::uint64_t& token_slot,
                      std::chrono::steady_clock::duration timeout)
            : entry_(entry)
            , token_slot_(token_slot)
        {
            entry_.schedule_after(timeout, ++token_slot_);
        }

        timeout_scope(timeout_scope const&) = delete;
        timeout_scope& operator=(timeout_scope const&) = delete;

        /// 取消超时并作废本次 token，迟到回调不再生效。
        ~timeout_scope() noexcept
        {
            entry_.cancel();
            ++token_slot_;
        }

      private:
        timeout_scheduler::entry& entry_;
        std::uint64_t& token_slot_;
    };
} // namespace httplib::server
