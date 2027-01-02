#pragma once
#include "core/connection.hpp"
#include "httplib/forward.hpp"
#include "server/core/timeout_scheduler.hpp"
#include <atomic>
#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/config.hpp>
#include <boost/asio/executor_work_guard.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/strand.hpp>
#include <boost/intrusive/list.hpp>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace httplib::server
{
    class quic_listener;

    /// 服务端线程拓扑：自持模式每核一个单线程 worker io_context 与驱动线程；
    /// 借用模式不创建线程，每个逻辑核是外部执行器上的一条 strand。
    /// 只负责状态所有权与启停/回收生命周期；accept 循环与各核调度器的启停编排留在
    /// http_server::impl。
    class worker_group
    {
      public:
        using session_list = boost::intrusive::list<server_connection,
                                                    boost::intrusive::member_hook<server_connection,
                                                                                  boost::intrusive::list_member_hook<>,
                                                                                  &server_connection::sessions_hook_>>;

        /// 一个逻辑核的运行态：核执行器、时间轮、监听 acceptor 与活跃会话。
        /// sessions 与 stopping 仅在所属核串行执行，不需要锁；core_state 整体由
        /// shared_ptr 持有并被核执行器上的协程捕获。执行器的来源（自持的
        /// io_context 或外部执行器上的 strand）由 worker_group 的 owned_ 决定。
        struct core_state : std::enable_shared_from_this<core_state>
        {
            core_state(std::size_t index, net::any_io_executor ex)
                : executor(std::move(ex))
                , scheduler(std::make_shared<timeout_scheduler>(
                      executor,
                      timeout_scheduler_options { .single_threaded = true, .shard_count = 1 }))
                , idle_timer(executor)
                , index(index)
            {
            }

            /// 周期性扫描本核活跃会话的读空闲时间，替代每请求的超时排程/取消。
            /// 只在所属核执行器上启停与回调，回调期间可安全遍历 sessions。
            void start_idle_scan();
            void stop_idle_scan();
            void arm_idle_scan();

            net::any_io_executor executor;
            std::shared_ptr<timeout_scheduler> scheduler;
            net::steady_timer idle_timer;
            /// 空闲扫描是否处于启用态，只在所属核执行器上读写；用于挡住取消与
            /// 已完成的到期回调并发时后者把 timer 重新挂起来。
            bool idle_scan_active = false;
            /// 当前读超时（纳秒），<=0 表示关闭空闲扫描；由 set_read_timeout 更新。
            std::atomic<std::int64_t> idle_timeout_ns { 0 };
            session_list sessions;
            /// 本核活跃会话数，仅在所属核执行器上读写；0↔1 转换时同步更新 impl 的活跃核计数。
            std::size_t active_sessions = 0;
            bool stopping = false;
            /// 本核的监听 acceptor，接受循环运行在本核执行器上。
            std::unique_ptr<tcp::acceptor> acceptor;
            /// 本核的 QUIC/UDP 监听器（仅监听协议含 http3 时存在），接收循环运行在本核执行器上。
            std::shared_ptr<quic_listener> udp_listener;

            std::size_t index = 0;
        };

        /// 自持模式：io_threads 个单线程 io_context 与工作线程（0 自动探测可用 CPU 数）；
        /// 不创建线程，线程在 start() 时启动。
        explicit worker_group(std::size_t io_threads);
        /// 借用模式：不创建线程与 io_context，concurrency 个逻辑核各绑定到 ex 上的一条 strand
        /// （0 自动探测可用 CPU 数）。调用方负责驱动 ex 并保证其在服务器停止前存活。
        explicit worker_group(net::any_io_executor const& ex, std::size_t concurrency);
        ~worker_group();

        worker_group(worker_group const&) = delete;
        worker_group& operator=(worker_group const&) = delete;

        /// 自持模式启动每核工作线程，借用模式仅置 started_；幂等，首次 run()/async_run() 时调用。
        void start();

        /// 是否已启动过（借用模式下指 start() 已调用）。
        bool
        started() const noexcept
        {
            return started_.load(std::memory_order_acquire);
        }

        /// 执行器是否归调用方所有。
        bool
        borrowed() const noexcept
        {
            return owned_.empty();
        }

        /// 自持模式停止全部 worker 的 io_context 并回收线程；借用模式不动外部执行器。幂等。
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
            return cores_.front()->executor;
        }

        /// 控制协程（run/stop/完成事件）的执行器：落在 core 0 上。
        net::any_io_executor
        control_executor() const noexcept
        {
            return cores_.front()->executor;
        }

        /// 当前线程是否为服务器自己创建的 worker 线程（借用模式恒为 false）。
        bool on_internal_thread() const noexcept;

      private:
        /// 自持模式一个核的执行资源：自有 io_context、保活守卫与驱动线程。
        /// 借用模式不存在本对象，owned_ 为空。
        struct owned_core : std::enable_shared_from_this<owned_core>
        {
            // concurrency_hint=1：每核 io_context 只由一个线程驱动，让 Asio 走
            // one_thread / assume_continuation 快路径（同线程 post 免锁、免唤醒）。
            // 不动 scheduler/reactor 的 locking：stop 时仍有外部线程向核执行器投递。
            // io_uring ring 默认 16K 约占 1.5MB/核，2048 对单核几十条连接足够（1/8 内存）。
            owned_core()
                : ioc(net::config_from_string { "scheduler.concurrency_hint=1\n"
                                                "reactor.io_uring_ring_size=2048" })
                , work(net::make_work_guard(ioc.get_executor()))
            {
            }

            owned_core(owned_core const&) = delete;
            owned_core& operator=(owned_core const&) = delete;

            net::any_io_executor
            executor() noexcept
            {
                return ioc.get_executor();
            }

            /// 启动本核驱动线程；只由 start() 在 once_flag 内调用。
            void
            start()
            {
                auto self = shared_from_this();
                thread = std::thread([self]() { self->ioc.run(); });
            }

            /// 释放保活守卫并回收线程；幂等。若回收发生在本线程上则 detach，
            /// 由线程闭包持有的 shared_ptr 让 io_context 活到 run() 返回。
            void
            shutdown() noexcept
            {
                work.reset();
                if (!thread.joinable())
                {
                    return;
                }
                if (thread.get_id() == std::this_thread::get_id())
                {
                    thread.detach();
                }
                else
                {
                    thread.join();
                }
            }

            net::io_context ioc;
            /// 阻止 run() 在服务器运行期间因无待办操作提前返回。
            net::executor_work_guard<net::io_context::executor_type> work;
            std::thread thread;
        };

        static std::vector<std::shared_ptr<owned_core>> make_owned_cores(std::size_t io_threads);

        static std::vector<std::shared_ptr<core_state>> make_cores(
            std::vector<std::shared_ptr<owned_core>> const& owned);

        static std::vector<std::shared_ptr<core_state>> make_strand_cores(net::any_io_executor const& ex,
                                                                          std::size_t concurrency);

        /// 自持模式的执行器与线程；借用模式为空。模式分界只此一处：
        /// start() / shutdown() / on_internal_thread() 都只遍历它。
        std::vector<std::shared_ptr<owned_core>> owned_;
        std::vector<std::shared_ptr<core_state>> cores_;

        /// 保证 start() 幂等：首次 run()/async_run() 时启动自持模式的驱动线程。
        std::once_flag once_;
        std::atomic<bool> started_ { false };
        std::atomic<bool> listening_ { false };
    };

} // namespace httplib::server
