#include "websocket/stream.hpp"

#include "http/message.h"
#include "httplib/http/enums.hpp"
#include "httplib/util/async_mutex.hpp"
#include "httplib/util/string_util.hpp"
#include "httplib/util/use_awaitable.hpp"
#include "httplib/version.hpp"
#include "websocket/error.h"
#include "websocket/handshake.hpp"
#include "websocket/protocol.hpp"

#include <algorithm>
#include <boost/asio/buffer.hpp>
#include <boost/asio/error.hpp>
#include <boost/asio/socket_base.hpp>
#include <cstdint>
#include <cstring>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace httplib::websocket
{
    namespace
    {
        using namespace detail;

        inline bool
        header_has_token(std::string_view value, std::string_view token) noexcept
        {
            // 等价于 Beast http::token_list{value}.exists(token)：按逗号切分、裁剪 OWS、
            // 大小写不敏感比较。
            while (!value.empty())
            {
                auto const comma = value.find(',');
                auto part = (comma == std::string_view::npos) ? value : value.substr(0, comma);
                while (!part.empty() && (part.front() == ' ' || part.front() == '\t'))
                {
                    part.remove_prefix(1);
                }
                while (!part.empty() && (part.back() == ' ' || part.back() == '\t'))
                {
                    part.remove_suffix(1);
                }
                if (util::iequals(part, token))
                {
                    return true;
                }
                if (comma == std::string_view::npos)
                {
                    break;
                }
                value.remove_prefix(comma + 1);
            }
            return false;
        }

        inline std::string_view
        trim(std::string_view v) noexcept
        {
            while (!v.empty() && (v.front() == ' ' || v.front() == '\t'))
            {
                v.remove_prefix(1);
            }
            while (!v.empty() && (v.back() == ' ' || v.back() == '\t' || v.back() == '\r' || v.back() == '\n'))
            {
                v.remove_suffix(1);
            }
            return v;
        }

        inline std::optional<std::string_view>
        find_header(request_message const& msg, std::string_view name)
        {
            auto const it = msg.find(name);
            if (it == msg.end())
            {
                return std::nullopt;
            }
            return it->value();
        }

        inline void
        append_version_line(std::string& out, unsigned version, std::string_view rest)
        {
            out += (version == 10) ? "HTTP/1.0 " : "HTTP/1.1 ";
            out += rest;
            out += "\r\n";
        }

        inline void
        append_server_header(std::string& out)
        {
            out += "Server: httplib/" HTTPLIB_VERSION_STRING "\r\n";
        }

        std::string
        make_error_response(unsigned version,
                            std::string_view status_line,
                            std::string_view body,
                            std::string_view extra_headers = {})
        {
            std::string res;
            res.reserve(128 + extra_headers.size() + body.size());
            append_version_line(res, version, status_line);
            if (!extra_headers.empty())
            {
                res.append(extra_headers);
            }
            res += "Content-Length: ";
            res += std::to_string(body.size());
            res += "\r\n";
            append_server_header(res);
            res += "\r\n";
            res.append(body);
            return res;
        }

        std::string
        make_continue_response(unsigned version)
        {
            std::string res;
            append_version_line(res, version, "100 Continue");
            append_server_header(res);
            res += "Content-Length: 0\r\n\r\n";
            return res;
        }

        struct accept_result
        {
            boost::system::error_code result;
            std::string response;
            std::string response_100;
        };

        // 复刻 Beast websocket::stream::impl_type::build_response 的校验与响应构造。
        accept_result
        build_accept_response(request_message const& req)
        {
            accept_result result;

            auto const expect = find_header(req, "expect");
            if (expect && util::iequals(*expect, "100-continue"))
            {
                result.response_100 = make_continue_response(req.version());
            }

            auto const err = [&](error e)
            {
                result.result = make_error_code(e);
                auto const body = result.result.message();
                result.response = make_error_response(req.version(), "400 Bad Request", body);
                return result;
            };

            if (req.version() != 11)
            {
                return err(error::bad_http_version);
            }
            if (req.method() != httplib::http::method::get)
            {
                return err(error::bad_method);
            }
            if (!find_header(req, "host"))
            {
                return err(error::no_host);
            }
            {
                auto const connection = find_header(req, "connection");
                if (!connection)
                {
                    return err(error::no_connection);
                }
                if (!header_has_token(*connection, "upgrade"))
                {
                    return err(error::no_connection_upgrade);
                }
            }
            {
                auto const upgrade = find_header(req, "upgrade");
                if (!upgrade)
                {
                    return err(error::no_upgrade);
                }
                if (!header_has_token(*upgrade, "websocket"))
                {
                    return err(error::no_upgrade_websocket);
                }
            }
            std::string_view key;
            {
                auto const it = find_header(req, "sec-websocket-key");
                if (!it)
                {
                    return err(error::no_sec_key);
                }
                key = *it;
                // Beast detail::sec_ws_key_type::static_capacity == base64::encoded_size(16) == 24
                if (key.size() > 24)
                {
                    return err(error::bad_sec_key);
                }
            }
            {
                auto const it = find_header(req, "sec-websocket-version");
                if (!it)
                {
                    return err(error::no_sec_version);
                }
                if (*it != "13")
                {
                    result.result = make_error_code(error::bad_sec_version);
                    auto const body = result.result.message();
                    result.response = make_error_response(req.version(),
                                                          "426 Upgrade Required",
                                                          body,
                                                          "Sec-WebSocket-Version: 13\r\n");
                    return result;
                }
            }

            result.result.clear();
            result.response.clear();
            append_version_line(result.response, req.version(), "101 Switching Protocols");
            result.response += "Upgrade: websocket\r\n";
            result.response += "Connection: Upgrade\r\n";
            result.response += "Sec-WebSocket-Accept: ";
            result.response += accept_key(key);
            result.response += "\r\n";
            append_server_header(result.response);
            result.response += "\r\n";
            return result;
        }

        // 复刻 Beast impl_type::on_response 对升级响应的校验，返回对应的 error。
        void
        parse_handshake_response(std::string_view head, std::string_view key, boost::system::error_code& ec)
        {
            ec.clear();
            auto const line_end = head.find("\r\n");
            if (line_end == std::string_view::npos)
            {
                ec = make_error_code(error::bad_http_version);
                return;
            }
            auto const status_line = head.substr(0, line_end);
            auto const sp = status_line.find(' ');
            if (sp == std::string_view::npos)
            {
                ec = make_error_code(error::bad_http_version);
                return;
            }
            auto const version = status_line.substr(0, sp);

            auto rest = status_line.substr(sp + 1);
            while (!rest.empty() && (rest.front() == ' ' || rest.front() == '\t'))
            {
                rest.remove_prefix(1);
            }
            std::size_t digits = 0;
            unsigned code = 0;
            while (digits < rest.size() && rest[digits] >= '0' && rest[digits] <= '9')
            {
                code = code * 10 + static_cast<unsigned>(rest[digits] - '0');
                ++digits;
            }
            if (digits != 3)
            {
                ec = make_error_code(error::bad_http_version);
                return;
            }
            // Beast on_response 先检查状态码（非 101 → upgrade_declined），再检查版本。
            if (code != 101)
            {
                ec = make_error_code(error::upgrade_declined);
                return;
            }
            if (version != "HTTP/1.1")
            {
                ec = make_error_code(error::bad_http_version);
                return;
            }

            bool has_connection = false;
            bool has_upgrade = false;
            bool has_accept = false;
            std::string_view connection_val;
            std::string_view upgrade_val;
            std::string_view accept_val;

            std::string_view remaining = head.substr(line_end + 2);
            while (!remaining.empty())
            {
                auto const end = remaining.find("\r\n");
                if (end == std::string_view::npos)
                {
                    break;
                }
                auto const line = remaining.substr(0, end);
                remaining.remove_prefix(end + 2);
                if (line.empty())
                {
                    break;
                }
                auto const colon = line.find(':');
                if (colon == std::string_view::npos)
                {
                    continue;
                }
                auto const name = trim(line.substr(0, colon));
                auto const value = trim(line.substr(colon + 1));
                if (!has_connection && util::iequals(name, "connection"))
                {
                    has_connection = true;
                    connection_val = value;
                }
                else if (!has_upgrade && util::iequals(name, "upgrade"))
                {
                    has_upgrade = true;
                    upgrade_val = value;
                }
                else if (!has_accept && util::iequals(name, "sec-websocket-accept"))
                {
                    has_accept = true;
                    accept_val = value;
                }
            }

            if (!has_connection)
            {
                ec = make_error_code(error::no_connection);
                return;
            }
            if (!header_has_token(connection_val, "upgrade"))
            {
                ec = make_error_code(error::no_connection_upgrade);
                return;
            }
            if (!has_upgrade)
            {
                ec = make_error_code(error::no_upgrade);
                return;
            }
            if (!header_has_token(upgrade_val, "websocket"))
            {
                ec = make_error_code(error::no_upgrade_websocket);
                return;
            }
            if (!has_accept)
            {
                ec = make_error_code(error::no_sec_accept);
                return;
            }
            if (accept_val != accept_key(key))
            {
                ec = make_error_code(error::bad_sec_accept);
            }
        }

        inline bool
        sum_exceeds(std::uint64_t x, std::uint64_t y, std::uint64_t limit) noexcept
        {
            return x > limit || y > limit - x;
        }

        constexpr std::size_t batch_max_messages = 64;
        constexpr std::size_t batch_max_bytes = 256 * 1024;
    } // namespace

    struct stream::impl
    {
        enum class status
        {
            closed,
            handshake,
            open,
            closing,
            failed
        };

        http_stream http;
        /// 读缓冲：握手阶段可能预留的字节 + 从底层读入的帧数据（[rx_pos, rx.size()) 未消费）。
        std::string rx;
        std::size_t rx_pos = 0;
        /// 串行化所有帧写出（用户数据帧、ping/pong、close 帧）。
        util::async_mutex write_mutex;
        /// 串行化读操作与 close 握手里的读循环（对齐 Beast 的 rd_block/op_r_close 协作）。
        util::async_mutex read_mutex;
        control_callback_type control_cb;

        // ---- 与 Beast stream_impl 对应的协议状态 ----
        close_reason cr; // set from received close frame
        /// max message size (Beast default `rd_msg_max = 16 * 1024 * 1024`)
        std::size_t rd_msg_max = 16 * 1024 * 1024;
        std::uint64_t rd_size = 0;   // total size of current message so far
        std::uint64_t rd_remain = 0; // message frame bytes left in current frame
        frame_header rd_fh;          // current frame header
        prepared_key rd_key {};      // current stateful mask key
        utf8_checker rd_utf8;        // to validate utf8
        opcode rd_op = opcode::text; // current message binary or text
        bool rd_cont = false;        // `true` if the next frame is a continuation
        bool rd_done = true;         // set when a message is done
        bool rd_close = false;       // did we read a close frame?

        bool is_server_role = false;
        status status_ = status::closed;

        bool wr_close = false;         // did we write a close frame?
        bool wr_cont = false;          // next write is a continuation
        bool wr_frag_opt = true;       // autofrag option setting (Beast default)
        std::size_t wr_buf_opt = 4096; // write buffer size option (Beast default)
        opcode wr_opcode = opcode::text;

        /// 回调期出站合批：batching_ 为真时 data/control 帧追加到 out_batch_，
        /// 达到 batch_flush_limit 或显式 flush_batch 时一次写出。
        bool batching_ = false;
        std::string out_batch_;
        static constexpr std::size_t batch_flush_limit = 64 * 1024;

        impl(http_stream&& s, std::string_view prebuffer)
            : http(std::move(s))
            , rx(prebuffer)
            , write_mutex(http.get_executor())
            , read_mutex(http.get_executor())
        {
        }

        // ---- 缓冲辅助 ----

        std::string_view
        unread() const noexcept
        {
            return std::string_view(rx).substr(rx_pos);
        }

        void
        compact_rx()
        {
            if (rx_pos == 0)
            {
                return;
            }
            if (rx_pos == rx.size())
            {
                rx.clear();
                rx_pos = 0;
                return;
            }
            if (rx_pos >= 8192 || rx_pos * 2 >= rx.size())
            {
                rx.erase(0, rx_pos);
                rx_pos = 0;
            }
        }

        void
        consume(std::size_t n) noexcept
        {
            rx_pos += n;
            if (rx_pos >= rx.size())
            {
                rx.clear();
                rx_pos = 0;
            }
        }

        net::awaitable<void>
        read_more(boost::system::error_code& ec)
        {
            compact_rx();
            char buf[16384];
            auto const n = co_await http.async_read_some(net::buffer(buf, sizeof(buf)), util::net_awaitable[ec]);
            if (ec)
            {
                co_return;
            }
            if (n == 0)
            {
                ec = net::error::make_error_code(net::error::eof);
                co_return;
            }
            rx.append(buf, n);
        }

        net::awaitable<void>
        write_all(std::string_view data, boost::system::error_code& ec)
        {
            while (!data.empty())
            {
                auto const n
                    = co_await http.async_write_some(net::buffer(data.data(), data.size()), util::net_awaitable[ec]);
                if (ec)
                {
                    co_return;
                }
                if (n == 0)
                {
                    ec = net::error::make_error_code(net::error::eof);
                    co_return;
                }
                data.remove_prefix(n);
            }
        }

        /// 写出合批缓冲；调用方必须已持有 write_mutex 且连接仍可写（open / closing）。
        net::awaitable<void>
        flush_batch_locked(boost::system::error_code& ec)
        {
            ec.clear();
            if (out_batch_.empty())
            {
                co_return;
            }
            if (status_ == status::closed || status_ == status::failed)
            {
                out_batch_.clear();
                ec = net::error::make_error_code(net::error::operation_aborted);
                co_return;
            }
            co_await write_all(out_batch_, ec);
            out_batch_.clear();
            if (ec && status_ != status::closed)
            {
                status_ = status::failed;
            }
        }

        // ---- 掩码 / 帧序列化 ----

        std::uint32_t
        create_mask()
        {
            // 对齐 Beast impl_type::create_mask：返回非零 32 位掩码键。
            for (;;)
            {
                auto const r = random_bytes(4);
                std::uint32_t const key = static_cast<std::uint32_t>(static_cast<unsigned char>(r[0]))
                                          | (static_cast<std::uint32_t>(static_cast<unsigned char>(r[1])) << 8)
                                          | (static_cast<std::uint32_t>(static_cast<unsigned char>(r[2])) << 16)
                                          | (static_cast<std::uint32_t>(static_cast<unsigned char>(r[3])) << 24);
                if (key != 0)
                {
                    return key;
                }
            }
        }

        // 复刻 Beast impl_type::write_ping
        std::string
        serialize_control(opcode op, std::string_view payload)
        {
            frame_header fh;
            fh.op = op;
            fh.fin = true;
            fh.rsv1 = false;
            fh.rsv2 = false;
            fh.rsv3 = false;
            fh.len = payload.size();
            fh.mask = !is_server_role;
            if (fh.mask)
            {
                fh.key = create_mask();
            }
            std::string out;
            out.reserve(14 + payload.size());
            append_frame_header(out, fh);
            if (!payload.empty())
            {
                auto const start = out.size();
                out.append(payload.data(), payload.size());
                if (fh.mask)
                {
                    prepared_key key;
                    prepare_key(key, fh.key);
                    mask_inplace(out.data() + start, payload.size(), key);
                }
            }
            return out;
        }

        // 复刻 Beast impl_type::write_close
        std::string
        serialize_close(close_reason const& cr2)
        {
            frame_header fh;
            fh.op = opcode::close;
            fh.fin = true;
            fh.rsv1 = false;
            fh.rsv2 = false;
            fh.rsv3 = false;
            fh.len = (cr2.code == close_code::none) ? 0 : (2 + cr2.reason.size());
            fh.mask = !is_server_role;
            if (fh.mask)
            {
                fh.key = create_mask();
            }
            std::string out;
            out.reserve(14 + fh.len);
            append_frame_header(out, fh);
            if (fh.len != 0)
            {
                auto const start = out.size();
                out.push_back(static_cast<char>((cr2.code >> 8) & 0xff));
                out.push_back(static_cast<char>(cr2.code & 0xff));
                out.append(cr2.reason);
                if (fh.mask)
                {
                    prepared_key key;
                    prepare_key(key, fh.key);
                    mask_inplace(out.data() + start, out.size() - start, key);
                }
            }
            return out;
        }

        // 追加单帧到输出缓冲（不直接写 socket，便于一条消息的所有分片合成一次写出）。
        void
        append_frame(std::string& out, opcode op, bool fin, std::string_view payload, bool mask)
        {
            frame_header fh;
            fh.op = op;
            fh.fin = fin;
            fh.rsv1 = false;
            fh.rsv2 = false;
            fh.rsv3 = false;
            fh.len = payload.size();
            fh.mask = mask;
            if (fh.mask)
            {
                fh.key = create_mask();
            }
            out.reserve(out.size() + 14 + payload.size());
            append_frame_header(out, fh);
            if (!payload.empty())
            {
                auto const start = out.size();
                out.append(payload.data(), payload.size());
                if (fh.mask)
                {
                    prepared_key key;
                    prepare_key(key, fh.key);
                    mask_inplace(out.data() + start, payload.size(), key);
                }
            }
        }

        void
        append_message_frames(std::string& out, std::string_view data, bool binary)
        {
            bool const mask = !is_server_role;
            opcode const op = binary ? opcode::binary : opcode::text;
            if (!wr_frag_opt || data.size() <= wr_buf_opt)
            {
                append_frame(out, op, true, data, mask);
                return;
            }
            std::size_t off = 0;
            while (off < data.size())
            {
                auto const n = (std::min)(wr_buf_opt, data.size() - off);
                auto const fin = (off + n == data.size());
                append_frame(out, off == 0 ? op : opcode::cont, fin, data.substr(off, n), mask);
                off += n;
            }
        }

        // ---- 状态辅助 ----

        void
        open_reset(bool server_role)
        {
            is_server_role = server_role;
            status_ = status::open;
            rd_remain = 0;
            rd_cont = false;
            rd_done = true;
            rd_fh = frame_header {};
            rd_close = false;
            rd_size = 0;
            rd_op = opcode::text;
            rd_utf8.reset();
            cr = close_reason {};
            wr_close = false;
            wr_cont = false;
        }

        void
        impl_close() noexcept
        {
            rx.clear();
            rx_pos = 0;
            out_batch_.clear();
            rd_remain = 0;
            rd_cont = false;
            rd_done = true;
            rd_close = false;
            wr_cont = false;
        }

        void
        on_io_error() noexcept
        {
            if (status_ != status::closed)
            {
                status_ = status::failed;
            }
        }

        void
        notify_control(control_kind kind)
        {
            if (control_cb)
            {
                control_cb(kind);
            }
        }

        // ---- 帧头解析（复刻 Beast impl_type::parse_fh） ----
        //
        // 返回 true 表示解析出一个完整帧头（已消耗帧头字节，控制帧的负载保留在缓冲中）；
        // 返回 false 且 ec 为空表示字节不足，需要继续读取；ec 非空表示协议错误。
        bool
        parse_fh(frame_header& fh, boost::system::error_code& ec)
        {
            ec.clear();
            auto const v = unread();
            if (v.size() < 2)
            {
                return false;
            }
            std::size_t need = 0;
            auto const len7 = static_cast<std::uint64_t>(static_cast<unsigned char>(v[1]) & 0x7f);
            switch (len7)
            {
                case 126:
                    need = 2;
                    break;
                case 127:
                    need = 8;
                    break;
                default:
                    need = 0;
            }
            fh.mask = (static_cast<unsigned char>(v[1]) & 0x80) != 0;
            if (fh.mask)
            {
                need += 4;
            }
            if (v.size() - 2 < need)
            {
                return false;
            }
            fh.op = static_cast<opcode>(static_cast<unsigned char>(v[0]) & 0x0f);
            fh.fin = (static_cast<unsigned char>(v[0]) & 0x80) != 0;
            fh.rsv1 = (static_cast<unsigned char>(v[0]) & 0x40) != 0;
            fh.rsv2 = (static_cast<unsigned char>(v[0]) & 0x20) != 0;
            fh.rsv3 = (static_cast<unsigned char>(v[0]) & 0x10) != 0;

            switch (fh.op)
            {
                case opcode::binary:
                case opcode::text:
                    if (rd_cont)
                    {
                        // new data frame when continuation expected
                        ec = make_error_code(error::bad_data_frame);
                        return false;
                    }
                    // permessage-deflate 未启用：rd_deflated(rsv1) 要求 rsv1 为 0
                    if (fh.rsv1 || fh.rsv2 || fh.rsv3)
                    {
                        // reserved bits not cleared
                        ec = make_error_code(error::bad_reserved_bits);
                        return false;
                    }
                    break;

                case opcode::cont:
                    if (!rd_cont)
                    {
                        // continuation without an active message
                        ec = make_error_code(error::bad_continuation);
                        return false;
                    }
                    if (fh.rsv1 || fh.rsv2 || fh.rsv3)
                    {
                        ec = make_error_code(error::bad_reserved_bits);
                        return false;
                    }
                    break;

                default:
                    if (is_reserved(fh.op))
                    {
                        // reserved opcode
                        ec = make_error_code(error::bad_opcode);
                        return false;
                    }
                    if (!fh.fin)
                    {
                        // fragmented control message
                        ec = make_error_code(error::bad_control_fragment);
                        return false;
                    }
                    if (len7 > 125)
                    {
                        // invalid length for control message
                        ec = make_error_code(error::bad_control_size);
                        return false;
                    }
                    if (fh.rsv1 || fh.rsv2 || fh.rsv3)
                    {
                        // reserved bits not cleared
                        ec = make_error_code(error::bad_reserved_bits);
                        return false;
                    }
                    break;
            }
            if (is_server_role && !fh.mask)
            {
                // unmasked frame from client
                ec = make_error_code(error::bad_unmasked_frame);
                return false;
            }
            if (!is_server_role && fh.mask)
            {
                // masked frame from server
                ec = make_error_code(error::bad_masked_frame);
                return false;
            }
            if (is_control(fh.op) && (v.size() - 2) < need + len7)
            {
                // Make the entire control frame payload
                // get read in before we return `true`
                return false;
            }
            std::size_t off = 2;
            switch (len7)
            {
                case 126:
                {
                    auto const len_be = static_cast<std::uint16_t>((static_cast<unsigned char>(v[2]) << 8)
                                                                   | static_cast<unsigned char>(v[3]));
                    fh.len = len_be;
                    off = 4;
                    if (fh.len < 126)
                    {
                        // length not canonical
                        ec = make_error_code(error::bad_size);
                        return false;
                    }
                    break;
                }
                case 127:
                {
                    std::uint64_t len_be = 0;
                    for (int i = 0; i < 8; ++i)
                    {
                        len_be = (len_be << 8) | static_cast<unsigned char>(v[2 + i]);
                    }
                    fh.len = len_be;
                    off = 10;
                    if (fh.len < 65536)
                    {
                        // length not canonical
                        ec = make_error_code(error::bad_size);
                        return false;
                    }
                    if (fh.len >> 63)
                    {
                        // most significant bit must be 0
                        ec = make_error_code(error::bad_size);
                        return false;
                    }
                    break;
                }
                default:
                    fh.len = len7;
                    break;
            }
            if (fh.mask)
            {
                fh.key = static_cast<std::uint32_t>(static_cast<unsigned char>(v[off]))
                         | (static_cast<std::uint32_t>(static_cast<unsigned char>(v[off + 1])) << 8)
                         | (static_cast<std::uint32_t>(static_cast<unsigned char>(v[off + 2])) << 16)
                         | (static_cast<std::uint32_t>(static_cast<unsigned char>(v[off + 3])) << 24);
                prepare_key(rd_key, fh.key);
                off += 4;
            }
            else
            {
                fh.key = 0;
            }
            if (!is_control(fh.op))
            {
                if (fh.op != opcode::cont)
                {
                    rd_size = 0;
                    rd_op = fh.op;
                }
                else
                {
                    if (rd_size > (std::numeric_limits<std::uint64_t>::max)() - fh.len)
                    {
                        // message size exceeds configured limit
                        ec = make_error_code(error::message_too_big);
                        return false;
                    }
                }
                if (rd_msg_max != 0 && sum_exceeds(rd_size, fh.len, rd_msg_max))
                {
                    // message size exceeds configured limit
                    ec = make_error_code(error::message_too_big);
                    return false;
                }
                rd_cont = !fh.fin;
                rd_remain = fh.len;
            }
            consume(off);
            ec.clear();
            return true;
        }

        // 批量读提前返回判据：缓冲中是否已有一个完整帧（含头、扩展长度、掩码键与负载）。
        bool
        has_complete_frame_buffered() const noexcept
        {
            auto const v = unread();
            if (v.size() < 2)
            {
                return false;
            }
            auto const b1 = static_cast<unsigned char>(v[1]);
            auto const len7 = b1 & 0x7f;
            std::size_t need = 0;
            if (len7 == 126)
            {
                need = 2;
            }
            else if (len7 == 127)
            {
                need = 8;
            }
            if ((b1 & 0x80) != 0)
            {
                need += 4;
            }
            if (v.size() - 2 < need)
            {
                return false;
            }
            std::uint64_t len = len7;
            if (len7 == 126)
            {
                len = (static_cast<std::uint64_t>(static_cast<unsigned char>(v[2])) << 8)
                      | static_cast<unsigned char>(v[3]);
            }
            else if (len7 == 127)
            {
                len = 0;
                for (int i = 0; i < 8; ++i)
                {
                    len = (len << 8) | static_cast<unsigned char>(v[2 + i]);
                }
                if (len >> 63)
                {
                    // 非法长度：下一次 parse_fh 会报协议错误。
                    return true;
                }
            }
            return v.size() - 2 - need >= len;
        }

        // ---- 发送控制帧（ping/pong） ----

        net::awaitable<void>
        send_control(opcode op, std::string_view payload, boost::system::error_code& ec)
        {
            ec.clear();
            if (status_ != status::open)
            {
                ec = net::error::make_error_code(net::error::operation_aborted);
                co_return;
            }
            auto guard = co_await write_mutex.lock();
            if (!guard)
            {
                ec = net::error::make_error_code(net::error::operation_aborted);
                co_return;
            }
            if (status_ != status::open)
            {
                ec = net::error::make_error_code(net::error::operation_aborted);
                co_return;
            }
            if (batching_)
            {
                append_frame(out_batch_, op, true, payload, !is_server_role);
                if (out_batch_.size() >= batch_flush_limit)
                {
                    co_await flush_batch_locked(ec);
                }
                co_return;
            }
            auto const frame = serialize_control(op, payload);
            co_await write_all(frame, ec);
            if (ec)
            {
                if (status_ != status::closed)
                {
                    status_ = status::failed;
                }
            }
        }

        // ---- 整条消息写出（复刻 Beast write_some 非压缩分支，含默认 4096 自动分片） ----

        net::awaitable<void>
        write_message(std::string_view data, bool binary, boost::system::error_code& ec)
        {
            ec.clear();
            if (status_ != status::open)
            {
                ec = net::error::make_error_code(net::error::operation_aborted);
                co_return;
            }
            auto guard = co_await write_mutex.lock();
            if (!guard)
            {
                ec = net::error::make_error_code(net::error::operation_aborted);
                co_return;
            }
            if (status_ != status::open)
            {
                ec = net::error::make_error_code(net::error::operation_aborted);
                co_return;
            }
            if (batching_)
            {
                append_message_frames(out_batch_, data, binary);
                if (out_batch_.size() >= batch_flush_limit)
                {
                    co_await flush_batch_locked(ec);
                }
                co_return;
            }
            std::string out;
            auto const frames = (!wr_frag_opt || data.size() <= wr_buf_opt)
                                    ? std::size_t { 1 }
                                    : (data.size() + wr_buf_opt - 1) / wr_buf_opt;
            out.reserve(data.size() + frames * 14);
            append_message_frames(out, data, binary);
            co_await write_all(out, ec);
            if (ec && status_ != status::closed)
            {
                status_ = status::failed;
            }
        }

        // ---- 关闭握手的传输层 teardown（复刻 Beast websocket::teardown） ----

        net::awaitable<void>
        tcp_teardown(boost::system::error_code& ec)
        {
            ec.clear();
            auto& sock = http.socket();
            if (is_server_role)
            {
                sock.shutdown(net::socket_base::shutdown_send, ec);
                if (ec)
                {
                    co_return;
                }
            }
            for (;;)
            {
                char buf[2048];
                auto const n = co_await sock.async_read_some(net::buffer(buf, sizeof(buf)), util::net_awaitable[ec]);
                if (ec)
                {
                    if (ec != net::error::eof)
                    {
                        co_return;
                    }
                    ec.clear();
                    break;
                }
                if (n == 0)
                {
                    // happens sometimes
                    break;
                }
            }
            if (!is_server_role)
            {
                sock.shutdown(net::socket_base::shutdown_send, ec);
                if (ec)
                {
                    co_return;
                }
            }
            sock.close(ec);
        }

        net::awaitable<void>
        teardown(boost::system::error_code& ec)
        {
            ec.clear();
            boost::system::error_code shutdown_ec;
            if (http.is_ssl())
            {
                co_await http.async_shutdown(shutdown_ec);
            }
            boost::system::error_code tcp_ec;
            co_await tcp_teardown(tcp_ec);
            if (shutdown_ec)
            {
                ec = shutdown_ec;
            }
            else
            {
                ec = tcp_ec;
            }
        }

        // _Fail the WebSocket Connection_ / 完成关闭握手后 teardown。
        // code != none 且尚未发过 close 帧时先发送 close 帧；ev 为成功收尾时要上报的错误码。
        net::awaitable<void>
        finish_close(std::uint16_t code, boost::system::error_code ev, boost::system::error_code& ec)
        {
            ec.clear();
            status_ = status::closing;
            {
                auto guard = co_await write_mutex.lock();
                if (!guard)
                {
                    ec = ev ? ev : make_error_code(error::closed);
                    co_return;
                }
                // 关闭帧之前先把回调期攒下的出站数据落地，避免被 close 帧超越。
                co_await flush_batch_locked(ec);
                if (ec)
                {
                    co_return;
                }
                if (!wr_close)
                {
                    wr_close = true;
                    if (code != close_code::none)
                    {
                        close_reason cr2;
                        cr2.code = code;
                        auto const frame = serialize_close(cr2);
                        co_await write_all(frame, ec);
                        if (ec)
                        {
                            if (status_ != status::closed)
                            {
                                status_ = status::failed;
                            }
                            co_return;
                        }
                    }
                }
            }
            co_await teardown(ec);
            if (ec == net::error::eof)
            {
                // Rationale: ssl async_shutdown may complete with eof
                ec.clear();
            }
            if (!ec)
            {
                ec = ev;
            }
            if (ec && ec != make_error_code(error::closed))
            {
                status_ = status::failed;
            }
            else
            {
                status_ = status::closed;
            }
            impl_close();
        }

        // 关闭阶段（已发送 close 帧）读取并丢弃帧直到收到对端 close 帧，然后 teardown。
        // success_ec: 正常完成关闭握手时要返回的错误（read 路径为 error::closed，close 操作为空）。
        net::awaitable<void>
        wait_for_close_frame(boost::system::error_code success_ec, boost::system::error_code& ec)
        {
            // 丢弃当前未读完的数据帧负载
            while (rd_remain > 0)
            {
                auto const v = unread();
                if (v.empty())
                {
                    co_await read_more(ec);
                    if (ec)
                    {
                        on_io_error();
                        co_return;
                    }
                    continue;
                }
                auto const n = static_cast<std::size_t>((std::min)(rd_remain, static_cast<std::uint64_t>(v.size())));
                consume(n);
                rd_remain -= n;
            }
            for (;;)
            {
                boost::system::error_code result;
                if (!parse_fh(rd_fh, result))
                {
                    if (result)
                    {
                        // 协议错误：不再发第二个 close 帧（wr_close 已置位），直接 teardown。
                        co_await finish_close(close_code::none, result, ec);
                        co_return;
                    }
                    co_await read_more(ec);
                    if (ec)
                    {
                        on_io_error();
                        co_return;
                    }
                    continue;
                }
                if (is_control(rd_fh.op))
                {
                    if (rd_fh.op != opcode::close)
                    {
                        // 丢弃 ping/pong 帧（负载已完整缓冲）
                        rd_fh.fin = false;
                        consume(static_cast<std::size_t>(rd_fh.len));
                        continue;
                    }
                    rd_close = true;
                    std::string payload(unread().substr(0, static_cast<std::size_t>(rd_fh.len)));
                    if (rd_fh.mask)
                    {
                        prepared_key key = rd_key;
                        mask_inplace(payload.data(), payload.size(), key);
                    }
                    consume(static_cast<std::size_t>(rd_fh.len));
                    close_reason c;
                    boost::system::error_code r;
                    read_close(c, payload.data(), payload.size(), r);
                    if (r)
                    {
                        co_await finish_close(close_code::none, r, ec);
                        co_return;
                    }
                    cr = c;
                    co_await finish_close(close_code::none, success_ec, ec);
                    co_return;
                }
                // 数据帧：丢弃负载
                while (rd_remain > 0)
                {
                    auto const v = unread();
                    if (v.empty())
                    {
                        co_await read_more(ec);
                        if (ec)
                        {
                            on_io_error();
                            co_return;
                        }
                        continue;
                    }
                    auto const n
                        = static_cast<std::size_t>((std::min)(rd_remain, static_cast<std::uint64_t>(v.size())));
                    consume(n);
                    rd_remain -= n;
                }
            }
        }

        // 单条 / 批量读取共用的消息状态机。batch == nullptr 时为单条模式。
        net::awaitable<void>
        read_messages(std::vector<batch_message>* batch, std::string& single_out, boost::system::error_code& ec)
        {
            ec.clear();
            single_out.clear();
            std::string msg;
            auto const is_batch = batch != nullptr;
            std::size_t batch_bytes = 0;
            if (status_ == impl::status::closed || status_ == impl::status::failed)
            {
                ec = net::error::make_error_code(net::error::operation_aborted);
                co_return;
            }
            auto read_guard = co_await read_mutex.lock();
            if (!read_guard)
            {
                ec = net::error::make_error_code(net::error::operation_aborted);
                co_return;
            }
            if (status_ == impl::status::closed || status_ == impl::status::failed)
            {
                ec = net::error::make_error_code(net::error::operation_aborted);
                co_return;
            }

            for (;;)
            {
                if (status_ == impl::status::closing)
                {
                    // close 已启动：本读循环接手丢弃后续帧直到对端 close 帧并 teardown。
                    co_await wait_for_close_frame(make_error_code(error::closed), ec);
                    co_return;
                }

                if (is_batch && !batch->empty() && rd_remain == 0 && rd_done && !has_complete_frame_buffered())
                {
                    co_return;
                }
                if (is_batch && (batch->size() >= batch_max_messages || batch_bytes >= batch_max_bytes))
                {
                    co_return;
                }
                auto& dest = is_batch ? msg : single_out;

                // 需要解析新帧头？
                if (rd_remain == 0 && (!rd_fh.fin || rd_done))
                {
                    boost::system::error_code result;
                    if (!parse_fh(rd_fh, result))
                    {
                        if (result)
                        {
                            // 已解出的消息先交给调用方，协议错误留给下一次读取上报。
                            if (is_batch && !batch->empty())
                            {
                                co_return;
                            }
                            // _Fail the WebSocket Connection_
                            auto const code = (result == make_error_code(error::message_too_big))
                                                  ? close_code::too_big
                                                  : close_code::protocol_error;
                            co_await finish_close(code, result, ec);
                            co_return;
                        }
                        co_await read_more(ec);
                        if (ec)
                        {
                            on_io_error();
                            co_return;
                        }
                        continue;
                    }
                    if (is_control(rd_fh.op))
                    {
                        // Clear this otherwise the next frame will be considered final.
                        rd_fh.fin = false;
                        auto const len = static_cast<std::size_t>(rd_fh.len);
                        std::string payload(unread().substr(0, len));
                        if (rd_fh.mask)
                        {
                            prepared_key key = rd_key;
                            mask_inplace(payload.data(), payload.size(), key);
                        }
                        consume(len);

                        if (rd_fh.op == opcode::ping)
                        {
                            if (wr_close)
                            {
                                // Ignore ping when closing
                                continue;
                            }
                            notify_control(control_kind::ping);
                            co_await send_control(opcode::pong, payload, ec);
                            if (ec)
                            {
                                if (ec == net::error::make_error_code(net::error::operation_aborted)
                                    && status_ == impl::status::closing)
                                {
                                    continue;
                                }
                                if (status_ != impl::status::closed)
                                {
                                    status_ = impl::status::failed;
                                }
                                co_return;
                            }
                            continue;
                        }
                        if (rd_fh.op == opcode::pong)
                        {
                            if (!wr_close)
                            {
                                notify_control(control_kind::pong);
                            }
                            continue;
                        }

                        // Handle close frame
                        rd_close = true;
                        close_reason c;
                        boost::system::error_code r;
                        read_close(c, payload.data(), payload.size(), r);
                        if (r)
                        {
                            // _Fail the WebSocket Connection_
                            co_await finish_close(close_code::protocol_error, r, ec);
                            co_return;
                        }
                        cr = c;
                        auto const code
                            = (c.code == close_code::none) ? static_cast<std::uint16_t>(close_code::normal) : c.code;
                        // _Start the WebSocket Closing Handshake_
                        co_await finish_close(code, make_error_code(error::closed), ec);
                        co_return;
                    }
                    if (rd_fh.len == 0 && !rd_fh.fin)
                    {
                        // Empty non-final frame
                        continue;
                    }
                    rd_done = false;
                }

                if (rd_remain > 0)
                {
                    auto const v = unread();
                    if (v.empty())
                    {
                        co_await read_more(ec);
                        if (ec)
                        {
                            on_io_error();
                            co_return;
                        }
                        continue;
                    }
                    auto const take
                        = static_cast<std::size_t>((std::min)(rd_remain, static_cast<std::uint64_t>(v.size())));
                    auto const old = dest.size();
                    dest.append(v.data(), take);
                    if (rd_fh.mask)
                    {
                        prepared_key key = rd_key;
                        mask_inplace(dest.data() + old, take, key);
                        rd_key = key;
                    }
                    consume(take);
                    rd_remain -= take;
                    if (rd_op == opcode::text)
                    {
                        if (!rd_utf8.write(reinterpret_cast<std::uint8_t const*>(dest.data() + old), take)
                            || (rd_remain == 0 && rd_fh.fin && !rd_utf8.finish()))
                        {
                            // _Fail the WebSocket Connection_
                            co_await finish_close(close_code::bad_payload,
                                                  make_error_code(error::bad_frame_payload),
                                                  ec);
                            co_return;
                        }
                    }
                    rd_size += take;
                    continue;
                }

                if (rd_fh.fin)
                {
                    rd_done = true;
                    if (is_batch)
                    {
                        batch_bytes += msg.size();
                        batch->push_back(batch_message { std::move(msg), rd_op == opcode::binary });
                        msg.clear();
                        continue;
                    }
                    co_return;
                }
                // 非最终帧消费完毕：回到循环顶部解析下一帧（continuation）。
            }
        }
    };

    stream::stream(http_stream&& s, std::string_view prebuffer) : impl_(std::make_unique<impl>(std::move(s), prebuffer))
    {
    }

    stream::stream(stream&& other) noexcept = default;
    stream& stream::operator=(stream&& other) noexcept = default;
    stream::~stream() = default;

    stream::executor_type
    stream::get_executor()
    {
        return impl_->http.get_executor();
    }

    void
    stream::expires_after(net::steady_timer::duration const& expiry_time)
    {
        impl_->http.expires_after(expiry_time);
    }

    void
    stream::expires_never()
    {
        impl_->http.expires_never();
    }

    bool
    stream::is_open() const noexcept
    {
        return impl_ && impl_->status_ == impl::status::open;
    }

    bool
    stream::got_binary() const noexcept
    {
        return impl_ && impl_->rd_op == opcode::binary;
    }

    tcp::socket&
    stream::socket() &
    {
        return impl_->http.socket();
    }

    tcp::socket const&
    stream::socket() const&
    {
        return impl_->http.socket();
    }

    void
    stream::close(boost::system::error_code& ec)
    {
        if (!impl_)
        {
            ec.clear();
            return;
        }
        impl_->status_ = impl::status::closed;
        impl_->out_batch_.clear();
        auto& s = impl_->http.socket();
        s.shutdown(net::socket_base::shutdown_both, ec);
        boost::system::error_code close_ec;
        s.close(close_ec);
        if (!ec)
        {
            ec = close_ec;
        }
    }

    void
    stream::set_control_callback(control_callback_type cb)
    {
        if (impl_)
        {
            impl_->control_cb = std::move(cb);
        }
    }

    net::awaitable<void>
    stream::async_accept(request_message const& req, boost::system::error_code& ec)
    {
        ec.clear();
        auto& self = *impl_;
        if (self.status_ != impl::status::closed)
        {
            ec = make_error_code(error::upgrade_declined);
            co_return;
        }
        self.status_ = impl::status::handshake;

        // 同步构造全部响应（不跨越 co_await 持有 req 引用）。
        auto const ar = build_accept_response(req);

        if (!ar.response_100.empty())
        {
            co_await self.write_all(ar.response_100, ec);
            if (ec)
            {
                self.status_ = impl::status::closed;
                co_return;
            }
        }
        co_await self.write_all(ar.response, ec);
        if (ec)
        {
            self.status_ = impl::status::closed;
            co_return;
        }
        if (ar.result)
        {
            ec = ar.result;
            self.status_ = impl::status::closed;
            co_return;
        }
        self.open_reset(true);
    }

    net::awaitable<void>
    stream::async_handshake(std::string_view target, std::string_view extra_headers, boost::system::error_code& ec)
    {
        ec.clear();
        auto& self = *impl_;
        if (self.status_ == impl::status::open || self.status_ == impl::status::handshake)
        {
            ec = make_error_code(error::upgrade_declined);
            co_return;
        }
        self.status_ = impl::status::handshake;

        auto const key = make_key();
        std::string req;
        req.reserve(256 + extra_headers.size());
        req.append("GET ");
        req.append(target);
        req.append(" HTTP/1.1\r\n");
        req.append("Upgrade: websocket\r\n");
        req.append("Connection: Upgrade\r\n");
        req.append("Sec-WebSocket-Key: ");
        req.append(key);
        req.append("\r\nSec-WebSocket-Version: 13\r\n");
        if (!extra_headers.empty())
        {
            req.append(extra_headers);
            if (!extra_headers.ends_with("\r\n"))
            {
                req.append("\r\n");
            }
        }
        req.append("\r\n");

        co_await self.write_all(req, ec);
        if (ec)
        {
            self.status_ = impl::status::closed;
            co_return;
        }

        std::string head;
        for (;;)
        {
            auto const v = self.unread();
            auto const pos = v.find("\r\n\r\n");
            if (pos != std::string_view::npos)
            {
                head.assign(v.data(), pos + 4);
                self.consume(pos + 4);
                break;
            }
            co_await self.read_more(ec);
            if (ec)
            {
                self.status_ = impl::status::closed;
                co_return;
            }
        }

        boost::system::error_code verr;
        parse_handshake_response(head, key, verr);
        if (verr)
        {
            ec = verr;
            self.status_ = impl::status::closed;
            co_return;
        }
        self.open_reset(false);
    }

    net::awaitable<void>
    stream::async_read(std::string& out, boost::system::error_code& ec)
    {
        ec.clear();
        co_await impl_->read_messages(nullptr, out, ec);
    }

    net::awaitable<void>
    stream::async_read_batch(std::vector<batch_message>& out, boost::system::error_code& ec)
    {
        ec.clear();
        out.clear();
        std::string unused;
        co_await impl_->read_messages(&out, unused, ec);
    }

    net::awaitable<void>
    stream::async_write(std::string_view data, bool binary, boost::system::error_code& ec)
    {
        ec.clear();
        co_await impl_->write_message(data, binary, ec);
    }

    void
    stream::begin_batch() noexcept
    {
        if (impl_)
        {
            impl_->batching_ = true;
        }
    }

    void
    stream::end_batch() noexcept
    {
        if (impl_)
        {
            impl_->batching_ = false;
        }
    }

    net::awaitable<void>
    stream::flush_batch(boost::system::error_code& ec)
    {
        ec.clear();
        auto& self = *impl_;
        auto guard = co_await self.write_mutex.lock();
        if (!guard)
        {
            ec = net::error::make_error_code(net::error::operation_aborted);
            co_return;
        }
        co_await self.flush_batch_locked(ec);
    }

    net::awaitable<void>
    stream::async_ping(std::string_view payload, boost::system::error_code& ec)
    {
        ec.clear();
        if (payload.size() > 125)
        {
            ec = net::error::make_error_code(net::error::message_size);
            co_return;
        }
        co_await impl_->send_control(opcode::ping, payload, ec);
    }

    net::awaitable<void>
    stream::async_pong(std::string_view payload, boost::system::error_code& ec)
    {
        ec.clear();
        if (payload.size() > 125)
        {
            ec = net::error::make_error_code(net::error::message_size);
            co_return;
        }
        co_await impl_->send_control(opcode::pong, payload, ec);
    }

    net::awaitable<void>
    stream::async_close(std::string_view reason, boost::system::error_code& ec)
    {
        ec.clear();
        auto& self = *impl_;
        if (self.status_ == impl::status::closed || self.status_ == impl::status::failed)
        {
            ec = net::error::make_error_code(net::error::operation_aborted);
            co_return;
        }

        // 发送 close 帧（与 read 路径的 close 帧发送、ping/pong 通过 write_mutex 串行）。
        {
            auto guard = co_await self.write_mutex.lock();
            if (!guard)
            {
                ec = net::error::make_error_code(net::error::operation_aborted);
                co_return;
            }
            if (self.status_ == impl::status::closed || self.status_ == impl::status::failed)
            {
                ec = net::error::make_error_code(net::error::operation_aborted);
                co_return;
            }
            if (self.wr_close)
            {
                // 不能调用 close 两次（对齐 Beast close_op 的 !wr_close 前提）
                ec = net::error::make_error_code(net::error::operation_aborted);
                co_return;
            }
            self.wr_close = true;
            self.status_ = impl::status::closing;

            // 先冲刷回调期合批缓冲：数据帧必须排在 close 帧之前。
            co_await self.flush_batch_locked(ec);
            if (ec)
            {
                co_return;
            }

            close_reason cr;
            cr.code = close_code::normal;
            auto const body = reason.substr(0, (std::min)(reason.size(), std::size_t { 123 }));
            cr.reason.assign(body.data(), body.size());
            auto const frame = self.serialize_close(cr);
            co_await self.write_all(frame, ec);
            if (ec)
            {
                if (self.status_ != impl::status::closed)
                {
                    self.status_ = impl::status::failed;
                }
                co_return;
            }
        }

        // 若有进行中的读操作，让它接手收尾（匹配 Beast 的 rd_block 交接）；否则由本操作读取。
        auto read_guard = co_await self.read_mutex.lock();
        if (!read_guard)
        {
            ec = net::error::make_error_code(net::error::operation_aborted);
            co_return;
        }
        if (self.status_ == impl::status::closed || self.status_ == impl::status::failed)
        {
            // 读操作已经完成 teardown 并关闭了连接
            ec = net::error::make_error_code(net::error::operation_aborted);
            co_return;
        }
        if (self.rd_close)
        {
            co_await self.finish_close(close_code::none, {}, ec);
            co_return;
        }
        co_await self.wait_for_close_frame({}, ec);
    }
} // namespace httplib::websocket
