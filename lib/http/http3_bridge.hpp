#pragma once
#include "httplib/forward.hpp"
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

struct ssl_ctx_st;

namespace httplib::http
{
    /// QUIC 时间戳基准（纳秒，steady_clock）；服务端/客户端与桥接器共用同一时钟。
    inline std::uint64_t
    http3_now_ns() noexcept
    {
        return static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
                .count());
    }

    class request_message;
    class response_message;

    /**
     * @brief ngtcp2 + nghttp3 会话的同步封装（服务端与客户端共用核心）。
     *
     * 只做 QUIC 数据报的收发、TLS 握手驱动、HTTP/3 帧编解码、流控归还与流
     * 生命周期转发，不拥有 UDP 套接字或协程；服务端与客户端各自派生 host 并
     * 负责定时器、传输层与请求/响应交换。所有调用都在连接所属执行器（服务端
     * 核线程 / 客户端 strand）上串行执行，因而内部不加锁。
     *
     * 对端发送的数据通过 @ref host::on_send_packet 交给宿主发送；收到完整数据报
     * 后调用 @ref receive()，随后由宿主调用 @ref flush() 发出待发数据。ngtcp2 /
     * nghttp3 / OpenSSL 类型只留在 .cpp 中。
     */
    class http3_bridge
    {
      public:
        /// 服务端源连接 ID 长度（短包头路由解析与 ngtcp2 示例一致）。
        static constexpr std::size_t server_cid_length = 18;

        /// 数据提供者约定：无数据可发返回此值，桥接器翻译成 nghttp3 的 WOULDBLOCK。
        static constexpr std::ptrdiff_t data_deferred = -508;
        /// 数据提供者的 EOF 标志位（与 NGHTTP3_DATA_FLAG_EOF 一致）。
        static constexpr std::uint32_t data_flag_eof = 0x01;

        /// HTTP/3 应用错误码（RFC 9114 §8.1）。
        static constexpr std::uint64_t no_error = 0x0100;
        static constexpr std::uint64_t general_protocol_error = 0x0101;
        static constexpr std::uint64_t internal_error = 0x0102;
        static constexpr std::uint64_t stream_creation_error = 0x0103;
        static constexpr std::uint64_t closed_critical_stream = 0x0104;
        static constexpr std::uint64_t frame_unexpected = 0x0105;
        static constexpr std::uint64_t frame_error = 0x0106;
        static constexpr std::uint64_t excessive_load = 0x0107;
        static constexpr std::uint64_t id_error = 0x0108;
        static constexpr std::uint64_t settings_error = 0x0109;
        static constexpr std::uint64_t missing_settings = 0x010a;
        static constexpr std::uint64_t request_rejected = 0x010b;
        static constexpr std::uint64_t request_cancelled = 0x010c;
        static constexpr std::uint64_t request_incomplete = 0x010d;
        static constexpr std::uint64_t message_error = 0x010e;
        static constexpr std::uint64_t connect_error = 0x010f;
        static constexpr std::uint64_t version_fallback = 0x0110;

        /// 会话角色：决定 ngtcp2 连接与 nghttp3 会话的创建方向。
        enum class role
        {
            server,
            client,
        };

        /// 回调宿主：服务端由 http3_session 实现，客户端由 http3_frontend 实现。
        class host
        {
          public:
            virtual ~host() = default;

            /// 发送一个完整的 UDP 数据报给对端。
            virtual void on_send_packet(unsigned char const* data, std::size_t len) = 0;
            /// TLS/QUIC 握手完成且 HTTP/3 会话就绪。
            virtual void on_handshake_complete() = 0;
            /// 收到一个新的 HEADERS 块；trailers 为真表示已有流上的后续头块。
            virtual void on_headers_begin(std::int64_t stream_id, bool trailers) = 0;
            /// 收到一个头字段。
            virtual void on_header(std::int64_t stream_id, std::string_view name, std::string_view value, bool trailers)
                = 0;
            /// 一个 HEADERS 块接收完成；end_stream 表示该 HEADERS 带 FIN。
            virtual void on_headers_complete(std::int64_t stream_id, bool trailers, bool end_stream) = 0;
            /// 收到 DATA 负载分块。
            virtual void on_data(std::int64_t stream_id, unsigned char const* data, std::size_t len) = 0;
            /// 流接收方向结束（收到 FIN）。
            virtual void on_end_stream(std::int64_t stream_id) = 0;
            /// 流被完全关闭（两个方向都结束）；error_code 为 0 表示正常关闭。
            virtual void on_stream_close(std::int64_t stream_id, std::uint64_t error_code) = 0;
            /// 对端发送 RESET_STREAM（中止了其发送方向）。
            virtual void on_stream_reset(std::int64_t stream_id, std::uint64_t error_code) = 0;
            /// 对端发送 STOP_SENDING（要求本端停止发送）。
            virtual void on_stream_stop_sending(std::int64_t stream_id, std::uint64_t error_code) = 0;
            /// 零拷贝读取流发送方向的数据：成功时 @p data 与 @p owner 返回有效负载与其生命周期租约，
            /// 返回值是可用字节数；暂无数据返回 data_deferred；EOF 时置 data_flag_eof。
            virtual std::ptrdiff_t on_read_stream_data_direct(std::int64_t stream_id,
                                                              unsigned char const** data,
                                                              std::size_t length,
                                                              std::uint32_t* flags,
                                                              std::shared_ptr<void>& owner)
                = 0;
            /// 从数据提供者取出并已交给 HTTP/3 帧队列、尚未写入 QUIC 数据包的负载字节数。
            virtual void on_direct_bytes_queued(std::int64_t stream_id, std::size_t len) = 0;
            /// 上述排队负载中已写入 QUIC 数据包（交给传输序列化）的字节数。
            virtual void on_direct_bytes_written(std::int64_t stream_id, std::size_t len) = 0;
            /// 本端已发送的流数据被对端确认（len 为新确认的字节数）。
            virtual void on_stream_data_acked(std::int64_t stream_id, std::size_t len) = 0;
            /// 新增/移除一个本端连接 ID（用于服务端数据报路由）。
            virtual void
            on_add_connection_id(unsigned char const* /*cid*/, std::size_t /*len*/)
            {
            }
            virtual void
            on_remove_connection_id(unsigned char const* /*cid*/, std::size_t /*len*/)
            {
            }
            /// 连接已终止（致命错误、空闲关闭或被对端关闭），宿主应回收会话。
            virtual void on_connection_closed() = 0;
        };

        http3_bridge(role r, host& owner) noexcept;
        ~http3_bridge();

        http3_bridge(http3_bridge const&) = delete;
        http3_bridge& operator=(http3_bridge const&) = delete;

        /// 从 UDP 数据报中提取目标连接 ID（短包头按 @ref server_cid_length 解析）；
        /// 解析失败返回空串。
        static std::string datagram_dcid(unsigned char const* data, std::size_t len) noexcept;

        /// 数据报是否是可接受的新连接 Initial（版本受支持且为首个 Initial 包）。
        static bool is_acceptable_initial(unsigned char const* data, std::size_t len) noexcept;

        /// 是否初始化成功。
        bool
        initialized() const noexcept
        {
            return conn_ != nullptr;
        }

        /**
         * @brief 以客户端首个 Initial 数据报初始化服务端连接。
         * @param ssl_ctx 服务端 QUIC 用 SSL_CTX（TLS 1.3、ALPN h3、证书已配置）。
         * @param initial_packet 客户端首个 Initial 数据报。
         * @param local_addr 本端地址（sockaddr）。
         * @param remote_addr 对端地址（sockaddr）。
         * @param retry_odcid 携带 Retry token 且校验通过时，从 token 中还原的原始
         *                    DCID（ODCID）字节；为 nullptr 表示本次连接未经过 Retry。
         * @param retry_odcid_len @p retry_odcid 的字节长度。
         * @return 成功返回 true；非可接受的 Initial 或内存不足返回 false。
         */
        bool init_server(ssl_ctx_st* ssl_ctx,
                         unsigned char const* initial_packet,
                         std::size_t initial_length,
                         void const* local_addr,
                         std::size_t local_addr_len,
                         void const* remote_addr,
                         std::size_t remote_addr_len,
                         unsigned char const* retry_odcid = nullptr,
                         std::size_t retry_odcid_len = 0) noexcept;

        /// Initial 包是否未携带 Retry token（需要服务端先回 Retry 包完成地址验证）。
        static bool needs_retry(unsigned char const* data, std::size_t len) noexcept;
        /**
         * @brief 生成 Retry token 并写出 Retry 包（无状态，token 用进程内随机密钥）。
         * @param out 输出缓冲；成功时填充完整 Retry 包字节。
         * @return 成功返回 true；Initial 不可解析或 token 生成失败返回 false。
         */
        static bool write_retry(std::vector<unsigned char>& out,
                                unsigned char const* data,
                                std::size_t len,
                                void const* remote_addr,
                                std::size_t remote_len) noexcept;
        /**
         * @brief 校验 Initial 携带的 Retry token，成功时输出 ODCID 字节。
         * @return token 有效返回 true；无效/过期/不可读返回 false。
         */
        static bool verify_retry(std::vector<unsigned char>& odcid,
                                 unsigned char const* data,
                                 std::size_t len,
                                 void const* remote_addr,
                                 std::size_t remote_len) noexcept;
        /// 对携带无效 token 的 Initial 写无状态连接关闭包（错误码 invalid_token）。
        static bool write_stateless_connection_close(std::vector<unsigned char>& out,
                                                     unsigned char const* data,
                                                     std::size_t len) noexcept;

        /**
         * @brief 初始化客户端连接。
         * @param ssl_ctx 客户端 QUIC 用 SSL_CTX（证书校验已配置）。
         * @param server_name SNI 主机名。
         * @param local_addr 本端地址（sockaddr）。
         * @param remote_addr 对端地址（sockaddr）。
         */
        bool init_client(ssl_ctx_st* ssl_ctx,
                         std::string_view server_name,
                         void const* local_addr,
                         std::size_t local_addr_len,
                         void const* remote_addr,
                         std::size_t remote_addr_len) noexcept;

        /// 处理一个来自对端的 UDP 数据报；返回 false 表示连接进入致命/终止状态。
        bool receive(unsigned char const* data, std::size_t len, std::uint64_t ts) noexcept;

        /// 驱动 nghttp3/ngtcp2 写出当前所有待发包（经 host::on_send_packet 发送）。
        void flush(std::uint64_t ts) noexcept;

        /// 下一个需要处理定时器的时刻（纳秒）；无定时器时返回最大值。
        std::uint64_t next_expiry() const noexcept;

        /// 处理到期定时器；返回 false 表示连接应关闭（空闲关闭或错误）。
        bool handle_expiry(std::uint64_t ts) noexcept;

        /// 是否已因致命错误/关闭而失效。
        bool
        dead() const noexcept
        {
            return fatal_ || conn_ == nullptr;
        }

        /// QUIC/TLS 握手是否已完成。
        bool
        handshake_complete() const noexcept
        {
            return handshake_complete_;
        }

        /// HTTP/3 会话（控制流/QPACK 流）是否已建立，可提交请求/响应。
        bool
        http_ready() const noexcept
        {
            return httpconn_ != nullptr;
        }

        /// 是否处于 closing/draining 周期。
        bool is_closing() const noexcept;

        /// 发送 CONNECTION_CLOSE 并标记连接失效。
        void close_connection(std::uint64_t ts, std::uint64_t error_code) noexcept;

        /// 打开一条新的客户端双向流；失败返回负值。
        std::int64_t open_bidi_stream() noexcept;

        /// 提交客户端请求头；end_stream_with_headers 为真时不带请求体。
        bool submit_request(std::int64_t stream_id,
                            request_message const& msg,
                            std::string_view scheme,
                            std::string_view authority,
                            bool end_stream_with_headers) noexcept;

        /// 提交服务端响应头；msg 中的逐跳头会按 RFC 9114 过滤。
        bool submit_response(std::int64_t stream_id,
                             response_message const& msg,
                             bool end_stream_with_headers) noexcept;

        /// 提交 1xx 信息响应头。
        bool submit_informational(std::int64_t stream_id, response_message const& msg) noexcept;

        /// 提交仅含 :status 的空响应（用于协议级拒绝）。
        bool submit_status_only(std::int64_t stream_id, unsigned int status_code) noexcept;

        /// 恢复此前返回 data_deferred 的流发送方向。
        bool resume_stream(std::int64_t stream_id) noexcept;

        /// 告知库应用已消费 n 字节接收数据（流级与连接级窗口同时更新）。
        bool consume_stream_data(std::int64_t stream_id, std::size_t n) noexcept;

        /// 仅归还连接级接收窗口（流已关闭或数据被丢弃时用）。
        bool consume_connection_data(std::size_t n) noexcept;

        /// 中止流的发送方向（发送 RESET_STREAM）。
        bool reset_stream(std::int64_t stream_id, std::uint64_t error_code) noexcept;

        /// 要求对端停止发送（发送 STOP_SENDING）。
        bool stop_sending(std::int64_t stream_id, std::uint64_t error_code) noexcept;

        /// 本端所有未退役的源连接 ID（用于服务端路由注册）。
        std::vector<std::string> local_cids() const noexcept;

        /// 客户端首个 Initial 的原始目标连接 ID（服务端路由键）。
        std::string client_initial_dcid() const noexcept;

        // ---- 内部回调入口（定义在 .cpp，仅供静态 C 回调转发到 host）----
        void hook_send_packet(unsigned char const* data, std::size_t len);
        void hook_handshake_complete();
        void hook_headers_begin(std::int64_t stream_id, bool trailers);
        void hook_header(std::int64_t stream_id, std::string_view name, std::string_view value, bool trailers);
        void hook_headers_complete(std::int64_t stream_id, bool trailers, bool end_stream);
        void hook_data(std::int64_t stream_id, unsigned char const* data, std::size_t len);
        void hook_end_stream(std::int64_t stream_id);
        void hook_stream_close(std::int64_t stream_id, std::uint64_t error_code);
        void hook_stream_reset(std::int64_t stream_id, std::uint64_t error_code);
        void hook_stream_stop_sending(std::int64_t stream_id, std::uint64_t error_code);
        void hook_stream_data_acked(std::int64_t stream_id, std::size_t len);
        void hook_add_connection_id(unsigned char const* cid, std::size_t len);
        void hook_remove_connection_id(unsigned char const* cid, std::size_t len);
        void hook_connection_closed();
        /// 内部：nghttp3 数据提供者入口；经 host 取直接视图并记录生命周期租约。
        std::ptrdiff_t hook_read_stream_data_direct(std::int64_t stream_id,
                                                    unsigned char const** data,
                                                    std::size_t length,
                                                    std::uint32_t* flags,
                                                    std::shared_ptr<void>& owner) noexcept;
        void hook_direct_bytes_queued(std::int64_t stream_id, std::size_t len);
        void hook_direct_bytes_written(std::int64_t stream_id, std::size_t len);
        /// 内部：建立 HTTP/3 控制流/QPACK 流；握手就绪回调调用。
        bool hook_setup_http();

        /// 内部：每条流待确认的直接负载段；地址在确认/流关闭前保持稳定。
        struct tx_state;
        struct impl;

      private:
        bool init_common(ssl_ctx_st* ssl_ctx,
                         void const* local_addr,
                         std::size_t local_addr_len,
                         void const* remote_addr,
                         std::size_t remote_addr_len,
                         bool server) noexcept;
        bool setup_http() noexcept;
        bool read_packet(unsigned char const* data, std::size_t len, std::uint64_t ts) noexcept;
        bool write_connection_close(std::uint64_t ts) noexcept;
        void mark_dead() noexcept;

      private:
        host* owner_ = nullptr;
        role role_ = role::client;
        impl* impl_ = nullptr;
        void* conn_ = nullptr;
        void* httpconn_ = nullptr;
        void* ossl_ctx_ = nullptr;
        bool handshake_complete_ = false;
        bool handshake_notified_ = false;
        bool fatal_ = false;
        bool closed_ = false;
        bool in_draining_ = false;
        bool in_closing_ = false;
    };
} // namespace httplib::http
