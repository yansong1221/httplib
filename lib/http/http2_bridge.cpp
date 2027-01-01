#include "http/http2_bridge.hpp"
#include "http/hop_by_hop.hpp"
#include "http/message.h"
#include "httplib/util/string_util.hpp"
#include <cstring>
#define NGHTTP2_NO_SSIZE_T
#include <nghttp2/nghttp2.h>
#include <vector>

namespace httplib::http
{
    namespace
    {
        static_assert(http2_bridge::data_deferred == NGHTTP2_ERR_DEFERRED);
        static_assert(http2_bridge::data_flag_eof == NGHTTP2_DATA_FLAG_EOF);

        nghttp2_nv
        make_nv(std::string_view name, std::string_view value) noexcept
        {
            return nghttp2_nv {
                const_cast<std::uint8_t*>(reinterpret_cast<std::uint8_t const*>(name.data())),
                const_cast<std::uint8_t*>(reinterpret_cast<std::uint8_t const*>(value.data())),
                name.size(),
                value.size(),
                NGHTTP2_NV_FLAG_NONE,
            };
        }

        /// 把 request_message 转成 nghttp2_nv 数组：四个伪头在前，过滤逐跳头与 Host。
        std::vector<nghttp2_nv>
        build_request_nva(httplib::http::request_message const& msg,
                          std::string_view scheme,
                          std::string_view authority,
                          std::string& method_text)
        {
            std::vector<nghttp2_nv> nva;
            nva.reserve(msg.size() + 4);

            std::string_view method = msg.method_string();
            if (method.empty())
            {
                method = http::method_name(msg.method());
            }
            method_text.assign(method);
            nva.push_back(make_nv(":method", method_text));

            nva.push_back(make_nv(":scheme", scheme));

            auto host = msg[http::field::host];
            if (host.empty())
            {
                host = authority;
            }
            nva.push_back(make_nv(":authority", host));

            std::string_view target = msg.target();
            if (target.empty())
            {
                target = "/";
            }
            nva.push_back(make_nv(":path", target));

            auto const connection_tokens = msg[http::field::connection];
            for (auto it = msg.begin(); it != msg.end(); ++it)
            {
                auto const name = it->name_string();
                if (name.empty() || name.front() == ':')
                {
                    continue;
                }
                if (util::iequals(name, "host"))
                {
                    continue;
                }
                if (http::is_hop_by_hop(name, connection_tokens))
                {
                    continue;
                }
                nva.push_back(make_nv(name, it->value()));
            }
            return nva;
        }

        /// 把 response_message 转成 nghttp2_nv 数组（:status 在前，逐跳头已过滤）。
        /// nghttp2 的 submit_response2 / submit_headers 会复制 name/value，因此临时
        /// 数组与 status 文本只需活到本函数返回前。
        std::vector<nghttp2_nv>
        build_response_nva(httplib::http::response_message const& msg, std::string& status_text)
        {
            std::vector<nghttp2_nv> nva;
            nva.reserve(msg.size() + 1);
            status_text = std::to_string(msg.result_int());
            nva.push_back(make_nv(":status", status_text));
            auto const connection_tokens = msg[httplib::http::field::connection];
            for (auto it = msg.begin(); it != msg.end(); ++it)
            {
                auto const name = it->name_string();
                if (name.empty() || name.front() == ':')
                {
                    continue;
                }
                if (http::is_hop_by_hop(name, connection_tokens))
                {
                    continue;
                }
                nva.push_back(make_nv(name, it->value()));
            }
            return nva;
        }

        http2_bridge*
        bridge_of(void* user_data) noexcept
        {
            return static_cast<http2_bridge*>(user_data);
        }

        /// 服务端：首块 HEADERS 为请求（NGHTTP2_HCAT_REQUEST），其余为 trailing HEADERS；
        /// 客户端：以 exchange 自身状态区分 1xx 与 trailing，不依赖该标志。
        bool
        is_trailers(nghttp2_frame const* frame) noexcept
        {
            return frame->headers.cat != NGHTTP2_HCAT_REQUEST;
        }

        int
        cb_begin_headers(nghttp2_session* /*session*/, nghttp2_frame const* frame, void* user_data)
        {
            if (frame->hd.type != NGHTTP2_HEADERS)
            {
                return 0;
            }
            bridge_of(user_data)->owner_hook_begin_headers(frame->hd.stream_id, is_trailers(frame));
            return 0;
        }

        int
        cb_header(nghttp2_session* /*session*/,
                  nghttp2_frame const* frame,
                  std::uint8_t const* name,
                  std::size_t namelen,
                  std::uint8_t const* value,
                  std::size_t valuelen,
                  std::uint8_t /*flags*/,
                  void* user_data)
        {
            if (frame->hd.type != NGHTTP2_HEADERS)
            {
                return 0;
            }
            bridge_of(user_data)->owner_hook_header(frame->hd.stream_id,
                                                    std::string_view(reinterpret_cast<char const*>(name), namelen),
                                                    std::string_view(reinterpret_cast<char const*>(value), valuelen),
                                                    is_trailers(frame));
            return 0;
        }

        int
        cb_frame_recv(nghttp2_session* /*session*/, nghttp2_frame const* frame, void* user_data)
        {
            auto* bridge = bridge_of(user_data);
            if (frame->hd.type == NGHTTP2_HEADERS)
            {
                bridge->owner_hook_headers_complete(frame->hd.stream_id,
                                                    is_trailers(frame),
                                                    (frame->hd.flags & NGHTTP2_FLAG_END_STREAM) != 0);
            }
            else if (frame->hd.type == NGHTTP2_DATA)
            {
                if ((frame->hd.flags & NGHTTP2_FLAG_END_STREAM) != 0)
                {
                    bridge->owner_hook_end_stream(frame->hd.stream_id);
                }
            }
            return 0;
        }

        int
        cb_data_chunk_recv(nghttp2_session* /*session*/,
                           std::uint8_t /*flags*/,
                           std::int32_t stream_id,
                           std::uint8_t const* data,
                           std::size_t len,
                           void* user_data)
        {
            bridge_of(user_data)->owner_hook_data(stream_id, data, len);
            return 0;
        }

        int
        cb_stream_close(nghttp2_session* /*session*/, std::int32_t stream_id, std::uint32_t error_code, void* user_data)
        {
            bridge_of(user_data)->owner_hook_stream_close(stream_id, error_code);
            return 0;
        }

        nghttp2_ssize
        cb_read_stream_data(nghttp2_session* /*session*/,
                            std::int32_t stream_id,
                            std::uint8_t* buf,
                            std::size_t length,
                            std::uint32_t* data_flags,
                            nghttp2_data_source* /*source*/,
                            void* user_data)
        {
            auto* bridge = bridge_of(user_data);
            auto const produced = bridge->owner_hook_read_stream_data(stream_id, buf, length, data_flags);
            if (produced == http2_bridge::data_deferred)
            {
                return NGHTTP2_ERR_DEFERRED;
            }
            return static_cast<nghttp2_ssize>(produced);
        }
    } // namespace

    // host 回调由桥接器转发：在头文件中不暴露 nghttp2 类型，这里以内部入口提供给
    // 静态 C 回调；声明在头文件里只是为了成员访问，具体转发到 host 的虚函数。
    void
    http2_bridge::owner_hook_begin_headers(std::int32_t stream_id, bool trailers)
    {
        if (owner_)
        {
            owner_->on_headers_begin(stream_id, trailers);
        }
    }

    void
    http2_bridge::owner_hook_header(std::int32_t stream_id,
                                    std::string_view name,
                                    std::string_view value,
                                    bool trailers)
    {
        if (owner_)
        {
            owner_->on_header(stream_id, name, value, trailers);
        }
    }

    void
    http2_bridge::owner_hook_headers_complete(std::int32_t stream_id, bool trailers, bool end_stream)
    {
        if (owner_)
        {
            owner_->on_headers_complete(stream_id, trailers, end_stream);
        }
    }

    void
    http2_bridge::owner_hook_data(std::int32_t stream_id, unsigned char const* data, std::size_t len)
    {
        if (owner_)
        {
            owner_->on_data(stream_id, data, len);
        }
    }

    void
    http2_bridge::owner_hook_end_stream(std::int32_t stream_id)
    {
        if (owner_)
        {
            owner_->on_end_stream(stream_id);
        }
    }

    void
    http2_bridge::owner_hook_stream_close(std::int32_t stream_id, std::uint32_t error_code)
    {
        if (owner_)
        {
            owner_->on_stream_close(stream_id, error_code);
        }
    }

    std::ptrdiff_t
    http2_bridge::owner_hook_read_stream_data(std::int32_t stream_id,
                                              unsigned char* buf,
                                              std::size_t length,
                                              std::uint32_t* flags)
    {
        if (!owner_)
        {
            return http2_bridge::data_deferred;
        }
        return owner_->on_read_stream_data(stream_id, buf, length, flags);
    }

    http2_bridge::http2_bridge(role r, host& owner) noexcept : owner_(&owner)
    {
        if (nghttp2_session_callbacks_new(&callbacks_) != 0)
        {
            callbacks_ = nullptr;
            return;
        }
        nghttp2_session_callbacks_set_on_begin_headers_callback(callbacks_, &cb_begin_headers);
        nghttp2_session_callbacks_set_on_header_callback(callbacks_, &cb_header);
        nghttp2_session_callbacks_set_on_frame_recv_callback(callbacks_, &cb_frame_recv);
        nghttp2_session_callbacks_set_on_data_chunk_recv_callback(callbacks_, &cb_data_chunk_recv);
        nghttp2_session_callbacks_set_on_stream_close_callback(callbacks_, &cb_stream_close);

        nghttp2_option* option = nullptr;
        if (nghttp2_option_new(&option) != 0)
        {
            nghttp2_session_callbacks_del(callbacks_);
            callbacks_ = nullptr;
            return;
        }
        // 关闭自动窗口更新：由应用在真正消费数据后显式 consume，避免把未读
        // body 无上限地缓冲在流队列里。
        nghttp2_option_set_no_auto_window_update(option, 1);

        auto const rv = (r == role::server) ? nghttp2_session_server_new2(&session_, callbacks_, this, option)
                                            : nghttp2_session_client_new2(&session_, callbacks_, this, option);
        if (rv != 0)
        {
            session_ = nullptr;
        }
        nghttp2_option_del(option);

        if (session_)
        {
            // nghttp2 不会自动排 SETTINGS；双方都显式提交初始 SETTINGS，客户端序列化
            // 时会先输出连接前言。
            if (nghttp2_submit_settings(session_, NGHTTP2_FLAG_NONE, nullptr, 0) != 0)
            {
                nghttp2_session_del(session_);
                session_ = nullptr;
            }
        }
    }

    http2_bridge::~http2_bridge()
    {
        if (session_)
        {
            nghttp2_session_del(session_);
        }
        if (callbacks_)
        {
            nghttp2_session_callbacks_del(callbacks_);
        }
    }

    bool
    http2_bridge::receive(net::const_buffer input) noexcept
    {
        if (!session_ || fatal_)
        {
            return false;
        }
        auto const* ptr = static_cast<std::uint8_t const*>(input.data());
        auto remaining = input.size();
        while (remaining > 0)
        {
            auto const rv = nghttp2_session_mem_recv2(session_, ptr, remaining);
            if (rv < 0)
            {
                fatal_ = true;
                return false;
            }
            auto const consumed = static_cast<std::size_t>(rv);
            ptr += consumed;
            remaining -= consumed;
            if (consumed == 0)
            {
                break;
            }
        }
        return !fatal_;
    }

    std::size_t
    http2_bridge::serialize(std::string& out) noexcept
    {
        if (!session_ || fatal_)
        {
            return 0;
        }
        std::size_t added = 0;
        constexpr std::size_t max_batch = 64 * 1024;
        for (;;)
        {
            std::uint8_t const* data = nullptr;
            auto const n = nghttp2_session_mem_send2(session_, &data);
            if (n < 0)
            {
                fatal_ = true;
                break;
            }
            if (n == 0)
            {
                break;
            }
            out.append(reinterpret_cast<char const*>(data), static_cast<std::size_t>(n));
            added += static_cast<std::size_t>(n);
            if (added >= max_batch)
            {
                break;
            }
        }
        return added;
    }

    std::int32_t
    http2_bridge::submit_request_headers(httplib::http::request_message const& msg,
                                         std::string_view scheme,
                                         std::string_view authority,
                                         bool end_stream_with_headers) noexcept
    {
        if (!session_ || fatal_)
        {
            return NGHTTP2_ERR_INVALID_STATE;
        }
        std::string method_text;
        auto nva = build_request_nva(msg, scheme, authority, method_text);
        nghttp2_data_provider2 provider {};
        provider.read_callback = &cb_read_stream_data;
        nghttp2_data_provider2 const* prd = end_stream_with_headers ? nullptr : &provider;
        return nghttp2_submit_request2(session_, nullptr, nva.data(), nva.size(), prd, nullptr);
    }

    bool
    http2_bridge::submit_response_headers(std::int32_t stream_id,
                                          httplib::http::response_message const& msg,
                                          bool end_stream_with_headers) noexcept
    {
        if (!session_ || fatal_)
        {
            return false;
        }
        std::string status_text;
        auto nva = build_response_nva(msg, status_text);
        nghttp2_data_provider2 provider {};
        provider.read_callback = &cb_read_stream_data;
        nghttp2_data_provider2 const* prd = end_stream_with_headers ? nullptr : &provider;
        return nghttp2_submit_response2(session_, stream_id, nva.data(), nva.size(), prd) == 0;
    }

    bool
    http2_bridge::submit_informational_headers(std::int32_t stream_id,
                                               httplib::http::response_message const& msg) noexcept
    {
        if (!session_ || fatal_)
        {
            return false;
        }
        std::string status_text;
        auto nva = build_response_nva(msg, status_text);
        return nghttp2_submit_headers(session_, NGHTTP2_FLAG_NONE, stream_id, nullptr, nva.data(), nva.size(), nullptr)
               == 0;
    }

    bool
    http2_bridge::submit_status_only_headers(std::int32_t stream_id, unsigned int status_code) noexcept
    {
        if (!session_ || fatal_)
        {
            return false;
        }
        std::string status_text = std::to_string(status_code);
        auto const nv = make_nv(":status", status_text);
        return nghttp2_submit_response2(session_, stream_id, &nv, 1, nullptr) == 0;
    }

    bool
    http2_bridge::resume_data(std::int32_t stream_id) noexcept
    {
        if (!session_ || fatal_)
        {
            return false;
        }
        return nghttp2_session_resume_data(session_, stream_id) == 0;
    }

    bool
    http2_bridge::consume_data(std::int32_t stream_id, std::size_t n) noexcept
    {
        if (!session_ || fatal_ || n == 0)
        {
            return false;
        }
        return nghttp2_session_consume(session_, stream_id, n) == 0;
    }

    bool
    http2_bridge::consume_connection_data(std::size_t n) noexcept
    {
        if (!session_ || fatal_ || n == 0)
        {
            return false;
        }
        return nghttp2_session_consume_connection(session_, n) == 0;
    }

    bool
    http2_bridge::submit_rst(std::int32_t stream_id, std::uint32_t error_code) noexcept
    {
        if (!session_ || fatal_)
        {
            return false;
        }
        return nghttp2_submit_rst_stream(session_, NGHTTP2_FLAG_NONE, stream_id, error_code) == 0;
    }

    bool
    http2_bridge::submit_goaway() noexcept
    {
        if (!session_ || fatal_)
        {
            return false;
        }
        auto const last = nghttp2_session_get_last_proc_stream_id(session_);
        return nghttp2_submit_goaway(session_, NGHTTP2_FLAG_NONE, last, NGHTTP2_NO_ERROR, nullptr, 0) == 0;
    }

    std::int32_t
    http2_bridge::last_stream_id() const noexcept
    {
        if (!session_)
        {
            return 0;
        }
        return nghttp2_session_get_last_proc_stream_id(session_);
    }
} // namespace httplib::http
