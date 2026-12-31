#include "server/core/timeout_scheduler.hpp"
#include <atomic>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/executor_work_guard.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/thread_pool.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/asio/use_future.hpp>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <cstdint>
#include <memory>
#include <thread>
#include <vector>

namespace
{
    using namespace std::chrono_literals;
    using httplib::server::timeout_scheduler;
    using clock = std::chrono::steady_clock;
    namespace net = httplib::net;

    struct probe
    {
        std::atomic<int> fired { 0 };
        std::atomic<std::uint64_t> token { 0 };

        static void
        on_timeout(void* owner, std::uint64_t tok)
        {
            auto* self = static_cast<probe*>(owner);
            self->token.store(tok);
            self->fired.fetch_add(1);
        }
    };

    template <typename Pred>
    bool
    wait_until(std::chrono::milliseconds timeout, Pred&& pred)
    {
        auto const deadline = clock::now() + timeout;
        while (!pred())
        {
            if (clock::now() >= deadline)
            {
                return false;
            }
            std::this_thread::sleep_for(1ms);
        }
        return true;
    }

    struct scheduler_fixture
    {
        net::io_context ioc;
        std::shared_ptr<timeout_scheduler> scheduler;
        net::executor_work_guard<net::io_context::executor_type> work;
        std::thread runner;

        explicit scheduler_fixture(timeout_scheduler::options opt)
            : scheduler(std::make_shared<timeout_scheduler>(ioc.get_executor(), opt))
            , work(net::make_work_guard(ioc))
            , runner([this]() { ioc.run(); })
        {
        }

        ~scheduler_fixture()
        {
            ioc.stop();
            if (runner.joinable())
            {
                runner.join();
            }
        }
    };

    timeout_scheduler::options
    fast_options()
    {
        return timeout_scheduler::options { 1ms, 64 };
    }

    std::atomic<int> g_expired_owner_callbacks { 0 };

    void
    counting_callback(void* /*owner*/, std::uint64_t /*token*/)
    {
        g_expired_owner_callbacks.fetch_add(1);
    }
} // namespace

TEST_CASE("timeout_scheduler: fires an entry once its delay elapses", "[timeout_scheduler]")
{
    scheduler_fixture fx(fast_options());
    fx.scheduler->start();

    auto owner = std::make_shared<probe>();
    timeout_scheduler::entry entry(*fx.scheduler);
    entry.bind(owner, &probe::on_timeout);

    auto const begin = clock::now();
    entry.schedule_after(30ms, 7);

    REQUIRE(wait_until(1s, [&] { return owner->fired.load() == 1; }));
    REQUIRE(clock::now() - begin >= 20ms);
    REQUIRE(owner->token.load() == 7);
}

TEST_CASE("timeout_scheduler: cancel prevents the callback", "[timeout_scheduler]")
{
    scheduler_fixture fx(fast_options());
    fx.scheduler->start();

    auto owner = std::make_shared<probe>();
    timeout_scheduler::entry entry(*fx.scheduler);
    entry.bind(owner, &probe::on_timeout);

    entry.schedule_after(20ms, 1);
    entry.cancel();

    REQUIRE_FALSE(wait_until(80ms, [&] { return owner->fired.load() > 0; }));
    REQUIRE(owner->fired.load() == 0);
}

TEST_CASE("timeout_scheduler: rescheduling replaces the earlier deadline", "[timeout_scheduler]")
{
    scheduler_fixture fx(fast_options());
    fx.scheduler->start();

    auto owner = std::make_shared<probe>();
    timeout_scheduler::entry entry(*fx.scheduler);
    entry.bind(owner, &probe::on_timeout);

    auto const begin = clock::now();
    entry.schedule_after(10ms, 1);
    entry.schedule_after(50ms, 2);

    REQUIRE(wait_until(1s, [&] { return owner->fired.load() == 1; }));
    REQUIRE(clock::now() - begin >= 40ms);
    REQUIRE(owner->token.load() == 2);
}

TEST_CASE("timeout_scheduler: a delay spanning several wheel rotations still fires", "[timeout_scheduler]")
{
    // 16 槽 × 1ms = 一圈 16ms；50ms 跨越三圈，验证轮次计数分支。
    scheduler_fixture fx({ 1ms, 16 });
    fx.scheduler->start();

    auto owner = std::make_shared<probe>();
    timeout_scheduler::entry entry(*fx.scheduler);
    entry.bind(owner, &probe::on_timeout);

    auto const begin = clock::now();
    entry.schedule_after(50ms, 3);

    REQUIRE(wait_until(1s, [&] { return owner->fired.load() == 1; }));
    REQUIRE(clock::now() - begin >= 40ms);
    REQUIRE(owner->token.load() == 3);
}

TEST_CASE("timeout_scheduler: destroying the owner suppresses the callback", "[timeout_scheduler]")
{
    scheduler_fixture fx(fast_options());
    fx.scheduler->start();

    g_expired_owner_callbacks.store(0);
    auto owner = std::make_shared<int>(42);
    timeout_scheduler::entry entry(*fx.scheduler);
    entry.bind(owner, &counting_callback);
    entry.schedule_after(20ms, 1);
    owner.reset();

    // entry 存活超过到期点；owner 的弱引用已过期，回调不应执行。
    std::this_thread::sleep_for(80ms);
    REQUIRE(g_expired_owner_callbacks.load() == 0);
}

TEST_CASE("timeout_scheduler: stop suppresses in-flight entries and restart resumes", "[timeout_scheduler]")
{
    scheduler_fixture fx(fast_options());
    fx.scheduler->start();

    auto owner = std::make_shared<probe>();
    timeout_scheduler::entry entry(*fx.scheduler);
    entry.bind(owner, &probe::on_timeout);

    entry.schedule_after(20ms, 1);
    fx.scheduler->stop();

    REQUIRE_FALSE(wait_until(80ms, [&] { return owner->fired.load() > 0; }));

    fx.scheduler->start();
    entry.schedule_after(20ms, 2);

    REQUIRE(wait_until(1s, [&] { return owner->fired.load() == 1; }));
    REQUIRE(owner->token.load() == 2);
}

TEST_CASE("timeout_scheduler: entries scheduled while stopped fire after restart", "[timeout_scheduler]")
{
    scheduler_fixture fx(fast_options());
    fx.scheduler->start();
    fx.scheduler->stop();

    auto owner = std::make_shared<probe>();
    timeout_scheduler::entry entry(*fx.scheduler);
    entry.bind(owner, &probe::on_timeout);

    entry.schedule_after(20ms, 5);
    REQUIRE_FALSE(wait_until(60ms, [&] { return owner->fired.load() > 0; }));

    fx.scheduler->start();
    REQUIRE(wait_until(1s, [&] { return owner->fired.load() == 1; }));
    REQUIRE(owner->token.load() == 5);
}

TEST_CASE("timeout_scheduler: restart rebases pending entries on the current tick", "[timeout_scheduler]")
{
    scheduler_fixture fx(fast_options());
    fx.scheduler->start();
    fx.scheduler->stop();

    auto owner = std::make_shared<probe>();
    timeout_scheduler::entry entry(*fx.scheduler);
    entry.bind(owner, &probe::on_timeout);

    // 停机期间排一个跨整圈的延迟；重启后按原到期时刻触发，而不是从重启再等满一圈或提前一圈。
    entry.schedule_after(80ms, 9);
    std::this_thread::sleep_for(30ms);
    auto const restarted = clock::now();
    fx.scheduler->start();

    REQUIRE(wait_until(1s, [&] { return owner->fired.load() == 1; }));
    REQUIRE(clock::now() - restarted >= 35ms);
    REQUIRE(clock::now() - restarted < 200ms);
    REQUIRE(owner->token.load() == 9);
}

TEST_CASE("timeout_scheduler: stop racing with start leaves the scheduler stopped", "[timeout_scheduler]")
{
    // 百万槽时间轮把 start() 的对齐窗口拉到毫秒级，使 stop() 稳定落在 starting 阶段。
    scheduler_fixture fx({ 1ms, 1u << 20, false, 1 });
    auto owner = std::make_shared<probe>();
    timeout_scheduler::entry entry(*fx.scheduler);
    entry.bind(owner, &probe::on_timeout);

    for (int round = 0; round < 20; ++round)
    {
        // 停机期间留一个长延迟节点，使 start() 对齐时实际遍历槽位。
        entry.schedule_after(10s, 0);
        std::atomic<bool> entered { false };
        std::thread starter(
            [&]()
            {
                entered.store(true, std::memory_order_release);
                fx.scheduler->start();
            });
        while (!entered.load(std::memory_order_acquire))
        {
            std::this_thread::yield();
        }
        std::this_thread::sleep_for(1ms);
        fx.scheduler->stop();
        starter.join();

        // 若 start() 在对齐后被 stop() 打断却仍把状态切成 running，这条排程会被误触发。
        owner->fired.store(0);
        owner->token.store(0);
        entry.schedule_after(5ms, 100 + static_cast<std::uint64_t>(round));
        REQUIRE_FALSE(wait_until(30ms, [&] { return owner->fired.load() != 0; }));
        entry.cancel();
    }
}

TEST_CASE("timeout_scheduler: concurrent scheduling and cancellation stays consistent", "[timeout_scheduler]")
{
    scheduler_fixture fx(fast_options());
    fx.scheduler->start();

    constexpr int threads = 4;
    constexpr int per_thread = 50;
    constexpr int total = threads * per_thread;

    std::vector<std::shared_ptr<probe>> probes(static_cast<std::size_t>(total));
    std::vector<char> cancelled(static_cast<std::size_t>(total), 0);
    std::atomic<int> failures { 0 };

    std::vector<std::thread> workers;
    workers.reserve(threads);
    for (int t = 0; t < threads; ++t)
    {
        workers.emplace_back(
            [&, t]()
            {
                std::vector<std::unique_ptr<timeout_scheduler::entry>> entries;
                entries.reserve(per_thread);
                for (int i = 0; i < per_thread; ++i)
                {
                    auto const idx = static_cast<std::size_t>(t * per_thread + i);
                    probes[idx] = std::make_shared<probe>();
                    auto entry = std::make_unique<timeout_scheduler::entry>(*fx.scheduler);
                    entry->bind(probes[idx], &probe::on_timeout);
                    entry->schedule_after(std::chrono::milliseconds(5 + (i % 7)), idx);
                    if (i % 3 == 0)
                    {
                        entry->cancel();
                        cancelled[idx] = 1;
                    }
                    entries.push_back(std::move(entry));
                }

                auto const deadline = clock::now() + 2s;
                while (clock::now() < deadline)
                {
                    bool all_done = true;
                    for (int i = 0; i < per_thread; ++i)
                    {
                        auto const idx = static_cast<std::size_t>(t * per_thread + i);
                        if (!cancelled[idx] && probes[idx]->fired.load() == 0)
                        {
                            all_done = false;
                            break;
                        }
                    }
                    if (all_done)
                    {
                        break;
                    }
                    std::this_thread::sleep_for(1ms);
                }

                for (int i = 0; i < per_thread; ++i)
                {
                    auto const idx = static_cast<std::size_t>(t * per_thread + i);
                    if (cancelled[idx])
                    {
                        if (probes[idx]->fired.load() != 0)
                        {
                            failures.fetch_add(1);
                        }
                    }
                    else if (probes[idx]->fired.load() != 1)
                    {
                        failures.fetch_add(1);
                    }
                }
            });
    }
    for (auto& worker : workers)
    {
        worker.join();
    }

    REQUIRE(failures.load() == 0);
}

TEST_CASE("timeout_scheduler: same-tick refresh keeps the latest token", "[timeout_scheduler]")
{
    scheduler_fixture fx(fast_options());
    fx.scheduler->start();

    auto owner = std::make_shared<probe>();
    timeout_scheduler::entry entry(*fx.scheduler);
    entry.bind(owner, &probe::on_timeout);

    // 逐块 I/O 反复刷新同一超时：最终只应以最后一个 token 回调一次。
    for (std::uint64_t tok = 1; tok <= 20; ++tok)
    {
        entry.schedule_after(20ms, tok);
    }
    REQUIRE(wait_until(1s, [&] { return owner->fired.load() == 1; }));
    REQUIRE(owner->token.load() == 20);
    std::this_thread::sleep_for(60ms);
    REQUIRE(owner->fired.load() == 1);
}

TEST_CASE("timeout_scheduler: single-threaded mode skips shard locks", "[timeout_scheduler]")
{
    auto opt = fast_options();
    opt.single_threaded = true;
    scheduler_fixture fx(opt);

    auto owner = std::make_shared<probe>();
    auto entry = std::make_shared<timeout_scheduler::entry>(*fx.scheduler);
    entry->bind(owner, &probe::on_timeout);

    // 与每核单线程 worker 一致：排程、刷新与取消都在调度器所属线程执行。
    net::post(fx.ioc.get_executor(),
              [&fx, entry]()
              {
                  fx.scheduler->start();
                  entry->schedule_after(20ms, 1);
                  entry->schedule_after(20ms, 2);
                  entry->cancel();
                  entry->schedule_after(30ms, 3);
              });

    REQUIRE(wait_until(1s, [&] { return owner->fired.load() == 1; }));
    REQUIRE(owner->token.load() == 3);

    std::atomic<bool> stopped { false };
    net::post(fx.ioc.get_executor(),
              [&fx, entry, &stopped]()
              {
                  fx.scheduler->stop();
                  stopped.store(true, std::memory_order_release);
              });
    REQUIRE(wait_until(1s, [&] { return stopped.load(std::memory_order_acquire); }));
}

TEST_CASE("timeout_scheduler: single-threaded async lifecycle hops to owner executor", "[timeout_scheduler]")
{
    auto opt = fast_options();
    opt.single_threaded = true;
    scheduler_fixture fx(opt);

    auto owner = std::make_shared<probe>();
    auto entry = std::make_shared<timeout_scheduler::entry>(*fx.scheduler);
    entry->bind(owner, &probe::on_timeout);

    net::thread_pool caller_pool { 1 };
    auto async_start = [&]
    {
        return net::co_spawn(
            caller_pool.get_executor(),
            [&]() -> net::awaitable<void>
            {
                co_await fx.scheduler->async_start();
                co_return;
            },
            net::use_future);
    };
    auto async_stop = [&]
    {
        return net::co_spawn(
            caller_pool.get_executor(),
            [&]() -> net::awaitable<void>
            {
                co_await fx.scheduler->async_stop();
                co_return;
            },
            net::use_future);
    };

    async_start().get();

    net::post(fx.ioc.get_executor(), [&] { entry->schedule_after(20ms, 1); });
    REQUIRE(wait_until(1s, [&] { return owner->fired.load() == 1; }));
    REQUIRE(owner->token.load() == 1);
    owner->fired.store(0, std::memory_order_release);

    // 从其他线程发起 stop：应回到所属线程清空尚未到期的排程。
    std::atomic<bool> scheduled { false };
    net::post(fx.ioc.get_executor(),
              [&]
              {
                  entry->schedule_after(80ms, 2);
                  scheduled.store(true, std::memory_order_release);
              });
    REQUIRE(wait_until(1s, [&] { return scheduled.load(std::memory_order_acquire); }));
    async_stop().get();
    REQUIRE(wait_until(120ms, [&] { return owner->fired.load() == 0; }));

    // 重启后新排程正常触发。
    async_start().get();
    net::post(fx.ioc.get_executor(), [&] { entry->schedule_after(20ms, 3); });
    REQUIRE(wait_until(1s, [&] { return owner->fired.load() == 1; }));
    REQUIRE(owner->token.load() == 3);

    async_stop().get();
    caller_pool.join();

    // single_threaded 约定 entry 在所属执行器线程析构。
    std::atomic<bool> released { false };
    net::post(fx.ioc.get_executor(),
              [entry = std::move(entry), &released]() mutable
              {
                  entry.reset();
                  released.store(true, std::memory_order_release);
              });
    REQUIRE(wait_until(1s, [&] { return released.load(std::memory_order_acquire); }));
}
