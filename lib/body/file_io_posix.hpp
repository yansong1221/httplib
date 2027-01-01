#pragma once

#include "body/file_io.hpp"
#include "body/file_io_helpers.hpp"
#include <boost/asio/error.hpp>
#include <utility>

namespace httplib::detail
{
    /// 其它 POSIX 后端：线程池 + pread。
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
            return fd >= 0;
        }

        void
        close() noexcept
        {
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
    };
} // namespace httplib::detail
