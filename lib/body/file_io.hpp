#pragma once
#include "httplib/forward.hpp"
#include "httplib/fs.hpp"
#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/awaitable.hpp>
#include <boost/system/error_code.hpp>
#include <cstddef>
#include <cstdint>
#include <memory>

namespace httplib::detail
{
    /**
     * @brief 进程级共享的阻塞文件 I/O 执行器。
     *
     * POSIX 上没有可用的原生异步文件后端时（未启用 io_uring，或内核/运行环境不支持），
     * 文件读取投递到本执行器执行 @c pread，避免阻塞调用方的 io_context 线程。
     * 首次使用时构造，进程退出时随静态对象析构并 join。
     *
     * @return 共享线程池的任意执行器。
     */
    net::any_io_executor file_io_executor();

    /// 文件读取器：按平台选择原生异步 I/O，句柄随对象关闭。
    ///
    /// - Windows：自开 @c CreateFileW（@c FILE_SHARE_DELETE 允许响应在途时原子替换路径），
    ///   以 @c random_access_file 经 IOCP 异步读取。
    /// - Linux + @c HTTPLIB_ENABLED_IO_URING：以 @c random_access_file 经 io_uring 异步读取；
    ///   运行期不可用时永久回退到线程池。
    /// - 其它 POSIX：线程池 + @c pread。
    ///
    /// 对象只在所属连接的 strand 上使用；每个请求各持一个实例，读完或出错立即 @ref close，
    /// 不跨请求复用句柄。
    class file_reader
    {
      public:
        /// @param path 文件路径；实际打开由 @ref open 完成。
        explicit file_reader(fs::path path);
        ~file_reader();

        file_reader(file_reader&&) noexcept;
        file_reader& operator=(file_reader&&) noexcept;
        file_reader(file_reader const&) = delete;
        file_reader& operator=(file_reader const&) = delete;

        /// 同步打开文件并读取大小，不抛异常。
        /// @param ec 失败时置为系统错误码。
        /// @return 打开成功返回 @c true；失败返回 @c false（且 @p ec 非零）。
        bool open(boost::system::error_code& ec);

        /// @return 当前是否持有已打开的文件句柄。
        bool is_open() const noexcept;

        /// @return 文件字节数；未打开时为 0。
        std::uint64_t size() const noexcept;

        /// 立即关闭底层句柄（幂等）。读完或出错后调用，别让句柄继续占用文件。
        void close() noexcept;

        /// 从绝对偏移 @p offset 读取最多 @p n 字节到 @p dest。
        ///
        /// 在调用方执行器上完成，不阻塞该执行器线程；返回读取字节数，0 表示到达文件末尾。
        /// 调用期间本对象须保持存活。
        ///
        /// @param offset 起始偏移。
        /// @param dest 目标缓冲。
        /// @param n 期望字节数。
        /// @param ec 出错时置为错误码（读到部分数据后再出错时，先返回已读字节，下次读取再报错）。
        /// @return 实际读到的字节数。
        net::awaitable<std::size_t> async_read_at(std::uint64_t offset,
                                                  char* dest,
                                                  std::size_t n,
                                                  boost::system::error_code& ec);

      private:
        struct impl;
        std::unique_ptr<impl> impl_;
    };
} // namespace httplib::detail
