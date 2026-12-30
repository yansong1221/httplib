#include "timeout_scheduler.hpp"
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/strand.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <stdexcept>
#include <utility>

namespace httplib::server
{
    void
    timeout_scheduler::expired_callback::invoke() const
    {
        callback(owner.get(), token);
    }

    timeout_scheduler::shard_mutex::shard_mutex(bool enabled) noexcept
        : enabled_(enabled)
    {
    }

    void
    timeout_scheduler::shard_mutex::lock()
    {
        if (enabled_)
        {
            mutex_.lock();
        }
    }

    void
    timeout_scheduler::shard_mutex::unlock()
    {
        if (enabled_)
        {
            mutex_.unlock();
        }
    }

    timeout_scheduler::shard::shard(net::any_io_executor const& shard_ex, std::size_t slots, bool single_threaded)
        : executor(shard_ex)
        , timer(executor)
        , mutex(!single_threaded)
        , buckets(std::make_unique<entry::bucket_t[]>(slots))
    {
    }

    timeout_scheduler::entry::entry(timeout_scheduler& scheduler) noexcept
        : scheduler_(&scheduler)
    {
    }

    timeout_scheduler::entry::~entry()
    {
        scheduler_->cancel(*this);
    }

    void
    timeout_scheduler::entry::bind(std::weak_ptr<void> owner, callback cb) noexcept
    {
        owner_ = std::move(owner);
        callback_ = cb;
    }

    void
    timeout_scheduler::entry::schedule(time_point deadline, std::uint64_t token)
    {
        scheduler_->schedule(*this, deadline, token);
    }

    void
    timeout_scheduler::entry::schedule_after(duration delay, std::uint64_t token)
    {
        scheduler_->schedule_after(*this, delay, token);
    }

    void
    timeout_scheduler::entry::cancel() noexcept
    {
        scheduler_->cancel(*this);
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
        return static_cast<std::size_t>(x) & (shards_.size() - 1);
    }

    std::size_t
    timeout_scheduler::slot_index(std::uint64_t tick, std::size_t slot_count) noexcept
    {
        return static_cast<std::size_t>(tick & (slot_count - 1));
    }

    bool
    timeout_scheduler::running() const noexcept
    {
        return state_.load(std::memory_order_acquire) == lifecycle::running;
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
        if (opt_.shard_count == 0 || (opt_.shard_count & (opt_.shard_count - 1)) != 0)
        {
            throw std::invalid_argument("timeout_scheduler: shard_count must be a power of two >= 1");
        }
        shards_.reserve(opt_.shard_count);
        for (std::size_t index = 0; index < opt_.shard_count; ++index)
        {
            auto shard_ex = opt_.single_threaded ? executor_ : net::any_io_executor(net::make_strand(executor_));
            shards_.push_back(std::make_unique<shard>(shard_ex, opt_.slot_count, opt_.single_threaded));
        }
    }

    timeout_scheduler::~timeout_scheduler()
    {
        stop();
    }

    void
    timeout_scheduler::start()
    {
        auto expected = lifecycle::stopped;
        if (!state_.compare_exchange_strong(expected, lifecycle::starting, std::memory_order_acq_rel))
        {
            return;
        }

        auto const now = floor_tick(clock::now());
        std::vector<entry*> overdue;
        for (std::size_t index = 0; index < shards_.size(); ++index)
        {
            auto& s = *shards_[index];
            std::lock_guard lock(s.mutex);
            if (s.pending != 0)
            {
                // 停机期间 now 可能已越过旧 now_tick：未过期节点按新的基准重算
                // 剩余圈数，已过期节点挪到下一 tick 触发。先收集再移动：摘除
                // 节点会破坏正在遍历的 bucket。
                overdue.clear();
                for (std::size_t slot = 0; slot < opt_.slot_count; ++slot)
                {
                    for (entry& e : s.buckets[slot])
                    {
                        if (e.expire_tick_ <= now)
                        {
                            overdue.push_back(&e);
                        }
                        else
                        {
                            e.rounds_ = static_cast<std::uint32_t>((e.expire_tick_ - now - 1) / opt_.slot_count);
                        }
                    }
                }
                for (entry* e : overdue)
                {
                    e->hook_.unlink();
                    e->expire_tick_ = now + 1;
                    e->rounds_ = 0;
                    s.buckets[slot_index(now + 1, opt_.slot_count)].push_back(*e);
                }
            }
            s.now_tick = now;
        }

        // 全部分片对齐后才切到 running：starting 期间并发 schedule 不视为运行中，
        // 不会在未对齐分片上投递 arm，随后由这里统一挂 timer。
        // 用 CAS 而不是直接 store：若对齐期间有 stop() 把状态改为 stopped，
        // 这次 start() 不能再把状态覆盖回 running。
        expected = lifecycle::starting;
        if (!state_.compare_exchange_strong(expected, lifecycle::running, std::memory_order_acq_rel))
        {
            return;
        }
        for (std::size_t index = 0; index < shards_.size(); ++index)
        {
            if (opt_.single_threaded)
            {
                // 已在本调度器的单线程执行器上，直接挂载，省一次 post。
                arm(index);
            }
            else
            {
                post_arm(index);
            }
        }
    }

    void
    timeout_scheduler::stop()
    {
        state_.store(lifecycle::stopped, std::memory_order_release);

        // 析构期间 weak_from_this() 已失效：挂起的 tick 会随 shard 析构自动取消，
        // 无需也不能再投递到分片执行器。
        auto const self = weak_from_this().lock();
        for (std::size_t index = 0; index < shards_.size(); ++index)
        {
            auto& s = *shards_[index];
            {
                std::lock_guard lock(s.mutex);
                for (std::size_t slot = 0; slot < opt_.slot_count; ++slot)
                {
                    for (entry& e : s.buckets[slot])
                    {
                        e.expire_tick_ = 0;
                    }
                    s.buckets[slot].clear();
                }
                s.pending = 0;
            }
            if (opt_.single_threaded)
            {
                // async_stop() 已把调用投递到所属单线程执行器，可直接取消 timer。
                s.timer.cancel();
            }
            else if (self)
            {
                // timer 不是线程安全的，取消必须回到分片执行器；挂起的 tick 以
                // operation_aborted 完成，on_tick 看到调度器已停止后不会再 arm。
                net::post(s.executor, [self, index]() { self->shards_[index]->timer.cancel(); });
            }
        }
    }

    void
    timeout_scheduler::post_arm(std::size_t index)
    {
        if (auto self = weak_from_this().lock())
        {
            net::post(self->shards_[index]->executor, [self, index]() { self->arm(index); });
        }
    }

    net::awaitable<void>
    timeout_scheduler::run_on_owner_executor(void (timeout_scheduler::*fn)())
    {
        if (!opt_.single_threaded)
        {
            (this->*fn)();
            co_return;
        }

        // single_threaded 模式下分片无锁，生命周期方法的分片状态变更必须在所属
        // 单线程执行器上执行，避免与其他线程上的排程/到期回调并发访问 buckets/pending。
        auto self = shared_from_this();
        co_await net::co_spawn(
            executor_,
            [self, fn]() -> net::awaitable<void>
            {
                (self.get()->*fn)();
                co_return;
            },
            net::use_awaitable);
    }

    net::awaitable<void>
    timeout_scheduler::async_start()
    {
        co_await run_on_owner_executor(&timeout_scheduler::start);
    }

    net::awaitable<void>
    timeout_scheduler::async_stop()
    {
        co_await run_on_owner_executor(&timeout_scheduler::stop);
    }

    void
    timeout_scheduler::schedule(entry& e, time_point deadline, std::uint64_t token)
    {
        schedule_tick(e, ceil_tick(deadline), token);
    }

    void
    timeout_scheduler::schedule_after(entry& e, duration delay, std::uint64_t token)
    {
        schedule_tick(e, ceil_tick(clock::now() + delay), token);
    }

    void
    timeout_scheduler::schedule_tick(entry& e, std::uint64_t want_tick, std::uint64_t token)
    {
        auto const index = shard_for(e);
        auto& s = *shards_[index];

        bool wake = false;
        {
            std::lock_guard lock(s.mutex);
            // 目标 tick 不低于下一 tick：已过期的 deadline 等价于下一 tick 到期。
            if (want_tick <= s.now_tick)
            {
                want_tick = s.now_tick + 1;
            }
            // 同一 tick 内重复排程且节点仍在轮中：只更新 token，省掉摘插链表。
            // 必须在分片锁内完成：on_tick 摘除节点时也在同一把锁下读 token，
            // 若无锁先写 token、再发现 expire_tick_ 已被清零并退回重排，旧 tick
            // 的到期回调会带着新 token 触发，误杀刚刚刷新过超时的连接。
            if (e.hook_.is_linked())
            {
                if (e.expire_tick_ == want_tick)
                {
                    e.token_ = token;
                    return;
                }
                e.hook_.unlink();
            }
            else
            {
                ++s.pending;
                wake = (s.pending == 1);
            }
            e.token_ = token;
            e.expire_tick_ = want_tick;
            e.rounds_ = static_cast<std::uint32_t>((want_tick - s.now_tick - 1) / opt_.slot_count);
            // slot_count 构造时已校验为 2 的幂。
            s.buckets[slot_index(want_tick, opt_.slot_count)].push_back(e);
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
            else
            {
                post_arm(index);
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
            e.expire_tick_ = 0;
            e.hook_.unlink();
            --s.pending;
        }
    }

    void
    timeout_scheduler::arm(std::size_t index)
    {
        auto& s = *shards_[index];
        if (s.wait_pending || !running())
        {
            return;
        }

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
            [weak, index](boost::system::error_code const& ec)
            {
                if (auto self = weak.lock())
                {
                    self->on_tick(index, ec);
                }
            });
    }

    void
    timeout_scheduler::on_tick(std::size_t index, boost::system::error_code const& ec)
    {
        auto& s = *shards_[index];
        s.wait_pending = false;

        if (!ec && running())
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
                        e.expire_tick_ = 0;
                        e.hook_.unlink();
                        --s.pending;
                        if (auto owner = e.owner_.lock())
                        {
                            s.expired.push_back(expired_callback { std::move(owner), e.callback_, e.token_ });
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

        // 取消或停止时的完成也走到这里：调度器仍在运行就补挂下一 tick。
        if (running())
        {
            arm(index);
        }
    }
} // namespace httplib::server
