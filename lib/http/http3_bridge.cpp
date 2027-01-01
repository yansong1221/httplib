#include "http/http3_bridge.hpp"
#include "http/message.h"
#include "http/nv_pairs.hpp"
#include <algorithm>
#include <array>
#include <cstring>
#include <deque>
#include <mutex>
#include <new>
#include <nghttp3/nghttp3.h>
#include <ngtcp2/ngtcp2.h>
#include <ngtcp2/ngtcp2_crypto.h>
#include <ngtcp2/ngtcp2_crypto_ossl.h>
#include <openssl/rand.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>
#include <string>
#include <unordered_map>
#include <vector>

namespace httplib::http
{
    namespace
    {
        static_assert(http3_bridge::data_flag_eof == NGHTTP3_DATA_FLAG_EOF);

        /// 服务端 QUIC 连接 ID 长度（与 ngtcp2 示例约定一致）。
        constexpr std::size_t server_cid_len = http3_bridge::server_cid_length;
        /// 客户端源连接 ID 长度。
        constexpr std::size_t client_scid_len = 17;
        /// 客户端首个 Initial 的目标连接 ID 长度（>= NGTCP2_MIN_INITIAL_DCIDLEN）。
        constexpr std::size_t client_dcid_len = 18;

        /// 零拷贝模式下单次交给 nghttp3 的负载上限；限制单条流的突发排队量。
        constexpr std::size_t direct_read_capacity = 64 * 1024;
        /// 单次写出的 UDP 数据报缓冲上限。
        constexpr std::size_t max_datagram_size = 1500;

        /// 流控与空闲超时默认值。
        constexpr std::uint64_t stream_window = 256 * 1024;
        constexpr std::uint64_t connection_window = 1024 * 1024;
        constexpr std::uint64_t max_bidi_streams = 100;
        constexpr std::uint64_t max_uni_streams = 16;
        constexpr ngtcp2_duration idle_timeout = 30 * NGTCP2_SECONDS;
        constexpr ngtcp2_duration handshake_timeout = 10 * NGTCP2_SECONDS;

        void
        rand_bytes(unsigned char* dest, std::size_t len)
        {
            if (RAND_bytes(dest, static_cast<int>(len)) != 1)
            {
                std::memset(dest, 0, len);
            }
        }

        void
        ngtcp2_rand_cb(std::uint8_t* dest, std::size_t destlen, ngtcp2_rand_ctx const* /*rand_ctx*/)
        {
            rand_bytes(dest, destlen);
        }

        nghttp3_nv
        make_nv(std::string_view name, std::string_view value) noexcept
        {
            return nghttp3_nv {
                const_cast<std::uint8_t*>(reinterpret_cast<std::uint8_t const*>(name.data())),
                const_cast<std::uint8_t*>(reinterpret_cast<std::uint8_t const*>(value.data())),
                name.size(),
                value.size(),
                NGHTTP3_NV_FLAG_NONE,
            };
        }

    } // namespace

    /// 单条流交给 nghttp3 的直接负载段。
    ///
    /// nghttp3 把这些 vec 作为 ALIEN 缓冲存入流 outq，并在 acked_stream_data 之后才释放；
    /// ngtcp2 又要求被 STREAM 帧覆盖的字节保持到 acknowledged/流关闭。因此 owner 必须一直
    /// 持有到 on_acked 掉出了该段，而 written 只用于回报“已交给传输序列化”的进度。
    struct http3_bridge::tx_state
    {
        struct direct_span
        {
            unsigned char const* data = nullptr;
            std::size_t len = 0;
            /// 已确认（acked_stream_data）的前缀字节数。
            std::size_t acked = 0;
            /// 已写入 QUIC 数据包的前缀字节数。
            std::size_t written = 0;
            std::shared_ptr<void> owner;
        };

        std::deque<direct_span> spans;
        /// spans 中下一个尚未完全写出的段下标（从队首计数）。
        std::size_t write_index = 0;

        void
        on_acked(std::size_t n) noexcept
        {
            while (n > 0 && !spans.empty())
            {
                auto& span = spans.front();
                auto const avail = span.len - span.acked;
                if (n >= avail)
                {
                    n -= avail;
                    spans.pop_front();
                    if (write_index > 0)
                    {
                        --write_index;
                    }
                }
                else
                {
                    span.acked += n;
                    n = 0;
                }
            }
            if (spans.empty())
            {
                write_index = 0;
            }
        }

        /// 标记 [base, base + len) 这段已写出的 vec 前缀；返回新写出的直接负载字节数。
        std::size_t
        on_written(unsigned char const* base, std::size_t len) noexcept
        {
            while (write_index < spans.size() && spans[write_index].written == spans[write_index].len)
            {
                ++write_index;
            }
            if (len == 0 || write_index >= spans.size())
            {
                return 0;
            }
            auto& span = spans[write_index];
            auto const next = span.data + span.written;
            if (base < next || base >= span.data + span.len)
            {
                return 0;
            }
            auto const end = (std::min)(span.data + span.len, base + len);
            auto const delta = static_cast<std::size_t>(end - next);
            span.written += delta;
            return delta;
        }
    };

    struct http3_bridge::impl
    {
        http3_bridge* self = nullptr;
        ngtcp2_conn* conn = nullptr;
        nghttp3_conn* httpconn = nullptr;
        ngtcp2_crypto_ossl_ctx* ossl_ctx = nullptr;
        SSL* ssl = nullptr;
        ngtcp2_crypto_conn_ref conn_ref {};
        ngtcp2_ccerr last_error {};
        ngtcp2_path_storage path {};
        ngtcp2_cid scid {};
        unsigned char static_secret[32] {};
        bool server = false;
        std::unordered_map<std::int64_t, tx_state> streams;
        std::array<unsigned char, max_datagram_size> txbuf {};
    };

    namespace
    {
        http3_bridge::impl*
        impl_of(void* user_data) noexcept
        {
            return static_cast<http3_bridge::impl*>(user_data);
        }

        // ---- ngtcp2 回调 ----

        int
        cb_get_new_connection_id(ngtcp2_conn* /*conn*/,
                                 ngtcp2_cid* cid,
                                 ngtcp2_stateless_reset_token* token,
                                 std::size_t cidlen,
                                 void* user_data)
        {
            auto* im = impl_of(user_data);
            if (RAND_bytes(cid->data, static_cast<int>(cidlen)) != 1)
            {
                return NGTCP2_ERR_CALLBACK_FAILURE;
            }
            cid->datalen = cidlen;
            if (ngtcp2_crypto_generate_stateless_reset_token(token->data,
                                                             im->static_secret,
                                                             sizeof(im->static_secret),
                                                             cid)
                != 0)
            {
                return NGTCP2_ERR_CALLBACK_FAILURE;
            }
            im->self->hook_add_connection_id(cid->data, cid->datalen);
            return 0;
        }

        int
        cb_remove_connection_id(ngtcp2_conn* /*conn*/, ngtcp2_cid const* cid, void* user_data)
        {
            impl_of(user_data)->self->hook_remove_connection_id(cid->data, cid->datalen);
            return 0;
        }

        int
        cb_handshake_completed(ngtcp2_conn* /*conn*/, void* user_data)
        {
            impl_of(user_data)->self->hook_handshake_complete();
            return 0;
        }

        int
        cb_recv_stream_data(ngtcp2_conn* conn,
                            std::uint32_t flags,
                            std::int64_t stream_id,
                            std::uint64_t /*offset*/,
                            std::uint8_t const* data,
                            std::size_t datalen,
                            void* user_data,
                            void* /*stream_user_data*/)
        {
            auto* im = impl_of(user_data);
            if (!im->httpconn)
            {
                return 0;
            }
            auto const rv = nghttp3_conn_read_stream2(im->httpconn,
                                                      stream_id,
                                                      data,
                                                      datalen,
                                                      (flags & NGTCP2_STREAM_DATA_FLAG_FIN) != 0,
                                                      ngtcp2_conn_get_timestamp(conn));
            if (rv < 0)
            {
                ngtcp2_ccerr_set_application_error(&im->last_error,
                                                   nghttp3_err_infer_quic_app_error_code(static_cast<int>(rv)),
                                                   nullptr,
                                                   0);
                return NGTCP2_ERR_CALLBACK_FAILURE;
            }
            if (rv > 0)
            {
                ngtcp2_conn_extend_max_stream_offset(conn, stream_id, static_cast<std::uint64_t>(rv));
                ngtcp2_conn_extend_max_offset(conn, static_cast<std::uint64_t>(rv));
            }
            return 0;
        }

        int
        cb_acked_stream_data_offset(ngtcp2_conn* /*conn*/,
                                    std::int64_t stream_id,
                                    std::uint64_t /*offset*/,
                                    std::uint64_t datalen,
                                    void* user_data,
                                    void* /*stream_user_data*/)
        {
            auto* im = impl_of(user_data);
            if (!im->httpconn)
            {
                return 0;
            }
            auto const rv = nghttp3_conn_add_ack_offset(im->httpconn, stream_id, datalen);
            if (rv != 0)
            {
                ngtcp2_ccerr_set_application_error(&im->last_error,
                                                   nghttp3_err_infer_quic_app_error_code(rv),
                                                   nullptr,
                                                   0);
                return NGTCP2_ERR_CALLBACK_FAILURE;
            }
            return 0;
        }

        int
        cb_stream_reset(ngtcp2_conn* /*conn*/,
                        std::int64_t stream_id,
                        std::uint64_t /*final_size*/,
                        std::uint64_t app_error_code,
                        void* user_data,
                        void* /*stream_user_data*/)
        {
            auto* im = impl_of(user_data);
            if (im->httpconn)
            {
                (void)nghttp3_conn_shutdown_stream_read(im->httpconn, stream_id);
            }
            im->self->hook_stream_reset(stream_id, app_error_code);
            return 0;
        }

        int
        cb_stream_stop_sending(ngtcp2_conn* /*conn*/,
                               std::int64_t stream_id,
                               std::uint64_t /*app_error_code*/,
                               void* user_data,
                               void* /*stream_user_data*/)
        {
            // 本端调用了 shutdown_stream_read：让 nghttp3 丢弃该流剩余的接收数据。
            auto* im = impl_of(user_data);
            if (im->httpconn)
            {
                (void)nghttp3_conn_shutdown_stream_read(im->httpconn, stream_id);
            }
            return 0;
        }

        int
        cb_recv_stop_sending(ngtcp2_conn* /*conn*/,
                             std::int64_t stream_id,
                             std::uint64_t app_error_code,
                             void* user_data,
                             void* /*stream_user_data*/)
        {
            // 对端发送 STOP_SENDING：ngtcp2 已自动安排 RESET_STREAM，通知宿主停止发送。
            impl_of(user_data)->self->hook_stream_stop_sending(stream_id, app_error_code);
            return 0;
        }

        int
        cb_extend_max_stream_data(ngtcp2_conn* /*conn*/,
                                  std::int64_t stream_id,
                                  std::uint64_t /*max_data*/,
                                  void* user_data,
                                  void* /*stream_user_data*/)
        {
            auto* im = impl_of(user_data);
            if (im->httpconn)
            {
                (void)nghttp3_conn_unblock_stream(im->httpconn, stream_id);
            }
            return 0;
        }

        int
        cb_extend_max_remote_streams_bidi(ngtcp2_conn* /*conn*/, std::uint64_t max_streams, void* user_data)
        {
            auto* im = impl_of(user_data);
            if (im->httpconn)
            {
                nghttp3_conn_set_max_client_streams_bidi(im->httpconn, max_streams);
            }
            return 0;
        }

        int
        cb_recv_key(ngtcp2_conn* /*conn*/, ngtcp2_encryption_level level, void* user_data)
        {
            if (level != NGTCP2_ENCRYPTION_LEVEL_1RTT)
            {
                return 0;
            }
            auto* im = impl_of(user_data);
            if (!im->self->hook_setup_http())
            {
                return NGTCP2_ERR_CALLBACK_FAILURE;
            }
            return 0;
        }

        int
        cb_stream_close(ngtcp2_conn* conn,
                        std::uint32_t flags,
                        std::int64_t stream_id,
                        std::uint64_t rx_app_error_code,
                        std::uint64_t tx_app_error_code,
                        void* user_data,
                        void* /*stream_user_data*/)
        {
            auto* im = impl_of(user_data);
            if (im->httpconn)
            {
                std::uint32_t nflags = NGHTTP3_STREAM_CLOSE_FLAG_NONE;
                if ((flags & NGTCP2_STREAM_CLOSE2_FLAG_RX_APP_ERROR_CODE_SET) != 0)
                {
                    nflags |= NGHTTP3_STREAM_CLOSE_FLAG_RX_APP_ERROR_CODE_SET;
                }
                if ((flags & NGTCP2_STREAM_CLOSE2_FLAG_TX_APP_ERROR_CODE_SET) != 0)
                {
                    nflags |= NGHTTP3_STREAM_CLOSE_FLAG_TX_APP_ERROR_CODE_SET;
                }
                auto const rv
                    = nghttp3_conn_close_stream2(im->httpconn, nflags, stream_id, rx_app_error_code, tx_app_error_code);
                if (rv != 0 && rv != NGHTTP3_ERR_STREAM_NOT_FOUND)
                {
                    ngtcp2_ccerr_set_application_error(&im->last_error,
                                                       nghttp3_err_infer_quic_app_error_code(rv),
                                                       nullptr,
                                                       0);
                    return NGTCP2_ERR_CALLBACK_FAILURE;
                }
            }
            // 归还流配额：服务端收回客户端发起的双向流，客户端收回服务端发起的单向流。
            if (!ngtcp2_conn_is_local_stream2(conn, stream_id))
            {
                if (im->server && ngtcp2_is_bidi_stream(stream_id))
                {
                    ngtcp2_conn_extend_max_streams_bidi(conn, 1);
                }
                else if (!im->server && !ngtcp2_is_bidi_stream(stream_id))
                {
                    ngtcp2_conn_extend_max_streams_uni(conn, 1);
                }
            }
            std::uint64_t error_code = 0;
            if ((flags & NGTCP2_STREAM_CLOSE2_FLAG_RX_APP_ERROR_CODE_SET) != 0)
            {
                error_code = rx_app_error_code;
            }
            else if ((flags & NGTCP2_STREAM_CLOSE2_FLAG_TX_APP_ERROR_CODE_SET) != 0)
            {
                error_code = tx_app_error_code;
            }
            im->streams.erase(stream_id);
            im->self->hook_stream_close(stream_id, error_code);
            return 0;
        }

        int
        cb_path_validation(ngtcp2_conn* /*conn*/,
                           std::uint32_t /*flags*/,
                           ngtcp2_path const* /*path*/,
                           ngtcp2_path const* /*fallback_path*/,
                           ngtcp2_path_validation_result /*res*/,
                           void* /*user_data*/)
        {
            return 0;
        }

        int
        cb_select_preferred_addr(ngtcp2_conn* /*conn*/,
                                 ngtcp2_path* /*dest*/,
                                 ngtcp2_preferred_addr const* /*paddr*/,
                                 void* /*user_data*/)
        {
            return 0;
        }

        int
        cb_recv_version_negotiation(ngtcp2_conn* /*conn*/,
                                    ngtcp2_pkt_hd const* /*hd*/,
                                    std::uint32_t const* /*sv*/,
                                    std::size_t /*nsv*/,
                                    void* /*user_data*/)
        {
            return 0;
        }

        int
        cb_recv_new_token(ngtcp2_conn* /*conn*/,
                          std::uint8_t const* /*token*/,
                          std::size_t /*tokenlen*/,
                          void* /*user_data*/)
        {
            return 0;
        }

        int
        cb_stream_open(ngtcp2_conn* /*conn*/, std::int64_t /*stream_id*/, void* /*user_data*/)
        {
            return 0;
        }

        int
        cb_tls_early_data_rejected(ngtcp2_conn* /*conn*/, void* /*user_data*/)
        {
            return 0;
        }

        ngtcp2_callbacks
        make_ngtcp2_callbacks(bool server) noexcept
        {
            ngtcp2_callbacks cb {};
            cb.recv_crypto_data = &ngtcp2_crypto_recv_crypto_data_cb;
            cb.handshake_completed = &cb_handshake_completed;
            cb.encrypt = &ngtcp2_crypto_encrypt_cb;
            cb.decrypt = &ngtcp2_crypto_decrypt_cb;
            cb.hp_mask = &ngtcp2_crypto_hp_mask_cb;
            cb.recv_stream_data = &cb_recv_stream_data;
            cb.acked_stream_data_offset = &cb_acked_stream_data_offset;
            cb.rand = &ngtcp2_rand_cb;
            cb.update_key = &ngtcp2_crypto_update_key_cb;
            cb.path_validation = &cb_path_validation;
            cb.select_preferred_addr = &cb_select_preferred_addr;
            cb.stream_reset = &cb_stream_reset;
            cb.extend_max_stream_data = &cb_extend_max_stream_data;
            cb.delete_crypto_aead_ctx = &ngtcp2_crypto_delete_crypto_aead_ctx_cb;
            cb.delete_crypto_cipher_ctx = &ngtcp2_crypto_delete_crypto_cipher_ctx_cb;
            cb.stream_stop_sending = &cb_stream_stop_sending;
            cb.recv_stop_sending = &cb_recv_stop_sending;
            cb.version_negotiation = &ngtcp2_crypto_version_negotiation_cb;
            cb.get_new_connection_id2 = &cb_get_new_connection_id;
            cb.get_path_challenge_data2 = &ngtcp2_crypto_get_path_challenge_data2_cb;
            cb.stream_close2 = &cb_stream_close;
            cb.tls_early_data_rejected = &cb_tls_early_data_rejected;
            if (server)
            {
                cb.recv_client_initial = &ngtcp2_crypto_recv_client_initial_cb;
                cb.stream_open = &cb_stream_open;
                cb.remove_connection_id = &cb_remove_connection_id;
                cb.extend_max_remote_streams_bidi = &cb_extend_max_remote_streams_bidi;
                cb.recv_tx_key = &cb_recv_key;
            }
            else
            {
                cb.client_initial = &ngtcp2_crypto_client_initial_cb;
                cb.recv_version_negotiation = &cb_recv_version_negotiation;
                cb.recv_retry = &ngtcp2_crypto_recv_retry_cb;
                cb.recv_new_token = &cb_recv_new_token;
                cb.recv_rx_key = &cb_recv_key;
            }
            return cb;
        }

        // ---- nghttp3 回调 ----

        int
        cb_http_acked_stream_data(nghttp3_conn* /*conn*/,
                                  std::int64_t stream_id,
                                  std::uint64_t datalen,
                                  void* user_data,
                                  void* /*stream_user_data*/)
        {
            auto* im = impl_of(user_data);
            if (auto it = im->streams.find(stream_id); it != im->streams.end())
            {
                it->second.on_acked(static_cast<std::size_t>(datalen));
            }
            im->self->hook_stream_data_acked(stream_id, static_cast<std::size_t>(datalen));
            return 0;
        }

        int
        cb_http_recv_data(nghttp3_conn* /*conn*/,
                          std::int64_t stream_id,
                          std::uint8_t const* data,
                          std::size_t datalen,
                          void* user_data,
                          void* /*stream_user_data*/)
        {
            impl_of(user_data)->self->hook_data(stream_id, data, datalen);
            return 0;
        }

        int
        cb_http_deferred_consume(nghttp3_conn* /*conn*/,
                                 std::int64_t stream_id,
                                 std::size_t nconsumed,
                                 void* user_data,
                                 void* /*stream_user_data*/)
        {
            auto* im = impl_of(user_data);
            if (im->conn && nconsumed != 0)
            {
                ngtcp2_conn_extend_max_stream_offset(im->conn, stream_id, nconsumed);
                ngtcp2_conn_extend_max_offset(im->conn, nconsumed);
            }
            return 0;
        }

        int
        cb_http_begin_headers(nghttp3_conn* /*conn*/,
                              std::int64_t stream_id,
                              void* user_data,
                              void* /*stream_user_data*/)
        {
            impl_of(user_data)->self->hook_headers_begin(stream_id, false);
            return 0;
        }

        int
        cb_http_recv_header(nghttp3_conn* /*conn*/,
                            std::int64_t stream_id,
                            std::int32_t /*token*/,
                            nghttp3_rcbuf* name,
                            nghttp3_rcbuf* value,
                            std::uint8_t /*flags*/,
                            void* user_data,
                            void* /*stream_user_data*/)
        {
            auto const n = nghttp3_rcbuf_get_buf(name);
            auto const v = nghttp3_rcbuf_get_buf(value);
            impl_of(user_data)->self->hook_header(stream_id,
                                                  std::string_view(reinterpret_cast<char const*>(n.base), n.len),
                                                  std::string_view(reinterpret_cast<char const*>(v.base), v.len),
                                                  false);
            return 0;
        }

        int
        cb_http_end_headers(nghttp3_conn* /*conn*/,
                            std::int64_t stream_id,
                            int fin,
                            void* user_data,
                            void* /*stream_user_data*/)
        {
            impl_of(user_data)->self->hook_headers_complete(stream_id, false, fin != 0);
            return 0;
        }

        int
        cb_http_begin_trailers(nghttp3_conn* /*conn*/,
                               std::int64_t stream_id,
                               void* user_data,
                               void* /*stream_user_data*/)
        {
            impl_of(user_data)->self->hook_headers_begin(stream_id, true);
            return 0;
        }

        int
        cb_http_recv_trailer(nghttp3_conn* /*conn*/,
                             std::int64_t stream_id,
                             std::int32_t /*token*/,
                             nghttp3_rcbuf* name,
                             nghttp3_rcbuf* value,
                             std::uint8_t /*flags*/,
                             void* user_data,
                             void* /*stream_user_data*/)
        {
            auto const n = nghttp3_rcbuf_get_buf(name);
            auto const v = nghttp3_rcbuf_get_buf(value);
            impl_of(user_data)->self->hook_header(stream_id,
                                                  std::string_view(reinterpret_cast<char const*>(n.base), n.len),
                                                  std::string_view(reinterpret_cast<char const*>(v.base), v.len),
                                                  true);
            return 0;
        }

        int
        cb_http_end_trailers(nghttp3_conn* /*conn*/,
                             std::int64_t stream_id,
                             int fin,
                             void* user_data,
                             void* /*stream_user_data*/)
        {
            impl_of(user_data)->self->hook_headers_complete(stream_id, true, fin != 0);
            return 0;
        }

        int
        cb_http_stop_sending(nghttp3_conn* /*conn*/,
                             std::int64_t stream_id,
                             std::uint64_t app_error_code,
                             void* user_data,
                             void* /*stream_user_data*/)
        {
            auto* im = impl_of(user_data);
            if (im->conn)
            {
                (void)ngtcp2_conn_shutdown_stream_read(im->conn, 0, stream_id, app_error_code);
            }
            return 0;
        }

        int
        cb_http_end_stream(nghttp3_conn* /*conn*/, std::int64_t stream_id, void* user_data, void* /*stream_user_data*/)
        {
            impl_of(user_data)->self->hook_end_stream(stream_id);
            return 0;
        }

        int
        cb_http_reset_stream(nghttp3_conn* /*conn*/,
                             std::int64_t stream_id,
                             std::uint64_t app_error_code,
                             void* user_data,
                             void* /*stream_user_data*/)
        {
            auto* im = impl_of(user_data);
            if (im->conn)
            {
                (void)ngtcp2_conn_shutdown_stream_write(im->conn, 0, stream_id, app_error_code);
            }
            return 0;
        }

        void
        nghttp3_rand_cb(std::uint8_t* dest, std::size_t destlen)
        {
            rand_bytes(dest, destlen);
        }

        int
        cb_http_recv_settings(nghttp3_conn* /*conn*/,
                              nghttp3_proto_settings const* /*settings*/,
                              void* /*conn_user_data*/)
        {
            return 0;
        }

        nghttp3_ssize
        cb_http_read_data(nghttp3_conn* /*conn*/,
                          std::int64_t stream_id,
                          nghttp3_vec* vec,
                          std::size_t veccnt,
                          std::uint32_t* pflags,
                          void* user_data,
                          void* /*stream_user_data*/)
        {
            auto* im = impl_of(user_data);
            if (!im->self || veccnt == 0)
            {
                return NGHTTP3_ERR_CALLBACK_FAILURE;
            }
            unsigned char const* data = nullptr;
            std::shared_ptr<void> owner;
            std::uint32_t flags = 0;
            auto const produced
                = im->self->hook_read_stream_data_direct(stream_id, &data, direct_read_capacity, &flags, owner);
            if (produced == http3_bridge::data_deferred)
            {
                return NGHTTP3_ERR_WOULDBLOCK;
            }
            if (produced < 0)
            {
                return NGHTTP3_ERR_CALLBACK_FAILURE;
            }
            if (produced == 0)
            {
                if ((flags & http3_bridge::data_flag_eof) != 0)
                {
                    *pflags |= NGHTTP3_DATA_FLAG_EOF;
                    return 0;
                }
                return NGHTTP3_ERR_WOULDBLOCK;
            }
            if (data == nullptr)
            {
                return NGHTTP3_ERR_CALLBACK_FAILURE;
            }
            auto const len = static_cast<std::size_t>(produced);
            if (!owner)
            {
                // 没有租约的借用缓冲只能保证到本次写调用返回；而 ngtcp2 要求数据保持到
                // ACK/流关闭，因此复制到由 tx_state 持有的缓冲，保证地址在所有延迟阶段有效。
                auto copy = std::make_shared<std::vector<unsigned char>>(data, data + len);
                data = copy->data();
                owner = std::move(copy);
            }
            auto& state = im->streams[stream_id];
            state.spans.push_back({ data, len, 0, 0, std::move(owner) });
            vec[0].base = const_cast<std::uint8_t*>(data);
            vec[0].len = len;
            if ((flags & http3_bridge::data_flag_eof) != 0)
            {
                *pflags |= NGHTTP3_DATA_FLAG_EOF;
            }
            im->self->hook_direct_bytes_queued(stream_id, len);
            return 1;
        }

        nghttp3_callbacks
        make_nghttp3_callbacks() noexcept
        {
            nghttp3_callbacks cb {};
            cb.acked_stream_data = &cb_http_acked_stream_data;
            cb.recv_data = &cb_http_recv_data;
            cb.deferred_consume = &cb_http_deferred_consume;
            cb.begin_headers = &cb_http_begin_headers;
            cb.recv_header = &cb_http_recv_header;
            cb.end_headers = &cb_http_end_headers;
            cb.begin_trailers = &cb_http_begin_trailers;
            cb.recv_trailer = &cb_http_recv_trailer;
            cb.end_trailers = &cb_http_end_trailers;
            cb.stop_sending = &cb_http_stop_sending;
            cb.end_stream = &cb_http_end_stream;
            cb.reset_stream = &cb_http_reset_stream;
            cb.rand = &nghttp3_rand_cb;
            cb.recv_settings2 = &cb_http_recv_settings;
            return cb;
        }
    } // namespace

    http3_bridge::http3_bridge(role r, host& owner) noexcept : owner_(&owner), role_(r)
    {
        static std::once_flag ossl_once;
        std::call_once(ossl_once, []() { (void)ngtcp2_crypto_ossl_init(); });
        impl_ = new (std::nothrow) impl();
        if (!impl_)
        {
            return;
        }
        impl_->self = this;
        impl_->server = (r == role::server);
        rand_bytes(impl_->static_secret, sizeof(impl_->static_secret));
        ngtcp2_ccerr_default(&impl_->last_error);
        impl_->conn_ref.get_conn
            = [](ngtcp2_crypto_conn_ref* ref) -> ngtcp2_conn* { return static_cast<impl*>(ref->user_data)->conn; };
        impl_->conn_ref.user_data = impl_;
    }

    std::string
    http3_bridge::datagram_dcid(unsigned char const* data, std::size_t len) noexcept
    {
        if (!data || len == 0)
        {
            return {};
        }
        ngtcp2_version_cid vc {};
        if (ngtcp2_pkt_decode_version_cid(&vc, data, len, server_cid_length) != 0)
        {
            return {};
        }
        if (!vc.dcid || vc.dcidlen == 0)
        {
            return {};
        }
        return std::string(reinterpret_cast<char const*>(vc.dcid), vc.dcidlen);
    }

    bool
    http3_bridge::is_acceptable_initial(unsigned char const* data, std::size_t len) noexcept
    {
        if (!data || len == 0)
        {
            return false;
        }
        ngtcp2_pkt_hd hd {};
        return ngtcp2_accept(&hd, data, len) == 0;
    }

    namespace
    {
        /// 无状态 Retry token 的进程级密钥：所有监听核共享，重启即失效（可接受）。
        std::array<unsigned char, 32>&
        retry_secret()
        {
            static std::array<unsigned char, 32> secret = []()
            {
                std::array<unsigned char, 32> s {};
                rand_bytes(s.data(), s.size());
                return s;
            }();
            return secret;
        }
    } // namespace

    bool
    http3_bridge::needs_retry(unsigned char const* data, std::size_t len) noexcept
    {
        if (!data || len == 0)
        {
            return false;
        }
        ngtcp2_pkt_hd hd {};
        if (ngtcp2_accept(&hd, data, len) != 0)
        {
            return false;
        }
        return hd.token == nullptr || hd.tokenlen == 0;
    }

    bool
    http3_bridge::write_retry(std::vector<unsigned char>& out,
                              unsigned char const* data,
                              std::size_t len,
                              void const* remote_addr,
                              std::size_t remote_len) noexcept
    {
        out.clear();
        if (!data || len == 0 || !remote_addr || remote_len == 0)
        {
            return false;
        }
        ngtcp2_pkt_hd hd {};
        if (ngtcp2_accept(&hd, data, len) != 0)
        {
            return false;
        }
        ngtcp2_cid retry_scid {};
        retry_scid.datalen = server_cid_length;
        rand_bytes(retry_scid.data, retry_scid.datalen);
        std::array<unsigned char, NGTCP2_CRYPTO_MAX_RETRY_TOKENLEN2> token {};
        auto const now = static_cast<ngtcp2_tstamp>(http3_now_ns());
        auto const tokenlen = ngtcp2_crypto_generate_retry_token2(token.data(),
                                                                  retry_secret().data(),
                                                                  retry_secret().size(),
                                                                  hd.version,
                                                                  static_cast<ngtcp2_sockaddr const*>(remote_addr),
                                                                  static_cast<ngtcp2_socklen>(remote_len),
                                                                  &retry_scid,
                                                                  &hd.dcid,
                                                                  now);
        if (tokenlen <= 0)
        {
            return false;
        }
        out.resize(1500);
        auto const nwrite = ngtcp2_crypto_write_retry(out.data(),
                                                      out.size(),
                                                      hd.version,
                                                      &hd.scid,
                                                      &retry_scid,
                                                      &hd.dcid,
                                                      token.data(),
                                                      static_cast<std::size_t>(tokenlen));
        if (nwrite <= 0)
        {
            out.clear();
            return false;
        }
        out.resize(static_cast<std::size_t>(nwrite));
        return true;
    }

    bool
    http3_bridge::verify_retry(std::vector<unsigned char>& odcid,
                               unsigned char const* data,
                               std::size_t len,
                               void const* remote_addr,
                               std::size_t remote_len) noexcept
    {
        odcid.clear();
        if (!data || len == 0 || !remote_addr || remote_len == 0)
        {
            return false;
        }
        ngtcp2_pkt_hd hd {};
        if (ngtcp2_accept(&hd, data, len) != 0 || hd.token == nullptr || hd.tokenlen == 0)
        {
            return false;
        }
        if (hd.tokenlen < 1 || hd.token[0] != NGTCP2_CRYPTO_TOKEN_MAGIC_RETRY2)
        {
            return false;
        }
        ngtcp2_cid ocid {};
        auto const now = static_cast<ngtcp2_tstamp>(http3_now_ns());
        if (ngtcp2_crypto_verify_retry_token2(&ocid,
                                              hd.token,
                                              hd.tokenlen,
                                              retry_secret().data(),
                                              retry_secret().size(),
                                              hd.version,
                                              static_cast<ngtcp2_sockaddr const*>(remote_addr),
                                              static_cast<ngtcp2_socklen>(remote_len),
                                              &hd.dcid,
                                              10 * NGTCP2_SECONDS,
                                              now)
            != 0)
        {
            return false;
        }
        odcid.assign(ocid.data, ocid.data + ocid.datalen);
        return true;
    }

    bool
    http3_bridge::write_stateless_connection_close(std::vector<unsigned char>& out,
                                                   unsigned char const* data,
                                                   std::size_t len) noexcept
    {
        out.clear();
        if (!data || len == 0)
        {
            return false;
        }
        ngtcp2_pkt_hd hd {};
        if (ngtcp2_accept(&hd, data, len) != 0)
        {
            return false;
        }
        out.resize(1500);
        auto const nwrite = ngtcp2_crypto_write_connection_close(out.data(),
                                                                 out.size(),
                                                                 hd.version,
                                                                 &hd.scid,
                                                                 &hd.dcid,
                                                                 NGTCP2_INVALID_TOKEN,
                                                                 nullptr,
                                                                 0);
        if (nwrite <= 0)
        {
            out.clear();
            return false;
        }
        out.resize(static_cast<std::size_t>(nwrite));
        return true;
    }

    http3_bridge::~http3_bridge()
    {
        if (!impl_)
        {
            return;
        }
        if (impl_->httpconn)
        {
            nghttp3_conn_del(impl_->httpconn);
            impl_->httpconn = nullptr;
        }
        if (impl_->conn)
        {
            ngtcp2_conn_del(impl_->conn);
            impl_->conn = nullptr;
        }
        if (impl_->ssl)
        {
            SSL_set_app_data(impl_->ssl, nullptr);
            SSL_free(impl_->ssl);
            impl_->ssl = nullptr;
        }
        if (impl_->ossl_ctx)
        {
            ngtcp2_crypto_ossl_ctx_del(impl_->ossl_ctx);
            impl_->ossl_ctx = nullptr;
        }
        delete impl_;
        impl_ = nullptr;
    }

    bool
    http3_bridge::init_common(ssl_ctx_st* ssl_ctx,
                              void const* local_addr,
                              std::size_t local_addr_len,
                              void const* remote_addr,
                              std::size_t remote_addr_len,
                              bool /*server*/) noexcept
    {
        if (!impl_ || !ssl_ctx || !local_addr || !remote_addr)
        {
            return false;
        }
        if (ngtcp2_crypto_ossl_ctx_new(&impl_->ossl_ctx, nullptr) != 0 || !impl_->ossl_ctx)
        {
            impl_->ossl_ctx = nullptr;
            return false;
        }
        impl_->ssl = SSL_new(reinterpret_cast<SSL_CTX*>(ssl_ctx));
        if (!impl_->ssl)
        {
            return false;
        }
        ngtcp2_crypto_ossl_ctx_set_ssl(impl_->ossl_ctx, impl_->ssl);
        ossl_ctx_ = impl_->ossl_ctx;
        ngtcp2_path_storage_init(&impl_->path,
                                 static_cast<ngtcp2_sockaddr const*>(local_addr),
                                 static_cast<ngtcp2_socklen>(local_addr_len),
                                 static_cast<ngtcp2_sockaddr const*>(remote_addr),
                                 static_cast<ngtcp2_socklen>(remote_addr_len),
                                 nullptr);
        return true;
    }

    bool
    http3_bridge::init_client(ssl_ctx_st* ssl_ctx,
                              std::string_view server_name,
                              void const* local_addr,
                              std::size_t local_addr_len,
                              void const* remote_addr,
                              std::size_t remote_addr_len) noexcept
    {
        if (!init_common(ssl_ctx, local_addr, local_addr_len, remote_addr, remote_addr_len, false))
        {
            return false;
        }

        ngtcp2_cid scid {};
        scid.datalen = client_scid_len;
        rand_bytes(scid.data, scid.datalen);
        impl_->scid = scid;

        ngtcp2_cid dcid {};
        dcid.datalen = client_dcid_len;
        rand_bytes(dcid.data, dcid.datalen);

        ngtcp2_settings settings;
        ngtcp2_settings_default(&settings);
        settings.initial_ts = http3_now_ns();
        settings.initial_rtt = 100 * NGTCP2_MILLISECONDS;
        settings.handshake_timeout = handshake_timeout;
        settings.ack_thresh = 2;
        {
            unsigned char rnd[4] {};
            rand_bytes(rnd, sizeof(rnd));
            std::uint32_t v = 0;
            std::memcpy(&v, rnd, sizeof(v));
            settings.initial_pkt_num = v & 0x7fffffffU;
        }

        ngtcp2_transport_params params;
        ngtcp2_transport_params_default(&params);
        params.initial_max_stream_data_bidi_local = stream_window;
        params.initial_max_stream_data_bidi_remote = stream_window;
        params.initial_max_stream_data_uni = stream_window;
        params.initial_max_data = connection_window;
        params.initial_max_streams_bidi = max_bidi_streams;
        params.initial_max_streams_uni = max_uni_streams;
        params.max_idle_timeout = idle_timeout;
        params.active_connection_id_limit = 7;
        params.grease_quic_bit = 1;

        auto const callbacks = make_ngtcp2_callbacks(false);
        auto const rv = ngtcp2_conn_client_new(&impl_->conn,
                                               &dcid,
                                               &scid,
                                               &impl_->path.path,
                                               NGTCP2_PROTO_VER_V1,
                                               &callbacks,
                                               &settings,
                                               &params,
                                               nullptr,
                                               impl_);
        if (rv != 0 || !impl_->conn)
        {
            impl_->conn = nullptr;
            return false;
        }
        conn_ = impl_->conn;

        if (ngtcp2_crypto_ossl_configure_client_session(impl_->ssl) != 0)
        {
            return false;
        }
        SSL_set_app_data(impl_->ssl, &impl_->conn_ref);
        SSL_set_connect_state(impl_->ssl);
        static unsigned char const h3_alpn[] = { 2, 'h', '3' };
        if (SSL_set_alpn_protos(impl_->ssl, h3_alpn, static_cast<unsigned int>(sizeof(h3_alpn))) != 0)
        {
            return false;
        }
        std::string const name(server_name);
        if (!name.empty())
        {
            (void)SSL_set_tlsext_host_name(impl_->ssl, name.c_str());
            if (auto* param = SSL_get0_param(impl_->ssl))
            {
                (void)X509_VERIFY_PARAM_set1_host(param, name.c_str(), name.size());
            }
        }
        ngtcp2_conn_set_tls_native_handle(impl_->conn, impl_->ossl_ctx);
        return true;
    }

    bool
    http3_bridge::init_server(ssl_ctx_st* ssl_ctx,
                              unsigned char const* initial_packet,
                              std::size_t initial_length,
                              void const* local_addr,
                              std::size_t local_addr_len,
                              void const* remote_addr,
                              std::size_t remote_addr_len,
                              unsigned char const* retry_odcid,
                              std::size_t retry_odcid_len) noexcept
    {
        if (!initial_packet || initial_length == 0)
        {
            return false;
        }
        ngtcp2_pkt_hd hd {};
        if (ngtcp2_accept(&hd, initial_packet, initial_length) != 0)
        {
            return false;
        }
        if (!init_common(ssl_ctx, local_addr, local_addr_len, remote_addr, remote_addr_len, true))
        {
            return false;
        }

        ngtcp2_cid scid {};
        scid.datalen = server_cid_len;
        rand_bytes(scid.data, scid.datalen);
        impl_->scid = scid;

        ngtcp2_settings settings;
        ngtcp2_settings_default(&settings);
        settings.initial_ts = http3_now_ns();
        settings.initial_rtt = 100 * NGTCP2_MILLISECONDS;
        settings.handshake_timeout = handshake_timeout;
        settings.ack_thresh = 2;
        if (retry_odcid != nullptr && retry_odcid_len > 0)
        {
            // 告知 ngtcp2 本连接已带经服务端校验的 Retry token，不再要求 Retry。
            settings.token = hd.token;
            settings.tokenlen = hd.tokenlen;
        }
        {
            unsigned char rnd[4] {};
            rand_bytes(rnd, sizeof(rnd));
            std::uint32_t v = 0;
            std::memcpy(&v, rnd, sizeof(v));
            settings.initial_pkt_num = v & 0x7fffffffU;
        }

        ngtcp2_transport_params params;
        ngtcp2_transport_params_default(&params);
        params.initial_max_stream_data_bidi_local = stream_window;
        params.initial_max_stream_data_bidi_remote = stream_window;
        params.initial_max_stream_data_uni = stream_window;
        params.initial_max_data = connection_window;
        params.initial_max_streams_bidi = max_bidi_streams;
        params.initial_max_streams_uni = max_uni_streams;
        params.max_idle_timeout = idle_timeout;
        params.stateless_reset_token_present = 1;
        params.active_connection_id_limit = 7;
        params.grease_quic_bit = 1;
        if (retry_odcid != nullptr && retry_odcid_len > 0 && retry_odcid_len <= NGTCP2_MAX_CIDLEN)
        {
            // 经过 Retry：ODCID 取自 token（客户端首个 Initial 的 DCID），retry_scid
            // 为带 token 的 Initial 的 DCID（即 Retry 包里服务端选择的 SCID）。
            params.original_dcid.datalen = static_cast<std::size_t>(retry_odcid_len);
            std::memcpy(params.original_dcid.data, retry_odcid, retry_odcid_len);
            params.retry_scid = hd.dcid;
            params.retry_scid_present = 1;
        }
        else
        {
            // 未经过 Retry：ODCID 就是客户端在首个 Initial 里选择的 DCID。
            params.original_dcid = hd.dcid;
        }
        params.original_dcid_present = 1;
        if (ngtcp2_crypto_generate_stateless_reset_token(params.stateless_reset_token,
                                                         impl_->static_secret,
                                                         sizeof(impl_->static_secret),
                                                         &scid)
            != 0)
        {
            return false;
        }

        auto const callbacks = make_ngtcp2_callbacks(true);
        auto const rv = ngtcp2_conn_server_new(&impl_->conn,
                                               &hd.scid,
                                               &scid,
                                               &impl_->path.path,
                                               hd.version,
                                               &callbacks,
                                               &settings,
                                               &params,
                                               nullptr,
                                               impl_);
        if (rv != 0 || !impl_->conn)
        {
            impl_->conn = nullptr;
            return false;
        }
        conn_ = impl_->conn;

        if (ngtcp2_crypto_ossl_configure_server_session(impl_->ssl) != 0)
        {
            return false;
        }
        SSL_set_app_data(impl_->ssl, &impl_->conn_ref);
        SSL_set_accept_state(impl_->ssl);
        ngtcp2_conn_set_tls_native_handle(impl_->conn, impl_->ossl_ctx);
        return true;
    }

    bool
    http3_bridge::setup_http() noexcept
    {
        if (!impl_ || !impl_->conn || fatal_)
        {
            return false;
        }
        if (impl_->httpconn)
        {
            httpconn_ = impl_->httpconn;
            return true;
        }
        if (ngtcp2_conn_get_streams_uni_left2(impl_->conn) < 3)
        {
            return false;
        }
        auto const callbacks = make_nghttp3_callbacks();
        nghttp3_settings settings;
        nghttp3_settings_default(&settings);
        settings.qpack_max_dtable_capacity = 4096;
        settings.qpack_blocked_streams = 100;
        auto* mem = nghttp3_mem_default();
        int rv = 0;
        if (role_ == role::server)
        {
            rv = nghttp3_conn_server_new(&impl_->httpconn, &callbacks, &settings, mem, impl_);
            if (rv == 0)
            {
                auto const* params = ngtcp2_conn_get_local_transport_params2(impl_->conn);
                nghttp3_conn_set_max_client_streams_bidi(impl_->httpconn, params->initial_max_streams_bidi);
            }
        }
        else
        {
            rv = nghttp3_conn_client_new(&impl_->httpconn, &callbacks, &settings, mem, impl_);
        }
        if (rv != 0 || !impl_->httpconn)
        {
            impl_->httpconn = nullptr;
            return false;
        }

        std::int64_t ctrl_id = -1;
        if (ngtcp2_conn_open_uni_stream(impl_->conn, &ctrl_id, nullptr) != 0
            || nghttp3_conn_bind_control_stream(impl_->httpconn, ctrl_id) != 0)
        {
            return false;
        }
        std::int64_t qenc_id = -1;
        std::int64_t qdec_id = -1;
        if (ngtcp2_conn_open_uni_stream(impl_->conn, &qenc_id, nullptr) != 0
            || ngtcp2_conn_open_uni_stream(impl_->conn, &qdec_id, nullptr) != 0
            || nghttp3_conn_bind_qpack_streams(impl_->httpconn, qenc_id, qdec_id) != 0)
        {
            return false;
        }
        httpconn_ = impl_->httpconn;
        return true;
    }

    bool
    http3_bridge::hook_setup_http()
    {
        return setup_http();
    }

    bool
    http3_bridge::write_connection_close(std::uint64_t ts) noexcept
    {
        if (!impl_ || !impl_->conn)
        {
            return false;
        }
        if (ngtcp2_conn_in_closing_period2(impl_->conn) || ngtcp2_conn_in_draining_period2(impl_->conn))
        {
            return true;
        }
        ngtcp2_path_storage ps;
        ngtcp2_path_storage_zero(&ps);
        std::array<unsigned char, max_datagram_size> buf {};
        auto const n = ngtcp2_conn_write_connection_close(impl_->conn,
                                                          &ps.path,
                                                          nullptr,
                                                          buf.data(),
                                                          buf.size(),
                                                          &impl_->last_error,
                                                          ts);
        if (n < 0)
        {
            return false;
        }
        if (n > 0 && owner_)
        {
            owner_->on_send_packet(buf.data(), static_cast<std::size_t>(n));
        }
        in_closing_ = ngtcp2_conn_in_closing_period2(impl_->conn) != 0;
        in_draining_ = ngtcp2_conn_in_draining_period2(impl_->conn) != 0;
        return true;
    }

    void
    http3_bridge::mark_dead() noexcept
    {
        if (fatal_)
        {
            return;
        }
        fatal_ = true;
        hook_connection_closed();
    }

    bool
    http3_bridge::receive(unsigned char const* data, std::size_t len, std::uint64_t ts) noexcept
    {
        if (!impl_ || !impl_->conn || fatal_)
        {
            return false;
        }
        auto const rv = ngtcp2_conn_read_pkt(impl_->conn, &impl_->path.path, nullptr, data, len, ts);
        if (rv == 0)
        {
            return !dead();
        }
        switch (rv)
        {
            case NGTCP2_ERR_DRAINING:
                in_draining_ = true;
                mark_dead();
                return false;
            case NGTCP2_ERR_CLOSING:
                in_closing_ = true;
                mark_dead();
                return false;
            case NGTCP2_ERR_DROP_CONN:
                mark_dead();
                return false;
            case NGTCP2_ERR_CRYPTO:
                if (impl_->last_error.error_code == 0)
                {
                    ngtcp2_ccerr_set_tls_alert(&impl_->last_error, ngtcp2_conn_get_tls_alert2(impl_->conn), nullptr, 0);
                }
                break;
            default:
                if (impl_->last_error.error_code == 0)
                {
                    ngtcp2_ccerr_set_liberr(&impl_->last_error, rv, nullptr, 0);
                }
                break;
        }
        (void)write_connection_close(ts);
        mark_dead();
        return false;
    }

    void
    http3_bridge::flush(std::uint64_t ts) noexcept
    {
        if (!impl_ || !impl_->conn || fatal_)
        {
            return;
        }
        if (ngtcp2_conn_in_closing_period2(impl_->conn) || ngtcp2_conn_in_draining_period2(impl_->conn))
        {
            return;
        }
        std::array<nghttp3_vec, 16> vec {};
        for (;;)
        {
            std::int64_t stream_id = -1;
            int fin = 0;
            nghttp3_ssize sveccnt = 0;
            if (impl_->httpconn && ngtcp2_conn_get_max_data_left2(impl_->conn) != 0)
            {
                sveccnt = nghttp3_conn_writev_stream(impl_->httpconn, &stream_id, &fin, vec.data(), vec.size());
                if (sveccnt < 0)
                {
                    ngtcp2_ccerr_set_application_error(&impl_->last_error,
                                                       nghttp3_err_infer_quic_app_error_code(static_cast<int>(sveccnt)),
                                                       nullptr,
                                                       0);
                    (void)write_connection_close(ts);
                    mark_dead();
                    return;
                }
            }
            ngtcp2_ssize ndatalen = -1;
            std::uint32_t flags = NGTCP2_WRITE_STREAM_FLAG_MORE;
            if (role_ == role::server)
            {
                flags |= NGTCP2_WRITE_STREAM_FLAG_PADDING;
            }
            if (fin != 0)
            {
                flags |= NGTCP2_WRITE_STREAM_FLAG_FIN;
            }
            auto const nwrite = ngtcp2_conn_writev_stream(impl_->conn,
                                                          &impl_->path.path,
                                                          nullptr,
                                                          impl_->txbuf.data(),
                                                          impl_->txbuf.size(),
                                                          &ndatalen,
                                                          flags,
                                                          stream_id,
                                                          reinterpret_cast<ngtcp2_vec const*>(vec.data()),
                                                          static_cast<std::size_t>(sveccnt),
                                                          ts);
            // 把 ngtcp2 本次消费的流字节同步给 nghttp3，并按 vec 与直接负载的对应关系
            // 回报其中已写入 QUIC 数据包的 payload 字节（vec 列表按输出顺序排列，
            // 前 ndatalen 字节即本次被 STREAM 帧编码的部分）。
            auto const commit_write_offset = [&]() noexcept -> bool
            {
                if (!impl_->httpconn || ndatalen < 0)
                {
                    return true;
                }
                auto const rv
                    = nghttp3_conn_add_write_offset(impl_->httpconn, stream_id, static_cast<std::uint64_t>(ndatalen));
                if (rv != 0)
                {
                    ngtcp2_ccerr_set_application_error(&impl_->last_error,
                                                       nghttp3_err_infer_quic_app_error_code(rv),
                                                       nullptr,
                                                       0);
                    (void)write_connection_close(ts);
                    mark_dead();
                    return false;
                }
                if (ndatalen > 0)
                {
                    std::size_t remaining = static_cast<std::size_t>(ndatalen);
                    std::size_t direct_written = 0;
                    if (auto it = impl_->streams.find(stream_id); it != impl_->streams.end())
                    {
                        auto& state = it->second;
                        for (std::size_t i = 0; i < static_cast<std::size_t>(sveccnt) && remaining > 0; ++i)
                        {
                            auto const vlen = static_cast<std::size_t>(vec[i].len);
                            auto const take = (std::min)(vlen, remaining);
                            direct_written += state.on_written(vec[i].base, take);
                            remaining -= take;
                        }
                    }
                    if (direct_written != 0)
                    {
                        hook_direct_bytes_written(stream_id, direct_written);
                    }
                }
                return true;
            };
            if (nwrite < 0)
            {
                if (nwrite == NGTCP2_ERR_STREAM_DATA_BLOCKED)
                {
                    nghttp3_conn_block_stream(impl_->httpconn, stream_id);
                    continue;
                }
                if (nwrite == NGTCP2_ERR_STREAM_SHUT_WR)
                {
                    nghttp3_conn_shutdown_stream_write(impl_->httpconn, stream_id);
                    continue;
                }
                if (nwrite == NGTCP2_ERR_STREAM_NOT_FOUND)
                {
                    if (stream_id >= 0)
                    {
                        nghttp3_conn_shutdown_stream_write(impl_->httpconn, stream_id);
                        continue;
                    }
                    break;
                }
                if (nwrite == NGTCP2_ERR_WRITE_MORE)
                {
                    if (!commit_write_offset())
                    {
                        return;
                    }
                    continue;
                }
                ngtcp2_ccerr_set_liberr(&impl_->last_error, nwrite, nullptr, 0);
                (void)write_connection_close(ts);
                mark_dead();
                return;
            }
            if (!commit_write_offset())
            {
                return;
            }
            if (nwrite == 0)
            {
                break;
            }
            if (owner_)
            {
                owner_->on_send_packet(impl_->txbuf.data(), static_cast<std::size_t>(nwrite));
            }
        }
        ngtcp2_conn_update_pkt_tx_time(impl_->conn, ts);
    }

    std::uint64_t
    http3_bridge::next_expiry() const noexcept
    {
        if (!impl_ || !impl_->conn || fatal_)
        {
            return UINT64_MAX;
        }
        return ngtcp2_conn_get_expiry(impl_->conn);
    }

    bool
    http3_bridge::handle_expiry(std::uint64_t ts) noexcept
    {
        if (!impl_ || !impl_->conn || fatal_)
        {
            return false;
        }
        if (ngtcp2_conn_in_closing_period2(impl_->conn) || ngtcp2_conn_in_draining_period2(impl_->conn))
        {
            mark_dead();
            return false;
        }
        auto const rv = ngtcp2_conn_handle_expiry(impl_->conn, ts);
        if (rv != 0)
        {
            if (rv != NGTCP2_ERR_IDLE_CLOSE)
            {
                if (impl_->last_error.error_code == 0)
                {
                    ngtcp2_ccerr_set_liberr(&impl_->last_error, rv, nullptr, 0);
                }
                (void)write_connection_close(ts);
            }
            mark_dead();
            return false;
        }
        return true;
    }

    bool
    http3_bridge::is_closing() const noexcept
    {
        if (!impl_ || !impl_->conn)
        {
            return false;
        }
        return ngtcp2_conn_in_closing_period2(impl_->conn) != 0 || ngtcp2_conn_in_draining_period2(impl_->conn) != 0;
    }

    void
    http3_bridge::close_connection(std::uint64_t ts, std::uint64_t error_code) noexcept
    {
        if (!impl_ || !impl_->conn || fatal_)
        {
            return;
        }
        if (error_code != 0)
        {
            ngtcp2_ccerr_set_application_error(&impl_->last_error, error_code, nullptr, 0);
        }
        else
        {
            ngtcp2_ccerr_default(&impl_->last_error);
        }
        (void)write_connection_close(ts);
        closed_ = true;
        mark_dead();
    }

    std::int64_t
    http3_bridge::open_bidi_stream() noexcept
    {
        if (!impl_ || !impl_->conn || fatal_)
        {
            return NGTCP2_ERR_INVALID_STATE;
        }
        std::int64_t stream_id = -1;
        auto const rv = ngtcp2_conn_open_bidi_stream(impl_->conn, &stream_id, nullptr);
        if (rv != 0)
        {
            return rv;
        }
        return stream_id;
    }

    bool
    http3_bridge::submit_request(std::int64_t stream_id,
                                 request_message const& msg,
                                 std::string_view scheme,
                                 std::string_view authority,
                                 bool end_stream_with_headers) noexcept
    {
        if (!impl_ || !impl_->httpconn || fatal_)
        {
            return false;
        }
        std::string method_text;
        auto nva = detail::build_request_nva<nghttp3_nv>(msg, scheme, authority, method_text, make_nv);
        nghttp3_data_reader dr {};
        dr.read_data = &cb_http_read_data;
        auto const* pdr = end_stream_with_headers ? nullptr : &dr;
        return nghttp3_conn_submit_request(impl_->httpconn, stream_id, nva.data(), nva.size(), pdr, nullptr) == 0;
    }

    bool
    http3_bridge::submit_response(std::int64_t stream_id,
                                  response_message const& msg,
                                  bool end_stream_with_headers) noexcept
    {
        if (!impl_ || !impl_->httpconn || fatal_)
        {
            return false;
        }
        std::string status_text;
        auto nva = detail::build_response_nva<nghttp3_nv>(msg, status_text, make_nv);
        nghttp3_data_reader dr {};
        dr.read_data = &cb_http_read_data;
        auto const* pdr = end_stream_with_headers ? nullptr : &dr;
        return nghttp3_conn_submit_response(impl_->httpconn, stream_id, nva.data(), nva.size(), pdr) == 0;
    }

    bool
    http3_bridge::submit_informational(std::int64_t stream_id, response_message const& msg) noexcept
    {
        if (!impl_ || !impl_->httpconn || fatal_)
        {
            return false;
        }
        std::string status_text;
        auto nva = detail::build_response_nva<nghttp3_nv>(msg, status_text, make_nv);
        return nghttp3_conn_submit_info(impl_->httpconn, stream_id, nva.data(), nva.size()) == 0;
    }

    bool
    http3_bridge::submit_status_only(std::int64_t stream_id, unsigned int status_code) noexcept
    {
        if (!impl_ || !impl_->httpconn || fatal_)
        {
            return false;
        }
        std::string const status_text = std::to_string(status_code);
        auto const nv = make_nv(":status", status_text);
        return nghttp3_conn_submit_response(impl_->httpconn, stream_id, &nv, 1, nullptr) == 0;
    }

    bool
    http3_bridge::resume_stream(std::int64_t stream_id) noexcept
    {
        if (!impl_ || !impl_->httpconn || fatal_)
        {
            return false;
        }
        return nghttp3_conn_resume_stream(impl_->httpconn, stream_id) == 0;
    }

    bool
    http3_bridge::consume_stream_data(std::int64_t stream_id, std::size_t n) noexcept
    {
        if (!impl_ || !impl_->conn || fatal_ || n == 0)
        {
            return false;
        }
        auto const rv = ngtcp2_conn_extend_max_stream_offset(impl_->conn, stream_id, static_cast<std::uint64_t>(n));
        ngtcp2_conn_extend_max_offset(impl_->conn, static_cast<std::uint64_t>(n));
        return rv == 0;
    }

    bool
    http3_bridge::consume_connection_data(std::size_t n) noexcept
    {
        if (!impl_ || !impl_->conn || fatal_ || n == 0)
        {
            return false;
        }
        ngtcp2_conn_extend_max_offset(impl_->conn, static_cast<std::uint64_t>(n));
        return true;
    }

    bool
    http3_bridge::reset_stream(std::int64_t stream_id, std::uint64_t error_code) noexcept
    {
        if (!impl_ || !impl_->conn || fatal_)
        {
            return false;
        }
        return ngtcp2_conn_shutdown_stream(impl_->conn, 0, stream_id, error_code) == 0;
    }

    bool
    http3_bridge::stop_sending(std::int64_t stream_id, std::uint64_t error_code) noexcept
    {
        if (!impl_ || !impl_->conn || fatal_)
        {
            return false;
        }
        return ngtcp2_conn_shutdown_stream_read(impl_->conn, 0, stream_id, error_code) == 0;
    }

    std::vector<std::string>
    http3_bridge::local_cids() const noexcept
    {
        std::vector<std::string> out;
        if (!impl_ || !impl_->conn)
        {
            return out;
        }
        auto const n = ngtcp2_conn_get_scid2(impl_->conn, nullptr);
        if (n == 0)
        {
            return out;
        }
        std::vector<ngtcp2_cid> cids(n);
        (void)ngtcp2_conn_get_scid2(impl_->conn, cids.data());
        out.reserve(n);
        for (auto const& cid : cids)
        {
            out.emplace_back(reinterpret_cast<char const*>(cid.data), cid.datalen);
        }
        return out;
    }

    std::string
    http3_bridge::client_initial_dcid() const noexcept
    {
        if (!impl_ || !impl_->conn)
        {
            return {};
        }
        auto const* cid = ngtcp2_conn_get_client_initial_dcid2(impl_->conn);
        if (!cid)
        {
            return {};
        }
        return std::string(reinterpret_cast<char const*>(cid->data), cid->datalen);
    }

    // ---- host 回调转发 ----

    void
    http3_bridge::hook_send_packet(unsigned char const* data, std::size_t len)
    {
        if (owner_)
        {
            owner_->on_send_packet(data, len);
        }
    }

    void
    http3_bridge::hook_handshake_complete()
    {
        handshake_complete_ = true;
        if (owner_ && !handshake_notified_)
        {
            handshake_notified_ = true;
            owner_->on_handshake_complete();
        }
    }

    void
    http3_bridge::hook_headers_begin(std::int64_t stream_id, bool trailers)
    {
        if (owner_)
        {
            owner_->on_headers_begin(stream_id, trailers);
        }
    }

    void
    http3_bridge::hook_header(std::int64_t stream_id, std::string_view name, std::string_view value, bool trailers)
    {
        if (owner_)
        {
            owner_->on_header(stream_id, name, value, trailers);
        }
    }

    void
    http3_bridge::hook_headers_complete(std::int64_t stream_id, bool trailers, bool end_stream)
    {
        if (owner_)
        {
            owner_->on_headers_complete(stream_id, trailers, end_stream);
        }
    }

    void
    http3_bridge::hook_data(std::int64_t stream_id, unsigned char const* data, std::size_t len)
    {
        if (owner_)
        {
            owner_->on_data(stream_id, data, len);
        }
    }

    void
    http3_bridge::hook_end_stream(std::int64_t stream_id)
    {
        if (owner_)
        {
            owner_->on_end_stream(stream_id);
        }
    }

    void
    http3_bridge::hook_stream_close(std::int64_t stream_id, std::uint64_t error_code)
    {
        if (owner_)
        {
            owner_->on_stream_close(stream_id, error_code);
        }
    }

    void
    http3_bridge::hook_stream_reset(std::int64_t stream_id, std::uint64_t error_code)
    {
        if (owner_)
        {
            owner_->on_stream_reset(stream_id, error_code);
        }
    }

    void
    http3_bridge::hook_stream_stop_sending(std::int64_t stream_id, std::uint64_t error_code)
    {
        if (owner_)
        {
            owner_->on_stream_stop_sending(stream_id, error_code);
        }
    }

    void
    http3_bridge::hook_stream_data_acked(std::int64_t stream_id, std::size_t len)
    {
        if (owner_)
        {
            owner_->on_stream_data_acked(stream_id, len);
        }
    }

    void
    http3_bridge::hook_add_connection_id(unsigned char const* cid, std::size_t len)
    {
        if (owner_)
        {
            owner_->on_add_connection_id(cid, len);
        }
    }

    void
    http3_bridge::hook_remove_connection_id(unsigned char const* cid, std::size_t len)
    {
        if (owner_)
        {
            owner_->on_remove_connection_id(cid, len);
        }
    }

    void
    http3_bridge::hook_connection_closed()
    {
        if (owner_)
        {
            owner_->on_connection_closed();
        }
    }

    std::ptrdiff_t
    http3_bridge::hook_read_stream_data_direct(std::int64_t stream_id,
                                               unsigned char const** data,
                                               std::size_t length,
                                               std::uint32_t* flags,
                                               std::shared_ptr<void>& owner) noexcept
    {
        if (!owner_)
        {
            return data_deferred;
        }
        return owner_->on_read_stream_data_direct(stream_id, data, length, flags, owner);
    }

    void
    http3_bridge::hook_direct_bytes_queued(std::int64_t stream_id, std::size_t len)
    {
        if (owner_)
        {
            owner_->on_direct_bytes_queued(stream_id, len);
        }
    }

    void
    http3_bridge::hook_direct_bytes_written(std::int64_t stream_id, std::size_t len)
    {
        if (owner_)
        {
            owner_->on_direct_bytes_written(stream_id, len);
        }
    }
} // namespace httplib::http
