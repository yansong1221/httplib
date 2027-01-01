#pragma once

#include "body/file_io.hpp"
#include <boost/asio/awaitable.hpp>
#include <boost/asio/buffer.hpp>
#include <boost/asio/redirect_error.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/system/error_code.hpp>
#include <cstddef>
#include <cstdint>

#if defined(BOOST_ASIO_HAS_FILE)
#include <boost/asio/random_access_file.hpp>
#endif

#if !defined(_WIN32)
#include <boost/asio/post.hpp>
#include <boost/asio/this_coro.hpp>
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace httplib::detail::file_io_detail
{
#if defined(BOOST_ASIO_HAS_FILE)
    /// Asio random_access_file 的分段异步读，直到读满 n 字节、EOF 或出错。
    template <typename File>
    net::awaitable<std::size_t>
    async_read_with(File& file, std::uint64_t offset, char* dest, std::size_t n, boost::system::error_code& ec)
    {
        std::size_t total = 0;
        while (total < n)
        {
            auto const read = co_await file.async_read_some_at(offset + total,
                                                               net::buffer(dest + total, n - total),
                                                               net::redirect_error(net::use_awaitable, ec));
            if (ec || read == 0)
            {
                break;
            }
            total += read;
        }
        if (total > 0 && ec)
        {
            ec.clear();
        }
        co_return total;
    }
#endif

#if !defined(_WIN32)
    /// POSIX 同步打开并取文件大小；失败时置 ec 并返回 -1。
    inline int
    open_file(fs::path const& path, std::uint64_t& size, boost::system::error_code& ec) noexcept
    {
        int flags = O_RDONLY;
#if defined(O_CLOEXEC)
        flags |= O_CLOEXEC;
#endif
        int const fd = ::open(path.c_str(), flags);
        if (fd < 0)
        {
            ec.assign(errno, boost::system::system_category());
            return -1;
        }
        struct stat st {};
        if (::fstat(fd, &st) != 0)
        {
            ec.assign(errno, boost::system::system_category());
            ::close(fd);
            return -1;
        }
        size = st.st_size > 0 ? static_cast<std::uint64_t>(st.st_size) : 0;
        ec.clear();
        return fd;
    }

    /// 线程池上执行一次 pread 循环；只有首字节前就出错才置 ec。
    inline std::size_t
    pread_some(int fd, std::uint64_t offset, char* dest, std::size_t n, boost::system::error_code& ec) noexcept
    {
        std::size_t total = 0;
        while (total < n)
        {
            auto const r = ::pread(fd, dest + total, n - total, static_cast<off_t>(offset + total));
            if (r < 0)
            {
                if (errno == EINTR)
                {
                    continue;
                }
                if (total == 0)
                {
                    ec.assign(errno, boost::system::system_category());
                }
                break;
            }
            if (r == 0)
            {
                break;
            }
            total += static_cast<std::size_t>(r);
        }
        return total;
    }

    /// 把阻塞 pread 投递到共享线程池，完成后切回调用方执行器。
    inline net::awaitable<std::size_t>
    pread_on_pool(int fd, std::uint64_t offset, char* dest, std::size_t n, boost::system::error_code& ec)
    {
        auto const caller = co_await net::this_coro::executor;
        co_await net::post(file_io_executor(), net::use_awaitable);
        auto const total = pread_some(fd, offset, dest, n, ec);
        if (total > 0 && ec)
        {
            ec.clear();
        }
        co_await net::post(caller, net::use_awaitable);
        co_return total;
    }
#endif
} // namespace httplib::detail::file_io_detail
