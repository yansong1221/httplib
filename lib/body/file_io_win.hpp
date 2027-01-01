#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include "body/file_io.hpp"
#include "body/file_io_helpers.hpp"
#include <boost/asio/error.hpp>
#include <boost/asio/random_access_file.hpp>
#include <boost/asio/this_coro.hpp>
#include <boost/system/system_error.hpp>
#include <memory>
#include <utility>
#include <windows.h>

namespace httplib::detail
{
    /// Windows 后端：CreateFileW + random_access_file（IOCP）。
    struct file_reader::impl
    {
        explicit impl(fs::path p) : path(std::move(p)) {}

        bool
        open(boost::system::error_code& ec)
        {
            close();
            // FILE_SHARE_DELETE：响应在途时路径仍可被原子 rename 替换；旧句柄继续读旧内容。
            HANDLE h = ::CreateFileW(path.c_str(),
                                     GENERIC_READ,
                                     FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                     nullptr,
                                     OPEN_EXISTING,
                                     FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED,
                                     nullptr);
            if (h == INVALID_HANDLE_VALUE)
            {
                ec.assign(::GetLastError(), boost::system::system_category());
                return false;
            }
            LARGE_INTEGER file_size {};
            if (!::GetFileSizeEx(h, &file_size))
            {
                ec.assign(::GetLastError(), boost::system::system_category());
                ::CloseHandle(h);
                return false;
            }
            handle = h;
            size = file_size.QuadPart > 0 ? static_cast<std::uint64_t>(file_size.QuadPart) : 0;
            ec.clear();
            return true;
        }

        bool
        is_open() const noexcept
        {
            return handle != INVALID_HANDLE_VALUE || file != nullptr;
        }

        void
        close() noexcept
        {
            file.reset();
            if (handle != INVALID_HANDLE_VALUE)
            {
                ::CloseHandle(handle);
                handle = INVALID_HANDLE_VALUE;
            }
            size = 0;
        }

        net::awaitable<std::size_t>
        async_read_at(std::uint64_t offset, char* dest, std::size_t n, boost::system::error_code& ec)
        {
            if (!file)
            {
                if (handle == INVALID_HANDLE_VALUE)
                {
                    ec = boost::asio::error::bad_descriptor;
                    co_return 0;
                }
                auto const ex = co_await net::this_coro::executor;
                try
                {
                    auto opened = std::make_unique<net::random_access_file>(ex, handle);
                    // 构造成功即由 Asio 接管并负责关闭。
                    handle = INVALID_HANDLE_VALUE;
                    file = std::move(opened);
                }
                catch (boost::system::system_error const& e)
                {
                    ec = e.code();
                    co_return 0;
                }
            }
            co_return co_await file_io_detail::async_read_with(*file, offset, dest, n, ec);
        }

        fs::path path;
        std::uint64_t size = 0;
        HANDLE handle = INVALID_HANDLE_VALUE;
        std::unique_ptr<net::random_access_file> file;
    };
} // namespace httplib::detail
