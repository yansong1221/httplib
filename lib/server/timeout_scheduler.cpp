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
        if (opt_.shard_count == 0 || (opt_.shard_count & (opt_.shard_count - 1)) != 0)
        {
            throw std::invalid_argument("timeout_scheduler: shard_count must be a power of two >= 1");
        }
        shards_.reserve(opt_.shard_count);
        for (std::size_t index = 0; index < opt_.shard_count; ++index)
        {
            auto strand_ex = opt_.single_threaded ? executor_ : net::any_io_executor(net::make_strand(executor_));
            shards_.push_back(std::make_unique<shard>(strand_ex, opt_.slot_count, opt_.single_threaded));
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
        for (std::size_t index = 0; index < shards_.size(); ++index)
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
            if (opt_.single_threaded)
            {
                // 已在本调度器的单线程执行器上，直接挂载，省一次 post。
                arm(index);
            }
            else if (self)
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
        for (std::size_t index = 0; index < shards_.size(); ++index)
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
            if (opt_.single_threaded)
            {
                // async_stop() 已把调用投递到所属单线程执行器，可直接取消 timer。
                s.timer.cancel();
            }
            else if (self)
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
