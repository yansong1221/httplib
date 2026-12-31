#include "http2_bridge.hpp"
#include "http/message.h"
#include <algorithm>
#include <cstring>
#define NGHTTP2_NO_SSIZE_T
#include <nghttp2/nghttp2.h>
#include <vector>

namespace httplib::server
{
    namespace
    {
        static_assert(http2_bridge::data_deferred == NGHTTP2_ERR_DEFERRED);
        static_assert(http2_bridge::data_flag_eof == NGHTTP2_DATA_FLAG_EOF);

        /// ASCII 大小写不敏感比较（头名过滤热路径，只依赖字段名长度很短）。
        bool
        iequals(std::string_view a, std::string_view b) noexcept
        {
            if (a.size() != b.size())
            {
                return false;
            }
            for (std::size_t i = 0; i < a.size(); ++i)
            {
                auto c1 = static_cast<unsigned char>(a[i]);
                auto c2 = static_cast<unsigned char>(b[i]);
                if (c1 >= 'A' && c1 <= 'Z')
                {
                    c1 = static_cast<unsigned char>(c1 - 'A' + 'a');
                }
                if (c2 >= 'A' && c2 <= 'Z')
                {
                    c2 = static_cast<unsigned char>(c2 - 'A' + 'a');
                }
                if (c1 != c2)
                {
                    return false;
                }
            }
            return true;
        }

        /// RFC 9113 §8.2.2 / §8.1.2.2：HTTP/2 禁止逐跳头，也不得发送 Connection 中
        /// 列出的字段。返回真表示该字段应从线上响应头里过滤掉。
        bool
        is_hop_by_hop(std::string_view name, std::string_view connection_tokens) noexcept
        {
            static constexpr std::string_view hop[]
                = { "connection",     "keep-alive", "proxy-connection", "transfer-encoding", "upgrade",
                    "http2-settings", "te" };
            for (auto const fixed : hop)
            {
                if (iequals(name, fixed))
                {
                    return true;
                }
            }
            if (connection_tokens.empty())
            {
                return false;
            }
            std::string_view rest = connection_tokens;
            while (!rest.empty())
            {
                auto const comma = rest.find(',');
                auto token = rest.substr(0, comma);
                while (!token.empty() && (token.front() == ' ' || token.front() == '\t'))
                {
                    token.remove_prefix(1);
                }
                while (!token.empty() && (token.back() == ' ' || token.back() == '\t'))
                {
                    token.remove_suffix(1);
                }
                if (!token.empty() && iequals(name, token))
                {
                    return true;
                }
                if (comma == std::string_view::npos)
                {
                    break;
                }
                rest.remove_prefix(comma + 1);
            }
            return false;
        }

        /// 把 response_message 转成 nghttp2_nv 数组（:status 在前，逐跳头已过滤）。
        /// nghttp2 的 submit_response2 / submit_headers 会复制 name/value，因此临时
        /// 数组与 status 文本只需活到本函数返回前。
        std::vector<nghttp2_nv>
        build_nva(httplib::http::response_message const& msg, std::string& status_text)
        {
            std::vector<nghttp2_nv> nva;
            nva.reserve(msg.size() + 1);
            status_text = std::to_string(msg.result_int());
            nva.push_back(nghttp2_nv {
                const_cast<std::uint8_t*>(reinterpret_cast<std::uint8_t const*>(":status")),
                reinterpret_cast<std::uint8_t*>(status_text.data()),
                7,
                status_text.size(),
                NGHTTP2_NV_FLAG_NONE,
            });
            auto const connection_tokens = msg[httplib::http::field::connection];
            for (auto it = msg.begin(); it != msg.end(); ++it)
            {
                auto const name = it->name_string();
                if (name.empty() || name.front() == ':')
                {
                    continue;
                }
                if (is_hop_by_hop(name, connection_tokens))
                {
                    continue;
                }
                auto const value = it->value();
                nva.push_back(nghttp2_nv {
                    const_cast<std::uint8_t*>(reinterpret_cast<std::uint8_t const*>(name.data())),
                    const_cast<std::uint8_t*>(reinterpret_cast<std::uint8_t const*>(value.data())),
                    name.size(),
                    value.size(),
                    NGHTTP2_NV_FLAG_NONE,
                });
            }
            return nva;
        }

        http2_bridge*
        bridge_of(void* user_data) noexcept
        {
            return static_cast<http2_bridge*>(user_data);
        }

        int
        cb_begin_headers(nghttp2_session* /*session*/, nghttp2_frame const* frame, void* user_data)
        {
            if (frame->hd.type != NGHTTP2_HEADERS)
            {
                return 0;
            }
            bool const trailers = frame->headers.cat != NGHTTP2_HCAT_REQUEST;
            bridge_of(user_data)->owner_hook_begin_headers(frame->hd.stream_id, trailers);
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
            bool const trailers = frame->headers.cat != NGHTTP2_HCAT_REQUEST;
            bridge_of(user_data)->owner_hook_header(frame->hd.stream_id,
                                                    std::string_view(reinterpret_cast<char const*>(name), namelen),
                                                    std::string_view(reinterpret_cast<char const*>(value), valuelen),
                                                    trailers);
            return 0;
        }

        int
        cb_frame_recv(nghttp2_session* /*session*/, nghttp2_frame const* frame, void* user_data)
        {
            auto* bridge = bridge_of(user_data);
            if (frame->hd.type == NGHTTP2_HEADERS)
            {
                if (frame->headers.cat == NGHTTP2_HCAT_REQUEST)
                {
                    bridge->owner_hook_headers_complete(frame->hd.stream_id,
                                                        false,
                                                        (frame->hd.flags & NGHTTP2_FLAG_END_STREAM) != 0);
                }
                else if (frame->headers.cat == NGHTTP2_HCAT_HEADERS)
                {
                    bridge->owner_hook_headers_complete(frame->hd.stream_id,
                                                        true,
                                                        (frame->hd.flags & NGHTTP2_FLAG_END_STREAM) != 0);
                }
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
        cb_read_response_data(nghttp2_session* /*session*/,
                              std::int32_t stream_id,
                              std::uint8_t* buf,
                              std::size_t length,
                              std::uint32_t* data_flags,
                              nghttp2_data_source* /*source*/,
                              void* user_data)
        {
            auto* bridge = bridge_of(user_data);
            auto const produced = bridge->owner_hook_read_response_data(stream_id, buf, length, data_flags);
            if (produced == http2_bridge::data_deferred)
            {
                return NGHTTP2_ERR_DEFERRED;
            }
            return static_cast<nghttp2_ssize>(produced);
        }
    } // namespace

    // host 回调由桥接器转发：在头文件中不暴露 nghttp2 类型，这里以友元式内部入口
    // 提供给静态 C 回调。声明在头文件里只是为了成员访问；具体转发到 host 的虚函数。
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
    http2_bridge::owner_hook_read_response_data(std::int32_t stream_id,
                                                unsigned char* buf,
                                                std::size_t length,
                                                std::uint32_t* flags)
    {
        if (!owner_)
        {
            return http2_bridge::data_deferred;
        }
        return owner_->on_read_response_data(stream_id, buf, length, flags);
    }

    http2_bridge::http2_bridge(host& owner) noexcept : owner_(&owner)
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
        // 关闭自动窗口更新：由应用在真正消费请求体字节后显式 consume，避免把
        // 未读 body 无上限地缓冲在流队列里。
        nghttp2_option_set_no_auto_window_update(option, 1);

        if (nghttp2_session_server_new2(&session_, callbacks_, this, option) != 0)
        {
            session_ = nullptr;
        }
        nghttp2_option_del(option);

        if (session_)
        {
            // nghttp2 不会自动排 SETTINGS；服务端首帧必须是 SETTINGS，否则对端首帧
            // （如 HEADERS）会被判为协议错误直接 GOAWAY。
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

    bool
    http2_bridge::submit_response(std::int32_t stream_id,
                                  httplib::http::response_message const& msg,
                                  bool end_stream_with_headers) noexcept
    {
        if (!session_ || fatal_)
        {
            return false;
        }
        std::string status_text;
        auto nva = build_nva(msg, status_text);
        nghttp2_data_provider2 provider {};
        provider.read_callback = &cb_read_response_data;
        nghttp2_data_provider2 const* prd = end_stream_with_headers ? nullptr : &provider;
        return nghttp2_submit_response2(session_, stream_id, nva.data(), nva.size(), prd) == 0;
    }

    bool
    http2_bridge::submit_informational(std::int32_t stream_id, httplib::http::response_message const& msg) noexcept
    {
        if (!session_ || fatal_)
        {
            return false;
        }
        std::string status_text;
        auto nva = build_nva(msg, status_text);
        return nghttp2_submit_headers(session_, NGHTTP2_FLAG_NONE, stream_id, nullptr, nva.data(), nva.size(), nullptr)
               == 0;
    }

    bool
    http2_bridge::submit_status_only(std::int32_t stream_id, unsigned int status_code) noexcept
    {
        if (!session_ || fatal_)
        {
            return false;
        }
        std::string status_text = std::to_string(status_code);
        nghttp2_nv nv {
            const_cast<std::uint8_t*>(reinterpret_cast<std::uint8_t const*>(":status")),
            reinterpret_cast<std::uint8_t*>(status_text.data()),
            7,
            status_text.size(),
            NGHTTP2_NV_FLAG_NONE,
        };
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
} // namespace httplib::server
