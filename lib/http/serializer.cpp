#include "http/serializer.h"
#include "beast_alias.hpp"
#include "stream/http_stream.hpp"
#include <algorithm>
#include <boost/beast/http/error.hpp>
#include <charconv>

namespace httplib::detail
{
    namespace
    {
        constexpr char kCrlf[] = "\r\n";
        constexpr char kLastChunk[] = "0\r\n\r\n";
        constexpr std::size_t kCrlfLen = 2;
        constexpr std::size_t kLastChunkLen = 5;
    } // namespace

    response_serializer::response_serializer(response_message& msg) : msg_(msg), header_buf_(msg.resource()) {}

    void
    response_serializer::ensure_header_built()
    {
        if (header_built_)
        {
            return;
        }
        build_header();
        chunked_ = msg_.chunked();
        header_built_ = true;
    }

    void
    response_serializer::build_header()
    {
        header_buf_.clear();
        char num[16];
        auto append_unsigned = [&](unsigned v)
        {
            auto const r = std::to_chars(num, num + sizeof(num), v);
            header_buf_.append(num, r.ptr);
        };

        unsigned const version = msg_.version();
        header_buf_.append("HTTP/");
        append_unsigned(version / 10);
        header_buf_.push_back('.');
        append_unsigned(version % 10);
        header_buf_.push_back(' ');
        append_unsigned(msg_.result_int());
        header_buf_.push_back(' ');
        auto const phrase = msg_.reason();
        header_buf_.append(phrase.data(), phrase.size());
        header_buf_.append(kCrlf, kCrlfLen);

        for (auto const& e : msg_)
        {
            auto const name = e.name_string();
            auto const value = e.value();
            header_buf_.append(name.data(), name.size());
            header_buf_.append(": ");
            header_buf_.append(value.data(), value.size());
            header_buf_.append(kCrlf, kCrlfLen);
        }
        header_buf_.append(kCrlf, kCrlfLen);
    }

    void
    response_serializer::add_piece(net::const_buffer buf, piece_kind kind)
    {
        bufs_[piece_count_] = buf;
        kinds_[piece_count_] = kind;
        ++piece_count_;
    }

    void
    response_serializer::format_chunk_prefix(std::size_t size)
    {
        auto const r = std::to_chars(chunk_prefix_, chunk_prefix_ + sizeof(chunk_prefix_), size, 16);
        chunk_prefix_len_ = static_cast<std::size_t>(r.ptr - chunk_prefix_);
        chunk_prefix_[chunk_prefix_len_++] = '\r';
        chunk_prefix_[chunk_prefix_len_++] = '\n';
    }

    void
    response_serializer::prepare_header()
    {
        if (piece_head_ < piece_count_)
        {
            return;
        }
        piece_head_ = piece_count_ = 0;
        if (done_)
        {
            return;
        }
        ensure_header_built();
        if (header_done_)
        {
            return;
        }
        if (header_off_ < header_buf_.size())
        {
            add_piece(net::const_buffer(header_buf_.data() + header_off_, header_buf_.size() - header_off_),
                      piece_kind::header);
        }
    }

    void
    response_serializer::prepare(boost::system::error_code& ec)
    {
        ec = {};
        if (piece_head_ < piece_count_)
        {
            return;
        }
        piece_head_ = piece_count_ = 0;
        if (done_)
        {
            return;
        }
        ensure_header_built();

        if (!header_done_ && header_off_ < header_buf_.size())
        {
            add_piece(net::const_buffer(header_buf_.data() + header_off_, header_buf_.size() - header_off_),
                      piece_kind::header);
        }

        auto& body = msg_.body();
        if (chunked_)
        {
            if (body.size == 0)
            {
                if (body.more)
                {
                    if (piece_count_ == 0)
                    {
                        ec = http::error::need_buffer;
                    }
                    return;
                }
                add_piece(net::const_buffer(kLastChunk, kLastChunkLen), piece_kind::other);
                complete_pending_ = true;
                return;
            }
            format_chunk_prefix(body.size);
            add_piece(net::const_buffer(chunk_prefix_, chunk_prefix_len_), piece_kind::other);
            add_piece(net::const_buffer(body.data, body.size), piece_kind::body);
            add_piece(net::const_buffer(kCrlf, kCrlfLen), piece_kind::other);
            if (!body.more)
            {
                add_piece(net::const_buffer(kLastChunk, kLastChunkLen), piece_kind::other);
                complete_pending_ = true;
            }
            return;
        }

        // 非 chunked：body 字节原样写出（Content-Length / HTTP/1.0 关连接定界由 header 决定）。
        if (body.size == 0)
        {
            if (body.more)
            {
                if (piece_count_ == 0)
                {
                    ec = http::error::need_buffer;
                }
                return;
            }
            if (piece_count_ == 0)
            {
                done_ = true;
            }
            else
            {
                complete_pending_ = true;
            }
            return;
        }
        add_piece(net::const_buffer(body.data, body.size), piece_kind::body);
        if (!body.more)
        {
            complete_pending_ = true;
        }
    }

    std::span<net::const_buffer const>
    response_serializer::buffers() const noexcept
    {
        return { bufs_.data() + piece_head_, piece_count_ - piece_head_ };
    }

    void
    response_serializer::consume(std::size_t n)
    {
        while (n > 0 && piece_head_ < piece_count_)
        {
            auto const avail = bufs_[piece_head_].size();
            auto const take = (std::min)(n, avail);
            auto const kind = kinds_[piece_head_];
            if (take == avail)
            {
                ++piece_head_;
            }
            else
            {
                bufs_[piece_head_] = bufs_[piece_head_] + take;
            }
            if (kind == piece_kind::header)
            {
                header_off_ += take;
                if (header_off_ >= header_buf_.size())
                {
                    header_done_ = true;
                }
            }
            else if (kind == piece_kind::body)
            {
                auto& body = msg_.body();
                body.data = static_cast<char*>(body.data) + take;
                body.size -= take;
            }
            n -= take;
        }
        if (piece_head_ == piece_count_)
        {
            piece_head_ = 0;
            piece_count_ = 0;
            if (complete_pending_)
            {
                complete_pending_ = false;
                done_ = true;
            }
        }
    }

    net::awaitable<void>
    async_write_response_header(http_stream& stream, response_serializer& sr, boost::system::error_code& ec)
    {
        ec.clear();
        while (!sr.is_header_done())
        {
            sr.prepare_header();
            auto const bufs = sr.buffers();
            if (bufs.empty())
            {
                co_return;
            }
            auto const n = co_await stream.async_write_some(bufs, util::net_awaitable[ec]);
            if (ec)
            {
                co_return;
            }
            sr.consume(n);
        }
    }

    net::awaitable<void>
    async_write_response(http_stream& stream, response_serializer& sr, boost::system::error_code& ec)
    {
        ec.clear();
        for (;;)
        {
            if (sr.is_done())
            {
                co_return;
            }
            sr.prepare(ec);
            if (ec)
            {
                co_return;
            }
            if (sr.is_done())
            {
                co_return;
            }
            auto const bufs = sr.buffers();
            if (bufs.empty())
            {
                co_return;
            }
            auto const n = co_await stream.async_write_some(bufs, util::net_awaitable[ec]);
            if (ec)
            {
                co_return;
            }
            sr.consume(n);
        }
    }
} // namespace httplib::detail
