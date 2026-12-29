#include "worker_group.h"
#include <algorithm>
#include <fstream>
#include <string>
#ifndef _WIN32
#include <sched.h>
#endif
#ifdef __linux__
#include <pthread.h>
#endif

namespace httplib::server
{
    namespace
    {
        /// 探测当前进程可用的 CPU 数：取 affinity、cgroup 配额与硬件线程数的最小值。
        std::size_t
        available_cpu_count()
        {
            std::size_t count = std::thread::hardware_concurrency();
            if (count == 0)
            {
                count = 1;
            }
#ifndef _WIN32
            cpu_set_t set;
            CPU_ZERO(&set);
            if (::sched_getaffinity(0, sizeof(set), &set) == 0)
            {
                auto const affinity = static_cast<std::size_t>(CPU_COUNT(&set));
                if (affinity > 0)
                {
                    count = std::min(count, affinity);
                }
            }
            // cgroup v2：cpu.max 为 "quota period"，quota 为 max 表示不限。
            if (std::ifstream max_file("/sys/fs/cgroup/cpu.max"); max_file)
            {
                std::string quota;
                long long period = 0;
                if (max_file >> quota >> period && quota != "max" && period > 0)
                {
                    auto const quota_value = std::stoll(quota);
                    if (quota_value > 0)
                    {
                        count = std::min(count,
                                         static_cast<std::size_t>((quota_value + period - 1) / period));
                    }
                }
            }
            else if (std::ifstream quota_file("/sys/fs/cgroup/cpu/cpu.cfs_quota_us"); quota_file)
            {
                long long quota = -1;
                long long period = 0;
                if (quota_file >> quota && quota > 0)
                {
                    if (std::ifstream period_file("/sys/fs/cgroup/cpu/cpu.cfs_period_us");
                        period_file && (period_file >> period) && period > 0)
                    {
                        count = std::min(count,
                                         static_cast<std::size_t>((quota + period - 1) / period));
                    }
                }
            }
#endif
            return std::max<std::size_t>(count, 1);
        }

        std::size_t
        resolve_io_threads(std::size_t io_threads)
        {
            return io_threads == 0 ? available_cpu_count() : io_threads;
        }

#ifdef __linux__
        /// 当前进程 affinity 掩码内的 CPU 编号（升序）。
        std::vector<int>
        allowed_cpu_ids()
        {
            std::vector<int> ids;
            cpu_set_t set;
            CPU_ZERO(&set);
            if (::sched_getaffinity(0, sizeof(set), &set) != 0)
            {
                return ids;
            }
            for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu)
            {
                if (CPU_ISSET(cpu, &set))
                {
                    ids.push_back(cpu);
                }
            }
            return ids;
        }

        /// 把当前线程绑到指定 CPU；容器/权限限制导致失败时静默保持原样。
        void
        pin_current_thread_to_cpu(int cpu) noexcept
        {
            if (cpu < 0)
            {
                return;
            }
            cpu_set_t set;
            CPU_ZERO(&set);
            CPU_SET(cpu, &set);
            (void)::pthread_setaffinity_np(pthread_self(), sizeof(set), &set);
        }
#else
        /// 非 Linux 平台暂不做线程绑核：cpu_ids 为空，pin 为空操作。
        std::vector<int>
        allowed_cpu_ids()
        {
            return {};
        }

        void
        pin_current_thread_to_cpu(int) noexcept
        {
        }
#endif
    } // namespace

    std::vector<std::shared_ptr<worker_group::core_state>>
    worker_group::make_cores(std::size_t io_threads)
    {
        std::vector<std::shared_ptr<core_state>> cores;
        cores.reserve(io_threads);
        for (std::size_t i = 0; i < io_threads; ++i)
        {
            cores.push_back(std::make_shared<core_state>(i));
        }
        return cores;
    }

    void
    worker_group::core_state::start_idle_scan()
    {
        arm_idle_scan();
    }

    void
    worker_group::core_state::stop_idle_scan()
    {
        idle_timer.cancel();
    }

    void
    worker_group::core_state::arm_idle_scan()
    {
        auto const timeout_ns = idle_timeout_ns.load(std::memory_order_relaxed);
        if (timeout_ns <= 0)
        {
            return;
        }
        // 扫描粒度为超时的 1/4，夹在 [10ms, 250ms]：超时触发偏差不超过 1/4，
        // 而每核每次只遍历本核会话（4096 连接 / 64 核约 64 个），开销可忽略。
        auto const interval_ms
            = std::clamp<std::int64_t>(timeout_ns / 4 / 1000000, 10, 250);
        idle_timer.expires_after(std::chrono::milliseconds(interval_ms));
        idle_timer.async_wait([this](boost::system::error_code const& ec)
                              {
                                  if (ec)
                                  {
                                      return;
                                  }
                                  auto const now = std::chrono::steady_clock::now();
                                  for (auto& s : sessions)
                                  {
                                      s.check_read_idle(now);
                                  }
                                  arm_idle_scan();
                              });
    }

    worker_group::worker_group(std::size_t io_threads) : cores_(make_cores(resolve_io_threads(io_threads))) {}

    worker_group::~worker_group()
    {
        shutdown();
    }

    void
    worker_group::start()
    {
        std::call_once(once_,
                       [this]()
                       {
                           auto const cpu_ids = allowed_cpu_ids();
                           worker_threads_.reserve(cores_.size());
                           for (auto& core : cores_)
                           {
                               int const cpu = cpu_ids.empty() ? -1 : cpu_ids[core->index % cpu_ids.size()];
                               worker_threads_.emplace_back(
                                   [core, cpu]()
                                   {
                                       pin_current_thread_to_cpu(cpu);
                                       core->ioc.run();
                                   });
                           }
                           started_.store(true, std::memory_order_release);
                       });
    }

    void
    worker_group::shutdown() noexcept
    {
        // 不直接 ioc.stop()：置空 work guard 后 run() 会处理完已排队的 handler 与
        // 在途操作再自然返回（关 acceptor、abort 会话、停时间轮等业务停机由 impl 的
        // async_stop 在析构前完成）。线程函数只捕获各自的共享状态，因此即使析构发生在
        // 某个 io 线程上，对应的 io_context 也会存活到 run() 退出后才释放。
        for (auto& core : cores_)
        {
            core->stop_idle_scan();
            core->work.reset();
        }

        auto const self = std::this_thread::get_id();
        auto stop_thread = [&](std::thread& t)
        {
            if (!t.joinable())
            {
                return;
            }
            if (t.get_id() == self)
            {
                t.detach();
            }
            else
            {
                t.join();
            }
        };
        for (auto& worker : worker_threads_)
        {
            stop_thread(worker);
        }
    }

    std::vector<net::any_io_executor>
    worker_group::executors() const noexcept
    {
        std::vector<net::any_io_executor> exs;
        exs.reserve(cores_.size());
        for (auto const& core : cores_)
        {
            exs.push_back(core->ioc.get_executor());
        }
        return exs;
    }

    bool
    worker_group::on_internal_thread() const noexcept
    {
        auto const id = std::this_thread::get_id();
        for (auto const& worker : worker_threads_)
        {
            if (worker.joinable() && worker.get_id() == id)
            {
                return true;
            }
        }
        return false;
    }

} // namespace httplib::server
