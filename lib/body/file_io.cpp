#include "body/file_io.hpp"
#include <algorithm>
#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/error.hpp>
#include <boost/asio/thread_pool.hpp>
#include <cstddef>
#include <memory>
#include <thread>
#include <utility>

#if defined(_WIN32)
#include "body/file_io_win.hpp"
#elif defined(BOOST_ASIO_HAS_FILE)
#include "body/file_io_uring.hpp"
#else
#include "body/file_io_posix.hpp"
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
    } // namespace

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
        ec.clear();
        if (!impl_)
        {
            ec = boost::asio::error::bad_descriptor;
            co_return 0;
        }
        if (n == 0)
        {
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
