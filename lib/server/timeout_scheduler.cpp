#include "timeout_scheduler.hpp"
#include <algorithm>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <stdexcept>

namespace httplib::server
{
    namespace
    {
        std::size_t
        slot_index(std::uint64_t tick, std::size_t slot_count) noexcept
        {
            return static_cast<std::size_t>(tick & (slot_count - 1));
        }
    } // namespace

    timeout_scheduler::entry::~entry()
    {
        scheduler_->cancel(*this);
    }

    timeout_scheduler::timeout_scheduler(net::any_io_executor ex, options opt)
        : executor_(std::move(ex))
        , opt_(opt)
        , epoch_(clock::now())
    {
        if (opt_.tick_duration <= duration::zero())
        {
            throw std::invalid_argument("timeout_scheduler: tick_duration must be positive");
        }
        if (opt_.slot_count < 2 || (opt_.slot_count & (opt_.slot_count - 1)) != 0)
        {
            throw std::invalid_argument("timeout_scheduler: slot_count must be a power of two >= 2");
        }
        for (auto& shard_ptr : shards_)
        {
            shard_ptr = std::make_unique<shard>(executor_, opt_.slot_count, opt_.single_threaded);
        }
    }

    timeout_scheduler::~timeout_scheduler()
    {
        stop();
    }

    void
    timeout_scheduler::start()
    {
        if (started_.exchange(true, std::memory_order_acq_rel))
        {
            return;
        }
        stopping_.store(false, std::memory_order_release);

        generation_.fetch_add(1, std::memory_order_acq_rel);
        auto const now_tick = floor_tick(clock::now());
        auto self = weak_from_this().lock();
        for (std::size_t index = 0; index < shard_count; ++index)
        {
            auto& s = *shards_[index];
            {
                std::lock_guard lock(s.mutex);
                // 空闲分片直接对齐到当前 tick；已有排程（stop() 后、start() 前入队）
                // 保留原 now_tick，让 on_tick 逐 tick 快进处理，避免跳过目标槽位。
                if (s.pending == 0)
                {
                    s.now_tick = now_tick;
                }
            }
            if (self)
            {
                net::post(s.strand, [self, index]() { self->arm(index); });
            }
        }
    }

    void
    timeout_scheduler::stop()
    {
        stopping_.store(true, std::memory_order_release);
        generation_.fetch_add(1, std::memory_order_acq_rel);
        started_.store(false, std::memory_order_release);

        // 析构期间 weak_from_this() 已失效：挂起的 tick 会随 shard 析构自动取消，
        // 无需也不能再投递到 strand。
        auto self = weak_from_this().lock();
        for (std::size_t index = 0; index < shard_count; ++index)
        {
            auto& s = *shards_[index];
            {
                std::lock_guard lock(s.mutex);
                for (std::size_t slot = 0; slot < opt_.slot_count; ++slot)
                {
                    for (entry& e : s.buckets[slot])
                    {
                        e.expire_tick_.store(0, std::memory_order_relaxed);
                    }
                    s.buckets[slot].clear();
                }
                s.pending = 0;
            }
            if (self)
            {
                // timer 不是线程安全的，取消必须回到分片 strand；挂起的 tick 以
                // operation_aborted 完成，on_tick 看到 stopping_ 后不会再 arm。
                net::post(s.strand, [self, index]() { self->shards_[index]->timer.cancel(); });
            }
        }
    }

    net::awaitable<void>
    timeout_scheduler::async_start()
    {
        if (!opt_.single_threaded)
        {
            start();
            co_return;
        }

        // single_threaded 模式下分片无锁，start() 的分片状态变更必须在所属单线程
        // 执行器上执行，避免与其他线程上的排程/到期回调并发访问 buckets/pending。
        auto self = shared_from_this();
        co_await net::co_spawn(
            executor_,
            [self]() -> net::awaitable<void>
            {
                self->start();
                co_return;
            },
            net::use_awaitable);
    }

    net::awaitable<void>
    timeout_scheduler::async_stop()
    {
        if (!opt_.single_threaded)
        {
            stop();
            co_return;
        }

        auto self = shared_from_this();
        co_await net::co_spawn(
            executor_,
            [self]() -> net::awaitable<void>
            {
                self->stop();
                co_return;
            },
            net::use_awaitable);
    }

    void
    timeout_scheduler::schedule(entry& e, time_point deadline, std::uint64_t token)
    {
        schedule_after(e, deadline - clock::now(), token);
    }

    void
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
            if (want_tick != 0 && e.hook_.is_linked()
                && e.expire_tick_.load(std::memory_order_relaxed) == want_tick)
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
            s.buckets[slot_index(target_tick, opt_.slot_count)].push_back(e);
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

    void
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

    std::uint64_t
    timeout_scheduler::floor_tick(time_point tp) const noexcept
    {
        if (tp <= epoch_)
        {
            return 0;
        }
        return static_cast<std::uint64_t>((tp - epoch_) / opt_.tick_duration);
    }

    std::uint64_t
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

    timeout_scheduler::time_point
    timeout_scheduler::tick_time(std::uint64_t tick) const noexcept
    {
        return epoch_ + opt_.tick_duration * tick;
    }

    std::size_t
    timeout_scheduler::shard_for(entry const& e) const noexcept
    {
        auto x = reinterpret_cast<std::uintptr_t>(&e);
        x ^= x >> 16;
        x *= 0x7feb352dU;
        x ^= x >> 15;
        return static_cast<std::size_t>(x) & (shard_count - 1);
    }

    void
    timeout_scheduler::arm(std::size_t index)
    {
        auto& s = *shards_[index];
        if (s.wait_pending || !running())
        {
            return;
        }
        auto const generation = generation_.load(std::memory_order_acquire);

        std::uint64_t next_tick = 0;
        {
            std::lock_guard lock(s.mutex);
            if (s.pending == 0)
            {
                return;
            }
            next_tick = s.now_tick + 1;
        }

        s.timer.expires_at(tick_time(next_tick));
        s.wait_pending = true;
        auto weak = weak_from_this();
        s.timer.async_wait(
            [weak, index, generation](boost::system::error_code const& ec)
            {
                if (auto self = weak.lock())
                {
                    self->on_tick(index, ec, generation);
                }
            });
    }

    void
    timeout_scheduler::on_tick(std::size_t index, boost::system::error_code const& ec, std::uint64_t generation)
    {
        auto& s = *shards_[index];
        s.wait_pending = false;

        auto const current = generation_.load(std::memory_order_acquire);
        if (!ec && generation == current && running())
        {
            auto const target_tick = floor_tick(clock::now());
            {
                std::lock_guard lock(s.mutex);
                while (s.now_tick < target_tick)
                {
                    if (s.pending == 0)
                    {
                        // bucket 总数与 pending 一致，分片已空时直接跳过剩余 tick。
                        s.now_tick = target_tick;
                        break;
                    }
                    ++s.now_tick;
                    auto& bucket = s.buckets[slot_index(s.now_tick, opt_.slot_count)];
                    auto it = bucket.begin();
                    while (it != bucket.end())
                    {
                        entry& e = *it++;
                        if (e.rounds_ > 0)
                        {
                            --e.rounds_;
                            continue;
                        }
                        e.expire_tick_.store(0, std::memory_order_relaxed);
                        e.hook_.unlink();
                        --s.pending;
                        if (auto owner = e.owner_.lock())
                        {
                            s.expired.push_back(expired_callback { std::move(owner),
                                                                   e.callback_,
                                                                   e.token_.load(std::memory_order_relaxed) });
                        }
                    }
                }
            }

            for (auto const& callback : s.expired)
            {
                callback.invoke();
            }
            s.expired.clear();
        }

        // 旧代次或取消产生的完成也走到这里：分片仍有排程且调度器在运行就补挂 tick。
        arm(index);
    }
} // namespace httplib::server
