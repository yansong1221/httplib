#pragma once
#include "httplib/forward.hpp"
#include <boost/asio/buffer.hpp>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

struct nghttp2_session;
struct nghttp2_session_callbacks;

namespace httplib::http
{
    class response_message;
}

namespace httplib::server
{
    class http2_bridge;

    /**
     * @brief nghttp2 服务端会话的同步封装（帧收发、流控与 HTTP/2 语义）。
     *
     * 不拥有传输层或协程，只做同步的 receive / serialize 与提交操作，并把
     * nghttp2 回调转发给 @ref host。所有调用都在连接所属核线程上串行执行，
     * 因而内部不加锁；host 负责流生命周期、业务分发与真正的 socket I/O。
     */
    class http2_bridge
    {
      public:
        /// 响应数据提供者约定：无数据可发返回此值，桥接器翻译成 nghttp2 的 deferred。
        static constexpr std::ptrdiff_t data_deferred = -508;
        /// 响应数据提供者的 EOF 标志位（与 NGHTTP2_DATA_FLAG_EOF 一致）。
        static constexpr std::uint32_t data_flag_eof = 0x01;

        /// 回调宿主：由 http2_session 实现。
        class host
        {
          public:
            virtual ~host() = default;

            /// 新 HEADERS 块开始（trailers 为真表示已有流上的 trailing HEADERS）。
            virtual void on_headers_begin(std::int32_t stream_id, bool trailers) = 0;
            /// 收到一个头字段。
            virtual void on_header(std::int32_t stream_id, std::string_view name, std::string_view value, bool trailers)
                = 0;
            /// HEADERS 块接收完成；end_stream 表示该 HEADERS 带 END_STREAM。
            virtual void on_headers_complete(std::int32_t stream_id, bool trailers, bool end_stream) = 0;
            /// 收到 DATA 负载分块。
            virtual void on_data(std::int32_t stream_id, unsigned char const* data, std::size_t len) = 0;
            /// DATA 帧携带 END_STREAM，请求方向结束。
            virtual void on_end_stream(std::int32_t stream_id) = 0;
            /// 流被关闭（正常结束或任一方向 RST_STREAM）；error_code 为 0 表示正常关闭。
            virtual void on_stream_close(std::int32_t stream_id, std::uint32_t error_code) = 0;
            /// 读取响应体数据到 buf：返回写入字节数，或 data_deferred；EOF 时置 data_flag_eof。
            virtual std::ptrdiff_t on_read_response_data(std::int32_t stream_id,
                                                         unsigned char* buf,
                                                         std::size_t length,
                                                         std::uint32_t* flags)
                = 0;
        };

        explicit http2_bridge(host& owner) noexcept;
        ~http2_bridge();

        http2_bridge(http2_bridge const&) = delete;
        http2_bridge& operator=(http2_bridge const&) = delete;

        /// 是否初始化成功。
        bool
        initialized() const noexcept
        {
            return session_ != nullptr;
        }

        /// 处理来自对端的字节；返回 false 表示会话进入致命错误（调用方应关闭连接）。
        bool receive(net::const_buffer input) noexcept;

        /// 序列化当前所有待发帧并追加到 out；返回追加的字节数。
        std::size_t serialize(std::string& out) noexcept;

        /// 会话是否已因致命错误失效。
        bool
        dead() const noexcept
        {
            return fatal_;
        }

        /// 提交响应 HEADERS（msg 中的逐跳头会按 RFC 9113 过滤）。
        /// end_stream_with_headers 为真时 HEADERS 直接带 END_STREAM（无响应体的响应/HEAD）。
        bool submit_response(std::int32_t stream_id,
                             httplib::http::response_message const& msg,
                             bool end_stream_with_headers) noexcept;
        /// 提交 1xx 信息响应 HEADERS（不带 END_STREAM，不关闭发送方向）。
        bool submit_informational(std::int32_t stream_id, httplib::http::response_message const& msg) noexcept;
        /// 提交仅含 :status 的空响应（用于协议级拒绝，如 400/431）。
        bool submit_status_only(std::int32_t stream_id, unsigned int status_code) noexcept;

        /// 恢复此前返回 data_deferred 的响应体 DATA 帧。
        bool resume_data(std::int32_t stream_id) noexcept;
        /// 告知库应用已消费 n 字节请求体（流级与连接级窗口同时更新）。
        bool consume_data(std::int32_t stream_id, std::size_t n) noexcept;
        /// 仅归还连接级接收窗口（流已关闭时丢弃已缓冲字节用）。
        bool consume_connection_data(std::size_t n) noexcept;

        /// 提交 RST_STREAM。
        bool submit_rst(std::int32_t stream_id, std::uint32_t error_code) noexcept;
        /// 提交 GOAWAY 并进入优雅关闭。
        bool submit_goaway() noexcept;

        /// 最近一次接收到的流的编号（GOAWAY 的 last_stream_id 语义）。
        std::int32_t last_stream_id() const noexcept;

        static constexpr std::uint32_t no_error = 0;
        static constexpr std::uint32_t protocol_error = 1;
        static constexpr std::uint32_t internal_error = 2;
        static constexpr std::uint32_t refused_stream = 7;
        static constexpr std::uint32_t cancel = 8;
        static constexpr std::uint32_t enhance_your_calm = 11;

        // ---- 内部回调入口（定义在 .cpp，仅供静态 C 回调转发到 host）----
        void owner_hook_begin_headers(std::int32_t stream_id, bool trailers);
        void owner_hook_header(std::int32_t stream_id, std::string_view name, std::string_view value, bool trailers);
        void owner_hook_headers_complete(std::int32_t stream_id, bool trailers, bool end_stream);
        void owner_hook_data(std::int32_t stream_id, unsigned char const* data, std::size_t len);
        void owner_hook_end_stream(std::int32_t stream_id);
        void owner_hook_stream_close(std::int32_t stream_id, std::uint32_t error_code);
        std::ptrdiff_t owner_hook_read_response_data(std::int32_t stream_id,
                                                     unsigned char* buf,
                                                     std::size_t length,
                                                     std::uint32_t* flags);

      private:
        host* owner_ = nullptr;
        nghttp2_session* session_ = nullptr;
        nghttp2_session_callbacks* callbacks_ = nullptr;
        bool fatal_ = false;
    };
} // namespace httplib::server
