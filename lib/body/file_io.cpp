#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#endif

#include "body/file_io.hpp"
#include <algorithm>
#include <atomic>
#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/buffer.hpp>
#include <boost/asio/error.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/redirect_error.hpp>
#include <boost/asio/this_coro.hpp>
#include <boost/asio/thread_pool.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <cstddef>
#include <memory>
#include <thread>
#include <utility>

#if defined(_WIN32)
#include <boost/asio/random_access_file.hpp>
#include <windows.h>
#elif defined(HTTPLIB_ENABLED_IO_URING) && defined(BOOST_ASIO_HAS_IO_URING)
#include <boost/asio/random_access_file.hpp>
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#define HTTPLIB_USE_IO_URING 1
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace httplib::detail
{
    namespace
    {
        class file_io_pool
        {
          public:
            static file_io_pool&
            instance()
            {
                static file_io_pool holder;
                return holder;
            }

            net::any_io_executor
            executor() noexcept
            {
                return pool_.get_executor();
            }

          private:
            file_io_pool() : pool_(worker_count()) {}

            static std::size_t
            worker_count()
            {
                unsigned const hw = std::thread::hardware_concurrency();
                // 上限 8：为网络 I/O 线程留出余量，避免大核数机器上创建过多空闲线程。
                return std::clamp<std::size_t>(hw == 0 ? 1u : hw, 1u, 8u);
            }

            net::thread_pool pool_;
        };

#if defined(HTTPLIB_USE_IO_URING)
        // ring 初始化失败（容器 seccomp、kernel.io_uring_disabled、memlock 限制）后
        // 进程内不再尝试 io_uring，所有文件读改走线程池回退。
        std::atomic<bool> io_uring_unavailable { false };
#endif

#if !defined(_WIN32)
        /// 线程池上执行一次 pread 循环；只有首字节前就出错才置 ec，读到部分数据后
        /// 出错留给下一次读取报告，与同步流的短读语义一致。
        std::size_t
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
#endif
    } // namespace

    struct file_reader::impl
    {
        explicit impl(fs::path p) : path(std::move(p)) {}

        /// 读 n 字节，返回实际读取的字节数。
        net::awaitable<std::size_t> async_read_at(std::uint64_t offset,
                                                  char* dest,
                                                  std::size_t n,
                                                  boost::system::error_code& ec);

        fs::path path;
        std::uint64_t size = 0;

#if defined(_WIN32)
        HANDLE handle = INVALID_HANDLE_VALUE;
        std::unique_ptr<net::random_access_file> file;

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
#else
        int fd = -1;
#if defined(HTTPLIB_USE_IO_URING)
        std::unique_ptr<net::random_access_file> file;
#endif

        bool
        is_open() const noexcept
        {
#if defined(HTTPLIB_USE_IO_URING)
            if (file)
            {
                return true;
            }
#endif
            return fd >= 0;
        }

        void
        close() noexcept
        {
#if defined(HTTPLIB_USE_IO_URING)
            file.reset();
#endif
            if (fd >= 0)
            {
                ::close(fd);
                fd = -1;
            }
            size = 0;
        }

        bool
        open(boost::system::error_code& ec)
        {
            close();
            int flags = O_RDONLY;
#if defined(O_CLOEXEC)
            flags |= O_CLOEXEC;
#endif
            int const new_fd = ::open(path.c_str(), flags);
            if (new_fd < 0)
            {
                ec.assign(errno, boost::system::system_category());
                return false;
            }
            struct stat st {};
            if (::fstat(new_fd, &st) != 0)
            {
                ec.assign(errno, boost::system::system_category());
                ::close(new_fd);
                return false;
            }
            fd = new_fd;
            size = st.st_size > 0 ? static_cast<std::uint64_t>(st.st_size) : 0;
            ec.clear();
            return true;
        }
#endif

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
            // 已经读到部分数据时先返回该段，错误留给下一次读取报告。
            if (total > 0 && ec)
            {
                ec.clear();
            }
            co_return total;
        }
    };

    net::awaitable<std::size_t>
    file_reader::impl::async_read_at(std::uint64_t offset, char* dest, std::size_t n, boost::system::error_code& ec)
    {
        ec.clear();
        if (n == 0)
        {
            co_return 0;
        }
#if defined(_WIN32)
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
        co_return co_await async_read_with(*file, offset, dest, n, ec);
#else
#if defined(HTTPLIB_USE_IO_URING)
        if (!file && fd >= 0 && !io_uring_unavailable.load(std::memory_order_relaxed))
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
                io_uring_unavailable.store(true, std::memory_order_relaxed);
                file.reset();
            }
        }
        if (file)
        {
            co_return co_await async_read_with(*file, offset, dest, n, ec);
        }
#endif
        if (fd < 0)
        {
            ec = boost::asio::error::bad_descriptor;
            co_return 0;
        }
        // 在共享线程池上执行阻塞 pread，完成后切回调用方执行器。
        auto const caller = co_await net::this_coro::executor;
        co_await net::post(file_io_executor(), net::use_awaitable);
        auto const total = pread_some(fd, offset, dest, n, ec);
        co_await net::post(caller, net::use_awaitable);
        co_return total;
#endif
    }

    file_reader::file_reader(fs::path path) : impl_(std::make_unique<impl>(std::move(path))) {}

    file_reader::~file_reader() = default;

    file_reader::file_reader(file_reader&&) noexcept = default;

    file_reader& file_reader::operator=(file_reader&&) noexcept = default;

    bool
    file_reader::open(boost::system::error_code& ec)
    {
        if (!impl_)
        {
            ec = boost::asio::error::bad_descriptor;
            return false;
        }
        return impl_->open(ec);
    }

    bool
    file_reader::is_open() const noexcept
    {
        return impl_ && impl_->is_open();
    }

    std::uint64_t
    file_reader::size() const noexcept
    {
        return impl_ ? impl_->size : 0;
    }

    void
    file_reader::close() noexcept
    {
        if (impl_)
        {
            impl_->close();
        }
    }

    net::awaitable<std::size_t>
    file_reader::async_read_at(std::uint64_t offset, char* dest, std::size_t n, boost::system::error_code& ec)
    {
        if (!impl_)
        {
            ec = boost::asio::error::bad_descriptor;
            co_return 0;
        }
        co_return co_await impl_->async_read_at(offset, dest, n, ec);
    }

    net::any_io_executor
    file_io_executor()
    {
        return file_io_pool::instance().executor();
    }
} // namespace httplib::detail
