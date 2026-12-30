#pragma once
#include "httplib/forward.hpp"
#include "session.hpp"
#include "timeout_scheduler.hpp"
#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/executor_work_guard.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/intrusive/list.hpp>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace httplib::server
{
    /// 服务端内部线程拓扑：每核一个单线程 worker（自持监听 acceptor）与驱动它们的线程。
    /// 只负责状态所有权与启停/回收生命周期；accept 循环与各核调度器的启停编排留在
    /// http_server::impl。
    class worker_group
    {
      public:
        using session_list = boost::intrusive::list<
            session,
            boost::intrusive::member_hook<session,
                                          boost::intrusive::list_member_hook<>,
                                          &session::sessions_hook_>>;

        /// 一个 worker 核的完整状态：单线程 io_context、时间轮、监听 acceptor 与活跃会话。
        /// sessions 与 stopping 仅在所属核线程访问，不需要锁；core_state 整体由
        /// shared_ptr 持有并被核线程捕获，io_context 作为成员随之存活到 run() 退出之后。
        struct core_state
        {
            explicit core_state(std::size_t index)
                : work(net::make_work_guard(ioc.get_executor()))
                , scheduler(std::make_shared<timeout_scheduler>(
                      ioc.get_executor(),
                      timeout_scheduler_options { .single_threaded = true, .shard_count = 1 }))
                , idle_timer(ioc.get_executor())
                , index(index)
            {
            }

            /// 周期性扫描本核活跃会话的读空闲时间，替代每请求的超时排程/取消。
            /// 只在所属核线程启停与回调，回调期间可安全遍历 sessions。
            void start_idle_scan();
            void stop_idle_scan();
            void arm_idle_scan();

            net::io_context ioc;
            net::executor_work_guard<net::io_context::executor_type> work;
            std::shared_ptr<timeout_scheduler> scheduler;
            net::steady_timer idle_timer;
            /// 当前读超时（纳秒），<=0 表示关闭空闲扫描；由 set_read_timeout 更新。
            std::atomic<std::int64_t> idle_timeout_ns { 0 };
            session_list sessions;
            /// 本核活跃会话数，仅核线程读写；0↔1 转换时同步更新 impl 的活跃核计数。
            std::size_t active_sessions = 0;
            bool stopping = false;
            /// 本核自有的监听 acceptor，接受循环运行在本核线程上。
            std::unique_ptr<tcp::acceptor> acceptor;

            std::size_t index = 0;
        };

        /// io_threads 为 0 时自动探测可用 CPU 数；不创建线程，线程在 start() 时启动。
        explicit worker_group(std::size_t io_threads);
        ~worker_group();

        worker_group(worker_group const&) = delete;
        worker_group& operator=(worker_group const&) = delete;

        /// 启动每核工作线程；幂等，首次 run()/async_run() 时调用。
        void start();

        /// 线程是否已启动过。
        bool
        started() const noexcept
        {
            return started_.load(std::memory_order_acquire);
        }

        /// 停止全部 worker 的 io_context 并回收线程；幂等。
        void shutdown() noexcept;

        void
        set_listening(bool value) noexcept
        {
            listening_.store(value, std::memory_order_release);
        }

        bool
        is_listening() const noexcept
        {
            return listening_.load(std::memory_order_acquire);
        }

        std::vector<std::shared_ptr<core_state>> const&
        cores() const noexcept
        {
            return cores_;
        }

        std::size_t
        core_count() const noexcept
        {
            return cores_.size();
        }

        core_state&
        core(std::size_t index) noexcept
        {
            return *cores_[index];
        }

        core_state const&
        core(std::size_t index) const noexcept
        {
            return *cores_[index];
        }

        std::vector<net::any_io_executor> executors() const noexcept;

        /// 首个核（core 0）的执行器。
        net::any_io_executor
        executor() const noexcept
        {
            return cores_.front()->ioc.get_executor();
        }

        /// 控制协程（run/stop/完成事件）的执行器：落在 core 0 上。
        net::any_io_executor
        control_executor() const noexcept
        {
            return cores_.front()->ioc.get_executor();
        }

        /// 当前线程是否为服务器自己创建的 worker 线程。
        bool on_internal_thread() const noexcept;

      private:
        static std::vector<std::shared_ptr<core_state>>
        make_cores(std::size_t io_threads);

        std::vector<std::shared_ptr<core_state>> cores_;

        /// 每核一个工作线程；通过 once_flag 幂等启动。
        std::once_flag once_;
        std::atomic<bool> started_ { false };
        std::atomic<bool> listening_ { false };
        std::vector<std::thread> worker_threads_;
    };

} // namespace httplib::server
