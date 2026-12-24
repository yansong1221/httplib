#include "httplib/forward.hpp"
#ifdef HTTPLIB_ENABLED_DATABASE_SQLITE

#include "sqlite_async.h"
#include <algorithm>
#include <boost/asio/post.hpp>
#include <boost/asio/strand.hpp>
#include <boost/asio/thread_pool.hpp>
#include <sqlite3.h>
#include <thread>

namespace httplib::db::detail
{
    namespace
    {
        /// 进程级共享线程池：固定大小 net::thread_pool，每条连接在自己的 strand 上串行执行。
        /// 首次使用时构造，进程退出时由函数内静态对象析构（thread_pool 停止并 join 工作线程）；
        /// 在此之前一直存活，保证晚于后端析构的语句句柄 finalize 仍能投递到连接 strand。
        class sqlite_thread_pool
        {
          public:
            static sqlite_thread_pool&
            instance()
            {
                static sqlite_thread_pool holder;
                return holder;
            }

            net::any_io_executor
            make_serial()
            {
                return net::any_io_executor(net::make_strand(pool_.get_executor()));
            }

          private:
            sqlite_thread_pool()
                : pool_(worker_count())
            {
            }

            static size_t
            worker_count()
            {
                unsigned hw = std::thread::hardware_concurrency();
                // 上限 8：给网络 io 线程留出余量，同时避免大核数机器上创建过多空闲线程。
                return std::clamp<size_t>(hw == 0 ? 1u : hw, 1u, 8u);
            }

            net::thread_pool pool_;
        };
    } // namespace

    net::any_io_executor
    sqlite_make_serial()
    {
        return sqlite_thread_pool::instance().make_serial();
    }

    sqlite_statement::sqlite_statement(sqlite3_stmt* s, net::any_io_executor ex)
        : stmt(s)
        , serial(std::move(ex))
    {
    }

    sqlite_statement::~sqlite_statement()
    {
        if (!stmt)
        {
            return;
        }
        auto* s = stmt;
        stmt = nullptr;
        try
        {
            net::post(serial, [s]() noexcept { sqlite3_finalize(s); });
        }
        catch (...)
        {
            sqlite3_finalize(s);
        }
    }

    sqlite3_stmt*
    sqlite_statement::release() noexcept
    {
        auto* s = stmt;
        stmt = nullptr;
        return s;
    }

} // namespace httplib::db::detail
#endif // HTTPLIB_ENABLED_DATABASE_SQLITE
