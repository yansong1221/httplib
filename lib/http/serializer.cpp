#include "http/serializer.h"
#include "http/error.h"
#include "stream/http_stream.hpp"
#include <algorithm>
#include <charconv>
#include <type_traits>

namespace httplib::http
{
    namespace
    {
        constexpr char kCrlf[] = "\r\n";
        constexpr char kLastChunk[] = "0\r\n\r\n";
        constexpr std::size_t kCrlfLen = 2;
        constexpr std::size_t kLastChunkLen = 5;
    } // namespace

    template <class Message>
    serializer<Message>::serializer(Message& msg)
        : msg_(msg)
        , header_buf_(msg.resource())
        , header_cache_(init_cache(msg.resource()))
    {
        // 典型响应头约 150~250 字节：预留一次，避免首个请求在 arena 上多次扩容。
        header_buf_.reserve(256);
    }

    template <class Message>
    void
    serializer<Message>::ensure_header_built()
    {
        if (header_built_)
        {
            return;
        }
        build_header();
        chunked_ = msg_.chunked();
        header_built_ = true;
    }

    template <class Message>
    void
    serializer<Message>::build_header()
    {
        char num[16];
        auto append_unsigned = [&](unsigned v)
        {
            auto const r = std::to_chars(num, num + sizeof(num), v);
            header_buf_.append(num, r.ptr);
        };
        auto append_entry = [&](std::string_view name, std::string_view value)
        {
            header_buf_.append(name.data(), name.size());
            header_buf_.append(": ");
            header_buf_.append(value.data(), value.size());
            header_buf_.append(kCrlf, kCrlfLen);
        };

        unsigned const version = msg_.version();
        if constexpr (std::is_same_v<Message, response_message>)
        {
            auto& cache = header_cache_;
            int const result = msg_.result_int();
            std::string_view const reason = msg_.reason();
            bool const hit = cache.count != 0 && cache.version == version && cache.result == result
                             && cache.reason == reason && msg_.size() >= cache.count && [&]()
            {
                auto it = msg_.begin();
                for (std::size_t i = 0; i < cache.count; ++i, ++it)
                {
                    if (it->name_string() != std::string_view(cache.names[i])
                        || it->value() != std::string_view(cache.values[i]))
                    {
                        return false;
                    }
                }
                return true;
            }();
            if (hit)
            {
                header_buf_.assign(cache.prefix.data(), cache.prefix.size());
                auto it = msg_.begin() + static_cast<std::ptrdiff_t>(cache.count);
                for (auto last = msg_.end(); it != last; ++it)
                {
                    append_entry(it->name_string(), it->value());
                }
                header_buf_.append(kCrlf, kCrlfLen);
                return;
            }

            header_buf_.clear();
            if (version == 11)
            {
                header_buf_.append("HTTP/1.1 ", 9);
            }
            else
            {
                header_buf_.append("HTTP/");
                append_unsigned(version / 10);
                header_buf_.push_back('.');
                append_unsigned(version % 10);
                header_buf_.push_back(' ');
            }
            append_unsigned(static_cast<unsigned>(result));
            header_buf_.push_back(' ');
            header_buf_.append(reason.data(), reason.size());
            header_buf_.append(kCrlf, kCrlfLen);

            cache.count = (std::min)(std::size_t { 2 }, msg_.size());
            cache.version = version;
            cache.result = result;
            cache.reason.assign(reason.data(), reason.size());
            std::size_t prefix_len = header_buf_.size();
            std::size_t idx = 0;
            for (auto const& e : msg_)
            {
                append_entry(e.name_string(), e.value());
                if (idx < cache.count)
                {
                    cache.names[idx].assign(e.name_string());
                    cache.values[idx].assign(e.value());
                    if (idx + 1 == cache.count)
                    {
                        prefix_len = header_buf_.size();
                    }
                }
                ++idx;
            }
            cache.prefix.assign(header_buf_.data(), prefix_len);
            header_buf_.append(kCrlf, kCrlfLen);
            return;
        }
        else
        {
            header_buf_.clear();
            auto const method = msg_.method_string();
            header_buf_.append(method.data(), method.size());
            header_buf_.push_back(' ');
            auto const target = msg_.target();
            header_buf_.append(target.data(), target.size());
            if (version == 11)
            {
                header_buf_.append(" HTTP/1.1\r\n", 11);
            }
            else
            {
                header_buf_.append(" HTTP/");
                append_unsigned(version / 10);
                header_buf_.push_back('.');
                append_unsigned(version % 10);
                header_buf_.append(kCrlf, kCrlfLen);
            }

            for (auto const& e : msg_)
            {
                append_entry(e.name_string(), e.value());
            }
            header_buf_.append(kCrlf, kCrlfLen);
        }
    }

    template <class Message>
    void
    serializer<Message>::add_piece(net::const_buffer buf, piece_kind kind)
    {
        bufs_[piece_count_] = buf;
        kinds_[piece_count_] = kind;
        ++piece_count_;
    }

    template <class Message>
    void
    serializer<Message>::add_body_pieces(typename Message::body_value_type& body)
    {
        if (!body.parts.empty())
        {
            for (auto const& part : body.parts)
            {
                if (part.size() != 0)
                {
                    add_piece(part, piece_kind::body);
                }
            }
            return;
        }
        add_piece(net::const_buffer(body.data, body.size), piece_kind::body);
    }

    template <class Message>
    void
    serializer<Message>::format_chunk_prefix(std::size_t size)
    {
        auto const r = std::to_chars(chunk_prefix_, chunk_prefix_ + sizeof(chunk_prefix_), size, 16);
        chunk_prefix_len_ = static_cast<std::size_t>(r.ptr - chunk_prefix_);
        chunk_prefix_[chunk_prefix_len_++] = '\r';
        chunk_prefix_[chunk_prefix_len_++] = '\n';
    }

    template <class Message>
    void
    serializer<Message>::prepare_header()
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

    template <class Message>
    void
    serializer<Message>::prepare(boost::system::error_code& ec)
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
        if (split_ && !header_done_)
        {
            return;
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
                        ec = error::need_buffer;
                    }
                    return;
                }
                add_piece(net::const_buffer(kLastChunk, kLastChunkLen), piece_kind::other);
                complete_pending_ = true;
                return;
            }
            format_chunk_prefix(body.size);
            add_piece(net::const_buffer(chunk_prefix_, chunk_prefix_len_), piece_kind::other);
            add_body_pieces(body);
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
                    ec = error::need_buffer;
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
        add_body_pieces(body);
        if (!body.more)
        {
            complete_pending_ = true;
        }
    }

    template <class Message>
    std::span<net::const_buffer const>
    serializer<Message>::buffers() const noexcept
    {
        return { bufs_.data() + piece_head_, piece_count_ - piece_head_ };
    }

    template <class Message>
    void
    serializer<Message>::consume(std::size_t n)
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
                if (body.parts.empty() && body.data != nullptr)
                {
                    body.data = static_cast<char*>(body.data) + take;
                }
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

    template class serializer<request_message>;
    template class serializer<response_message>;

    namespace
    {
        template <class Serializer>
        net::awaitable<void>
        write_header_impl(http_stream& stream, Serializer& sr, boost::system::error_code& ec)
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
                auto const n = co_await stream.async_write_some_batch(bufs, ec);
                if (ec)
                {
                    co_return;
                }
                sr.consume(n);
            }
        }

        template <class Serializer>
        net::awaitable<void>
        write_message_impl(http_stream& stream, Serializer& sr, boost::system::error_code& ec)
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
                auto const n = co_await stream.async_write_some_batch(bufs, ec);
                if (ec)
                {
                    co_return;
                }
                sr.consume(n);
            }
        }
    } // namespace

    net::awaitable<void>
    async_write_response_header(http_stream& stream, response_serializer& sr, boost::system::error_code& ec)
    {
        return write_header_impl(stream, sr, ec);
    }

    net::awaitable<void>
    async_write_response(http_stream& stream, response_serializer& sr, boost::system::error_code& ec)
    {
        return write_message_impl(stream, sr, ec);
    }

    net::awaitable<void>
    async_write_request_header(http_stream& stream, request_serializer& sr, boost::system::error_code& ec)
    {
        return write_header_impl(stream, sr, ec);
    }

    net::awaitable<void>
    async_write_request(http_stream& stream, request_serializer& sr, boost::system::error_code& ec)
    {
        return write_message_impl(stream, sr, ec);
    }

    net::awaitable<std::size_t>
    async_write_request_some(http_stream& stream, request_serializer& sr, boost::system::error_code& ec)
    {
        ec.clear();
        if (sr.is_done())
        {
            co_return 0;
        }
        sr.prepare(ec);
        if (ec)
        {
            co_return 0;
        }
        if (sr.is_done())
        {
            co_return 0;
        }
        auto const bufs = sr.buffers();
        if (bufs.empty())
        {
            co_return 0;
        }
        auto const n = co_await stream.async_write_some_batch(bufs, ec);
        if (ec)
        {
            co_return 0;
        }
        sr.consume(n);
        co_return n;
    }
} // namespace httplib::http
