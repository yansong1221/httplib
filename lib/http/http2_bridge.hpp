#pragma once
#include "httplib/forward.hpp"
#include <boost/asio/buffer.hpp>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

struct nghttp2_session;
struct nghttp2_session_callbacks;

namespace httplib::http
{
    class request_message;
    class response_message;

    /**
     * @brief nghttp2 会话的同步封装（服务端与客户端共用核心）。
     *
     * 只做同步的 receive / serialize、流控归还、RST/GOAWAY 与回调转发，不拥有
     * 传输层或协程；服务端与客户端各自派生并补充提交请求/响应的方法。所有调用
     * 都在连接所属执行器（服务端核线程 / 客户端 strand）上串行执行，因而内部不加锁。
     *
     * 服务端与客户端的差异仅在会话角色（server / client 创建函数）与提交方向，
     * 由 @ref role 与派生类的提交方法表达；nghttp2 类型只留在 .cpp 中。
     */
    class http2_bridge
    {
      public:
        /// 数据提供者约定：无数据可发返回此值，桥接器翻译成 nghttp2 的 deferred。
        static constexpr std::ptrdiff_t data_deferred = -508;
        /// 数据提供者的 EOF 标志位（与 NGHTTP2_DATA_FLAG_EOF 一致）。
        static constexpr std::uint32_t data_flag_eof = 0x01;

        static constexpr std::uint32_t no_error = 0;
        static constexpr std::uint32_t protocol_error = 1;
        static constexpr std::uint32_t internal_error = 2;
        static constexpr std::uint32_t refused_stream = 7;
        static constexpr std::uint32_t cancel = 8;
        static constexpr std::uint32_t enhance_your_calm = 11;

        /// 会话角色：决定 nghttp2 会话的创建方向。
        enum class role
        {
            server,
            client,
        };

        /// 回调宿主：服务端由 http2_session 实现，客户端由 http2_frontend 实现。
        class host
        {
          public:
            virtual ~host() = default;

            /// 收到一个新的 HEADERS 块；trailers 为真表示已有流上的后续头块。
            virtual void on_headers_begin(std::int32_t stream_id, bool trailers) = 0;
            /// 收到一个头字段。
            virtual void on_header(std::int32_t stream_id, std::string_view name, std::string_view value, bool trailers)
                = 0;
            /// 一个 HEADERS 块接收完成；end_stream 表示该 HEADERS 带 END_STREAM。
            virtual void on_headers_complete(std::int32_t stream_id, bool trailers, bool end_stream) = 0;
            /// 收到 DATA 负载分块。
            virtual void on_data(std::int32_t stream_id, unsigned char const* data, std::size_t len) = 0;
            /// DATA 帧携带 END_STREAM，该方向结束。
            virtual void on_end_stream(std::int32_t stream_id) = 0;
            /// 流被关闭（正常结束或任一方向 RST_STREAM）；error_code 为 0 表示正常关闭。
            virtual void on_stream_close(std::int32_t stream_id, std::uint32_t error_code) = 0;
            /// 读取流方向的数据（服务端读响应体 / 客户端读请求体）到 buf：
            /// 返回写入字节数，或 data_deferred；EOF 时置 data_flag_eof。
            virtual std::ptrdiff_t on_read_stream_data(std::int32_t stream_id,
                                                       unsigned char* buf,
                                                       std::size_t length,
                                                       std::uint32_t* flags)
                = 0;

            /// 是否启用直接 DATA 帧输出（NO_COPY）。启用后 nghttp2 不再把 body 复制到
            /// 其内部缓冲，而是经下方两个回调直接进入连接输出队列。
            virtual bool
            direct_data_enabled() const noexcept
            {
                return false;
            }

            /// 直接读取流方向数据：返回指针、可读上限内字节数与 EOF 标志；无数据返回
            /// data_deferred。返回的指针须保持有效直到 on_queued_data_frame 的整帧被消费；
            /// owner 接收对应段的生命周期租约，随 DATA 帧一起交给输出队列。
            virtual std::ptrdiff_t
            on_read_stream_data_direct(std::int32_t /*stream_id*/,
                                       unsigned char const** /*data*/,
                                       std::size_t /*length*/,
                                       std::uint32_t* /*flags*/,
                                       std::shared_ptr<void>& /*owner*/)
            {
                return data_deferred;
            }

            /// 追加协议控制字节（非 DATA 帧）到连接输出队列；返回 false 表示失败。
            virtual bool
            on_queued_control(unsigned char const* /*data*/, std::size_t /*length*/)
            {
                return false;
            }

            /// 追加一个完整 DATA 帧到连接输出队列。header 为 9 字节帧头，data 为 NO_COPY
            /// 返回的负载视图，owner 为该段的租约；调用时立即入队但不复制负载。
            /// 返回 false 表示失败。
            virtual bool
            on_queued_data_frame(unsigned char const* /*header*/,
                                 unsigned char const* /*data*/,
                                 std::size_t /*length*/,
                                 std::int32_t /*stream_id*/,
                                 bool /*end_stream*/,
                                 std::shared_ptr<void> /*owner*/)
            {
                return false;
            }
        };

        http2_bridge(role r, host& owner) noexcept;
        ~http2_bridge();

        http2_bridge(http2_bridge const&) = delete;
        http2_bridge& operator=(http2_bridge const&) = delete;

        /// 是否初始化成功。
        bool
        initialized() const noexcept
        {
            return session_ != nullptr;
        }

        /// 是否启用 NO_COPY 直接 DATA 帧输出（由宿主决定）。
        bool
        direct_data_enabled() const noexcept
        {
            return direct_data_;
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

        /// 恢复此前返回 data_deferred 的 DATA 帧。
        bool resume_data(std::int32_t stream_id) noexcept;
        /// 告知库应用已消费 n 字节接收数据（流级与连接级窗口同时更新）。
        bool consume_data(std::int32_t stream_id, std::size_t n) noexcept;
        /// 仅归还连接级接收窗口（流已关闭或数据被丢弃时用）。
        bool consume_connection_data(std::size_t n) noexcept;

        /// 提交 RST_STREAM。
        bool submit_rst(std::int32_t stream_id, std::uint32_t error_code) noexcept;
        /// 提交 GOAWAY 并进入优雅关闭。
        bool submit_goaway() noexcept;

        /// 最近一次接收到的流的编号（GOAWAY 的 last_stream_id 语义）。
        std::int32_t last_stream_id() const noexcept;

        // ---- 内部回调入口（定义在 .cpp，仅供静态 C 回调转发到 host）----
        void owner_hook_begin_headers(std::int32_t stream_id, bool trailers);
        void owner_hook_header(std::int32_t stream_id, std::string_view name, std::string_view value, bool trailers);
        void owner_hook_headers_complete(std::int32_t stream_id, bool trailers, bool end_stream);
        void owner_hook_data(std::int32_t stream_id, unsigned char const* data, std::size_t len);
        void owner_hook_end_stream(std::int32_t stream_id);
        void owner_hook_stream_close(std::int32_t stream_id, std::uint32_t error_code);
        std::ptrdiff_t owner_hook_read_stream_data(std::int32_t stream_id,
                                                   unsigned char* buf,
                                                   std::size_t length,
                                                   std::uint32_t* flags);
        std::ptrdiff_t owner_hook_read_stream_data_direct(std::int32_t stream_id,
                                                          unsigned char const** data,
                                                          std::size_t length,
                                                          std::uint32_t* flags,
                                                          std::shared_ptr<void>& owner);
        bool owner_hook_queue_data_frame(std::int32_t stream_id,
                                         unsigned char const* header,
                                         std::size_t length,
                                         bool end_stream);
        void set_pending_direct_data(std::int32_t stream_id,
                                     unsigned char const* data,
                                     std::size_t length,
                                     std::shared_ptr<void> owner) noexcept;

      protected:
        /// 提交请求 HEADERS 并返回分配的 stream id；失败返回负值。
        std::int32_t submit_request_headers(request_message const& msg,
                                            std::string_view scheme,
                                            std::string_view authority,
                                            bool end_stream_with_headers) noexcept;
        /// 提交响应 HEADERS（msg 中的逐跳头会按 RFC 9113 过滤）。
        bool submit_response_headers(std::int32_t stream_id,
                                     response_message const& msg,
                                     bool end_stream_with_headers) noexcept;
        /// 提交 1xx 信息响应 HEADERS（不带 END_STREAM，不关闭发送方向）。
        bool submit_informational_headers(std::int32_t stream_id, response_message const& msg) noexcept;
        /// 提交仅含 :status 的空响应（用于协议级拒绝，如 400/431）。
        bool submit_status_only_headers(std::int32_t stream_id, unsigned int status_code) noexcept;

      private:
        host* owner_ = nullptr;
        nghttp2_session* session_ = nullptr;
        nghttp2_session_callbacks* callbacks_ = nullptr;
        bool fatal_ = false;
        bool direct_data_ = false;
        unsigned char const* pending_direct_data_ = nullptr;
        std::size_t pending_direct_length_ = 0;
        std::int32_t pending_direct_stream_ = 0;
        std::shared_ptr<void> pending_direct_owner_;
        std::size_t serialized_bytes_ = 0;
    };
} // namespace httplib::http
