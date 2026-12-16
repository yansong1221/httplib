#pragma once
#include <array>
#include <cstddef>
#include <memory_resource>

namespace httplib::detail
{
    /** 请求级单调 arena。

        由 session 持有并在每个 HTTP 请求开始前 reset()，供请求生命周期内的
        纯内部容器/对象分配使用；不能在请求结束后继续被引用。
        不加锁：只在连接 strand 上访问，符合 request/response 的线程模型契约。
    */
    class request_arena
    {
      public:
        static constexpr std::size_t initial_buffer_size = 1024;

        request_arena() : resource_(buffer_.data(), buffer_.size()) {}

        request_arena(request_arena const&) = delete;
        request_arena& operator=(request_arena const&) = delete;
        request_arena(request_arena&&) = delete;
        request_arena& operator=(request_arena&&) = delete;

        std::pmr::memory_resource*
        resource() noexcept
        {
            return &resource_;
        }

        /// 释放上一次请求从上游申请的内存，复用内联初始缓冲。
        void
        reset()
        {
            resource_.release();
        }

      private:
        // 内联缓冲不需要清零：monotonic_buffer_resource 只往其中写入分配结果。
        std::array<std::byte, initial_buffer_size> buffer_;
        std::pmr::monotonic_buffer_resource resource_;
    };
} // namespace httplib::detail
