#include "worker_group.h"
#include <algorithm>
#include <boost/asio/post.hpp>
#include <fstream>
#include <string>
#ifndef _WIN32
#include <sched.h>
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

    } // namespace

    std::vector<std::shared_ptr<worker_group::owned_core>>
    worker_group::make_owned_cores(std::size_t io_threads)
    {
        std::vector<std::shared_ptr<owned_core>> cores;
        cores.reserve(io_threads);
        for (std::size_t i = 0; i < io_threads; ++i)
        {
            cores.push_back(std::make_shared<owned_core>());
        }
        return cores;
    }

    std::vector<std::shared_ptr<worker_group::core_state>>
    worker_group::make_cores(std::vector<std::shared_ptr<owned_core>> const& owned)
    {
        std::vector<std::shared_ptr<core_state>> cores;
        cores.reserve(owned.size());
        for (std::size_t i = 0; i < owned.size(); ++i)
        {
            cores.push_back(std::make_shared<core_state>(i, owned[i]->executor()));
        }
        return cores;
    }

    std::vector<std::shared_ptr<worker_group::core_state>>
    worker_group::make_strand_cores(net::any_io_executor const& ex, std::size_t concurrency)
    {
        std::vector<std::shared_ptr<core_state>> cores;
        cores.reserve(concurrency);
        for (std::size_t i = 0; i < concurrency; ++i)
        {
            cores.push_back(std::make_shared<core_state>(i, net::make_strand(ex)));
        }
        return cores;
    }

    void
    worker_group::core_state::start_idle_scan()
    {
        idle_scan_active = true;
        arm_idle_scan();
    }

    void
    worker_group::core_state::stop_idle_scan()
    {
        idle_scan_active = false;
        idle_timer.cancel();
    }

    void
    worker_group::core_state::arm_idle_scan()
    {
        if (!idle_scan_active)
        {
            return;
        }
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
        // 借用模式下本核资源可能在别的线程上销毁（最后一个 server_impl 引用在
        // 控制 strand 上释放），回调必须弱引用 core_state，避免在已析构对象上
        // 遍历 sessions / 操作 timer。
        idle_timer.async_wait([weak = weak_from_this()](boost::system::error_code const& ec)
                              {
                                  if (ec)
                                  {
                                      return;
                                  }
                                  if (auto self = weak.lock())
                                  {
                                      auto const now = std::chrono::steady_clock::now();
                                      for (auto& s : self->sessions)
                                      {
                                          s.check_read_idle(now);
                                      }
                                      if (self->idle_scan_active)
                                      {
                                          self->arm_idle_scan();
                                      }
                                  }
                              });
    }

    worker_group::worker_group(std::size_t io_threads)
        : owned_(make_owned_cores(resolve_io_threads(io_threads)))
        , cores_(make_cores(owned_))
    {
    }

    worker_group::worker_group(net::any_io_executor const& ex, std::size_t concurrency)
        : cores_(make_strand_cores(ex, resolve_io_threads(concurrency)))
    {
    }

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
                           for (auto& owned : owned_)
                           {
                               owned->start();
                           }
                           started_.store(true, std::memory_order_release);
                       });
    }

    void
    worker_group::shutdown() noexcept
    {
        // 借用模式 owned_ 为空：不触碰外部执行器上的定时器与驱动线程，
        // 核内资源随自身析构自然释放。
        if (owned_.empty())
        {
            return;
        }
        // 只有 worker 线程真正在跑时才需要撤销空闲扫描；投递到各核执行器执行，
        // 避免在析构调用线程上跨线程操作 timer。第二次调用时线程已回收，不再投递。
        bool threads_live = false;
        for (auto const& owned : owned_)
        {
            if (owned->thread.joinable())
            {
                threads_live = true;
                break;
            }
        }
        if (threads_live)
        {
            for (auto const& core : cores_)
            {
                net::post(core->executor, [c = core]() { c->stop_idle_scan(); });
            }
        }
        for (auto& owned : owned_)
        {
            owned->shutdown();
        }
    }

    std::vector<net::any_io_executor>
    worker_group::executors() const noexcept
    {
        std::vector<net::any_io_executor> exs;
        exs.reserve(cores_.size());
        for (auto const& core : cores_)
        {
            exs.push_back(core->executor);
        }
        return exs;
    }

    bool
    worker_group::on_internal_thread() const noexcept
    {
        auto const id = std::this_thread::get_id();
        for (auto const& owned : owned_)
        {
            if (owned->thread.joinable() && owned->thread.get_id() == id)
            {
                return true;
            }
        }
        return false;
    }

} // namespace httplib::server
