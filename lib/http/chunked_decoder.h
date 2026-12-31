#pragma once
#include "http/error.h"
#include <boost/system/error_code.hpp>
#include <cstddef>
#include <cstdint>

namespace httplib::http
{
    /// 流式 chunked 解码器：从原始分帧字节中解出 payload，写入调用方目标缓冲。
    /// 输入保持不变，可跨任意 TCP 分片推进；解析到终止块（含 trailer）即停止，
    /// 终止块之后的字节留给调用方（下一个管道化请求或响应）。
    class chunked_decoder
    {
      public:
        struct result
        {
            std::size_t consumed = 0;
            std::size_t produced = 0;
        };

        chunked_decoder() = default;
        ~chunked_decoder() = default;
        chunked_decoder(chunked_decoder const&) = delete;
        chunked_decoder& operator=(chunked_decoder const&) = delete;
        chunked_decoder(chunked_decoder&&) noexcept = default;
        chunked_decoder& operator=(chunked_decoder&&) noexcept = default;

        void reset() noexcept;

        bool
        done() const noexcept
        {
            return state_ == state::done;
        }

        /// 喂入 chunked 原始字节，把解帧后的负载写入 out。
        /// 调用方保证 len <= out_capacity，且 out_capacity 足够容纳本次产出。
        result feed(char const* data,
                    std::size_t len,
                    char* out,
                    std::size_t out_capacity,
                    std::uint64_t& body_bytes,
                    std::uint64_t body_limit,
                    boost::system::error_code& ec);

      private:
        enum class state
        {
            size_start,
            size_hex,
            size_ext,
            size_lf,
            data,
            data_cr,
            data_lf,
            trailer_start,
            trailer_lf,
            trailer_line,
            done,
        };

        state state_ = state::size_start;
        std::uint64_t chunk_size_ = 0;
        std::uint64_t remaining_ = 0;
    };
} // namespace httplib::http
