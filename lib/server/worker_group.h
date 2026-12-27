#pragma once
#include "httplib/forward.hpp"
#include "session.hpp"
#include "timeout_scheduler.hpp"
#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/executor_work_guard.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/intrusive/list.hpp>
#include <atomic>
#include <cstddef>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace httplib::server
{
    /// 服务端内部线程拓扑：独立 accept reactor、每核单线程 worker 与驱动它们的线程。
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

        /// 独立的 accept reactor：单线程只做 accept 与连接分发，不跑 session。
        /// accept_state 整体由 shared_ptr 持有并被 accept 线程捕获，io_context 作为
        /// 成员随之存活到 run() 退出之后。
        struct accept_state
        {
            accept_state()
                : work(net::make_work_guard(ioc.get_executor()))
            {
            }

            net::io_context ioc;
            net::executor_work_guard<net::io_context::executor_type> work;
            /// 仅在 accept 线程访问。
            std::unique_ptr<tcp::acceptor> acceptor;
            std::atomic<bool> listening { false };
            /// 按核轮转分发新连接的游标：由 accept 线程推进，每次运行前在新的
            /// accept 循环启动之前重置为 0。
            std::size_t next_core = 0;
        };

        /// 一个 worker 核的完整状态：单线程 io_context、时间轮与活跃会话。
        /// sessions 与 stopping 仅在所属核线程访问，不需要锁；core_state 整体由
        /// shared_ptr 持有并被核线程捕获，io_context 作为成员随之存活到 run() 退出之后。
        struct core_state
        {
            explicit core_state(std::size_t index)
                : work(net::make_work_guard(ioc.get_executor()))
                , scheduler(std::make_shared<timeout_scheduler>(
                      ioc.get_executor(),
                      timeout_scheduler_options { .single_threaded = true }))
                , index(index)
            {
            }

            net::io_context ioc;
            net::executor_work_guard<net::io_context::executor_type> work;
            std::shared_ptr<timeout_scheduler> scheduler;
            session_list sessions;
            bool stopping = false;

            std::size_t index = 0;
        };

        /// io_threads 为 0 时自动探测可用 CPU 数；不创建线程，线程在 start() 时启动。
        explicit worker_group(std::size_t io_threads);
        ~worker_group();

        worker_group(worker_group const&) = delete;
        worker_group& operator=(worker_group const&) = delete;

        /// 启动 accept 线程与每核工作线程；幂等，首次 run()/async_run() 时调用。
        void start();

        /// 线程是否已启动过。
        bool
        started() const noexcept
        {
            return started_.load(std::memory_order_acquire);
        }

        /// 停止 accept 与全部 worker 的 io_context 并回收线程；幂等。
        void shutdown() noexcept;

        accept_state&
        accept() noexcept
        {
            return *accept_;
        }

        accept_state const&
        accept() const noexcept
        {
            return *accept_;
        }

        /// 仅 accept 线程访问：按核轮转选出下一个连接的目标核并推进游标。
        std::size_t
        next_core_index() noexcept
        {
            return accept_->next_core++ % cores_.size();
        }

        /// 重置轮转游标；须在新的 accept 循环启动之前调用。
        void
        reset_next_core() noexcept
        {
            accept_->next_core = 0;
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

        /// 当前线程是否为服务器自己创建的 accept / worker 线程。
        bool on_internal_thread() const noexcept;

      private:
        static std::vector<std::shared_ptr<core_state>>
        make_cores(std::size_t io_threads);

        /// 独立 accept reactor 与每核 worker 的共享状态。
        std::shared_ptr<accept_state> accept_;
        std::vector<std::shared_ptr<core_state>> cores_;

        /// accept 线程与每核一个工作线程；通过 once_flag 幂等启动。
        std::once_flag once_;
        std::atomic<bool> started_ { false };
        std::thread accept_thread_;
        std::vector<std::thread> worker_threads_;
    };

} // namespace httplib::server
