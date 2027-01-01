#pragma once

#include "body/file_io.hpp"
#include "body/file_io_helpers.hpp"
#include <atomic>
#include <boost/asio/error.hpp>
#include <boost/asio/random_access_file.hpp>
#include <boost/asio/this_coro.hpp>
#include <boost/system/system_error.hpp>
#include <memory>
#include <utility>

namespace httplib::detail
{
    namespace file_io_detail
    {
        // ring 初始化失败（容器 seccomp、kernel.io_uring_disabled、memlock 限制）后
        // 进程内不再尝试 io_uring，所有文件读改走线程池回退。
        inline std::atomic<bool> io_uring_unavailable { false };
    } // namespace file_io_detail

    /// Linux 后端：random_access_file（io_uring）+ 运行期线程池回退。
    struct file_reader::impl
    {
        explicit impl(fs::path p) : path(std::move(p)) {}

        bool
        open(boost::system::error_code& ec)
        {
            close();
            fd = file_io_detail::open_file(path, size, ec);
            return fd >= 0;
        }

        bool
        is_open() const noexcept
        {
            return file != nullptr || fd >= 0;
        }

        void
        close() noexcept
        {
            file.reset();
            if (fd >= 0)
            {
                ::close(fd);
                fd = -1;
            }
            size = 0;
        }

        net::awaitable<std::size_t>
        async_read_at(std::uint64_t offset, char* dest, std::size_t n, boost::system::error_code& ec)
        {
            if (!file && fd >= 0 && !file_io_detail::io_uring_unavailable.load(std::memory_order_relaxed))
            {
                auto const ex = co_await net::this_coro::executor;
                try
                {
                    auto opened = std::make_unique<net::random_access_file>(ex, fd);
                    fd = -1;
                    file = std::move(opened);
                }
                catch (boost::system::system_error const&)
                {
                    // 构造在 assign 之前失败时 fd 仍归本对象所有，可直接交给线程池回退。
                    file_io_detail::io_uring_unavailable.store(true, std::memory_order_relaxed);
                    file.reset();
                }
            }
            if (file)
            {
                co_return co_await file_io_detail::async_read_with(*file, offset, dest, n, ec);
            }
            if (fd < 0)
            {
                ec = boost::asio::error::bad_descriptor;
                co_return 0;
            }
            co_return co_await file_io_detail::pread_on_pool(fd, offset, dest, n, ec);
        }

        fs::path path;
        std::uint64_t size = 0;
        int fd = -1;
        std::unique_ptr<net::random_access_file> file;
    };
} // namespace httplib::detail
