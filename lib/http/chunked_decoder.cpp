#include "http/chunked_decoder.h"
#include <algorithm>
#include <cstring>
#include <limits>

namespace httplib::http
{
    namespace
    {
        inline int
        hex_value(char c) noexcept
        {
            if (c >= '0' && c <= '9')
            {
                return c - '0';
            }
            if (c >= 'a' && c <= 'f')
            {
                return c - 'a' + 10;
            }
            if (c >= 'A' && c <= 'F')
            {
                return c - 'A' + 10;
            }
            return -1;
        }
    } // namespace

    void
    chunked_decoder::reset() noexcept
    {
        state_ = state::size_start;
        chunk_size_ = 0;
        remaining_ = 0;
    }

    chunked_decoder::result
    chunked_decoder::feed(char const* data,
                          std::size_t len,
                          char* out,
                          std::size_t out_capacity,
                          std::uint64_t& body_bytes,
                          std::uint64_t body_limit,
                          boost::system::error_code& ec)
    {
        ec.clear();
        result res;
        if (state_ == state::done || len == 0)
        {
            return res;
        }

        std::size_t src = 0;
        while (src < len)
        {
            switch (state_)
            {
                case state::size_start:
                {
                    int const v = hex_value(data[src]);
                    if (v < 0)
                    {
                        ec = make_error_code(error::bad_chunk);
                        res.consumed = src;
                        res.produced = 0;
                        return res;
                    }
                    chunk_size_ = static_cast<std::uint64_t>(v);
                    ++src;
                    state_ = state::size_hex;
                    break;
                }
                case state::size_hex:
                {
                    char const c = data[src];
                    int const v = hex_value(c);
                    if (v >= 0)
                    {
                        if (chunk_size_
                            > (std::numeric_limits<std::uint64_t>::max() - static_cast<std::uint64_t>(v)) / 16u)
                        {
                            ec = make_error_code(error::bad_chunk);
                            res.consumed = src;
                            return res;
                        }
                        chunk_size_ = chunk_size_ * 16u + static_cast<std::uint64_t>(v);
                        ++src;
                        break;
                    }
                    if (c == ';' || c == ' ' || c == '\t')
                    {
                        ++src;
                        state_ = state::size_ext;
                        break;
                    }
                    if (c == '\r')
                    {
                        ++src;
                        state_ = state::size_lf;
                        break;
                    }
                    ec = make_error_code(error::bad_chunk);
                    res.consumed = src;
                    return res;
                }
                case state::size_ext:
                {
                    if (data[src] == '\n')
                    {
                        ++src;
                        if (chunk_size_ == 0)
                        {
                            state_ = state::trailer_start;
                        }
                        else
                        {
                            remaining_ = chunk_size_;
                            state_ = state::data;
                        }
                    }
                    else if (data[src] == '\r')
                    {
                        ++src;
                        state_ = state::size_lf;
                    }
                    else
                    {
                        ++src;
                    }
                    break;
                }
                case state::size_lf:
                {
                    if (data[src] != '\n')
                    {
                        ec = make_error_code(error::bad_chunk);
                        res.consumed = src;
                        return res;
                    }
                    ++src;
                    if (chunk_size_ == 0)
                    {
                        state_ = state::trailer_start;
                    }
                    else
                    {
                        remaining_ = chunk_size_;
                        state_ = state::data;
                    }
                    break;
                }
                case state::data:
                {
                    if (remaining_ == 0)
                    {
                        state_ = state::data_cr;
                        break;
                    }
                    std::size_t const avail = len - src;
                    std::size_t const out_left = res.produced < out_capacity ? out_capacity - res.produced : 0;
                    if (out_left == 0)
                    {
                        res.consumed = src;
                        return res;
                    }
                    auto const n = static_cast<std::size_t>(
                        std::min<std::uint64_t>(remaining_, std::min<std::uint64_t>(avail, out_left)));
                    if (body_bytes + n > body_limit)
                    {
                        ec = make_error_code(error::body_limit);
                        res.consumed = src;
                        return res;
                    }
                    std::memcpy(out + res.produced, data + src, n);
                    src += n;
                    res.produced += n;
                    remaining_ -= n;
                    body_bytes += n;
                    if (remaining_ == 0)
                    {
                        state_ = state::data_cr;
                    }
                    break;
                }
                case state::data_cr:
                {
                    if (data[src] != '\r')
                    {
                        ec = make_error_code(error::bad_chunk);
                        res.consumed = src;
                        return res;
                    }
                    ++src;
                    state_ = state::data_lf;
                    break;
                }
                case state::data_lf:
                {
                    if (data[src] != '\n')
                    {
                        ec = make_error_code(error::bad_chunk);
                        res.consumed = src;
                        return res;
                    }
                    ++src;
                    chunk_size_ = 0;
                    state_ = state::size_start;
                    break;
                }
                case state::trailer_start:
                {
                    if (data[src] == '\r')
                    {
                        ++src;
                        state_ = state::trailer_lf;
                    }
                    else if (data[src] == '\n')
                    {
                        ++src;
                        state_ = state::done;
                    }
                    else
                    {
                        ++src;
                        state_ = state::trailer_line;
                    }
                    break;
                }
                case state::trailer_lf:
                {
                    if (data[src] != '\n')
                    {
                        ec = make_error_code(error::bad_chunk);
                        res.consumed = src;
                        return res;
                    }
                    ++src;
                    state_ = state::done;
                    break;
                }
                case state::trailer_line:
                {
                    if (data[src] == '\n')
                    {
                        state_ = state::trailer_start;
                    }
                    ++src;
                    break;
                }
                case state::done:
                {
                    src = len;
                    break;
                }
            }
            if (state_ == state::done)
            {
                res.consumed = src;
                return res;
            }
        }
        res.consumed = src;
        return res;
    }
} // namespace httplib::http
