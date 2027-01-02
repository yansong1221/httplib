#include "compress/codec.hpp"

#ifdef HTTPLIB_ENABLED_COMPRESS_ZLIB
#include "compress/compressor_error.hpp"
#include <algorithm>
#include <cstddef>
#include <memory>
#include <string_view>
#include <zlib.h>

namespace httplib::compress::detail
{
    namespace
    {
        boost::system::error_code
        map_deflate_error(int rc)
        {
            if (rc == Z_STREAM_ERROR || rc == Z_VERSION_ERROR)
            {
                return make_error_code(error::invalid_parameter);
            }
            return make_error_code(error::encode_error);
        }

        boost::system::error_code
        map_inflate_error(z_stream const& zs, int rc)
        {
            if (rc == Z_BUF_ERROR)
            {
                return make_error_code(error::incomplete);
            }
            if (rc == Z_DATA_ERROR)
            {
                std::string_view const msg = zs.msg ? zs.msg : "";
                if (msg.contains("incorrect data check") || msg.contains("incorrect length check"))
                {
                    return make_error_code(error::bad_checksum);
                }
                if (msg.contains("incorrect header check") || msg.contains("invalid header flags")
                    || msg.contains("unknown compression method") || msg.contains("invalid block type")
                    || msg.contains("invalid stored block lengths"))
                {
                    return make_error_code(error::bad_header);
                }
                return make_error_code(error::bad_data);
            }
            if (rc == Z_STREAM_ERROR || rc == Z_VERSION_ERROR)
            {
                return make_error_code(error::invalid_parameter);
            }
            return make_error_code(error::decode_error);
        }

        // zlib 后端（gzip / deflate），单个 z_stream 跨响应复用。
        struct zlib_codec
        {
            explicit zlib_codec(buffer_storage& buf, bool gzip_wrapper, int compression_level) noexcept
                : buffer(buf)
                , gzip(gzip_wrapper)
                , level(compression_level)
            {
            }

            ~zlib_codec()
            {
                if (initialized)
                {
                    if (mode_ == compressor::mode::encode)
                    {
                        ::deflateEnd(&zs_);
                    }
                    else
                    {
                        ::inflateEnd(&zs_);
                    }
                }
            }

            zlib_codec(zlib_codec const&) = delete;
            zlib_codec& operator=(zlib_codec const&) = delete;

            void
            init(compressor::mode m, boost::system::error_code& ec)
            {
                buffer.clear();
                finished = false;
                int const window_bits = gzip ? (15 + 16) : 15;

                if (initialized && mode_ == m)
                {
                    // 热路径：就地复位，保留 deflateInit2 分配的 ~250KB 内部状态表。
                    int const rc = (m == compressor::mode::encode) ? ::deflateReset(&zs_) : ::inflateReset(&zs_);
                    if (rc != Z_OK)
                    {
                        ec = (m == compressor::mode::encode) ? map_deflate_error(rc)
                                                             : make_error_code(error::decode_error);
                    }
                    return;
                }
                if (initialized)
                {
                    if (mode_ == compressor::mode::encode)
                    {
                        ::deflateEnd(&zs_);
                    }
                    else
                    {
                        ::inflateEnd(&zs_);
                    }
                    initialized = false;
                }
                zs_ = z_stream {};
                int rc = Z_OK;
                if (m == compressor::mode::encode)
                {
                    rc = ::deflateInit2(&zs_, level, Z_DEFLATED, window_bits, 8, Z_DEFAULT_STRATEGY);
                }
                else
                {
                    rc = ::inflateInit2(&zs_, window_bits);
                }
                if (rc == Z_OK)
                {
                    initialized = true;
                    mode_ = m;
                }
                else
                {
                    ec = (m == compressor::mode::encode) ? map_deflate_error(rc) : make_error_code(error::decode_error);
                }
            }

            void
            write(net::const_buffer const& input, bool more, boost::system::error_code& ec)
            {
                if (!initialized || finished)
                {
                    return;
                }
                zs_.next_in
                    = const_cast<Bytef*>(reinterpret_cast<Bytef const*>(static_cast<char const*>(input.data())));
                zs_.avail_in = static_cast<uInt>(input.size());
                int const flush = (mode_ == compressor::mode::encode) ? (more ? Z_NO_FLUSH : Z_FINISH) : Z_NO_FLUSH;

                for (;;)
                {
                    // 输出容量不足就地扩容，保留已有容量供下一条流复用。
                    std::size_t const hint
                        = (mode_ == compressor::mode::encode)
                              ? ::deflateBound(&zs_, std::max<uInt>(zs_.avail_in, 1)) + 64
                              : std::max<std::size_t>(4096, static_cast<std::size_t>(zs_.avail_in) * 2 + 1024);
                    buffer.ensure(hint);
                    zs_.next_out = reinterpret_cast<Bytef*>(buffer.writable());
                    zs_.avail_out = static_cast<uInt>(buffer.spare());
                    auto const before = zs_.avail_out;
                    int const rc
                        = (mode_ == compressor::mode::encode) ? ::deflate(&zs_, flush) : ::inflate(&zs_, flush);
                    buffer.commit(before - zs_.avail_out);

                    if (rc == Z_STREAM_END)
                    {
                        finished = true;
                        return;
                    }
                    if (mode_ == compressor::mode::encode)
                    {
                        if (rc != Z_OK)
                        {
                            ec = map_deflate_error(rc);
                            return;
                        }
                    }
                    else
                    {
                        if (rc == Z_BUF_ERROR && more)
                        {
                            // 输入暂时不足以产出更多数据，等待下一次 feed。
                            return;
                        }
                        if (rc != Z_OK)
                        {
                            ec = map_inflate_error(zs_, rc);
                            return;
                        }
                    }
                    if (more && zs_.avail_in == 0 && zs_.avail_out != 0)
                    {
                        return;
                    }
                    if (!more && zs_.avail_in == 0 && zs_.avail_out == before)
                    {
                        // 输入已尽且无进展：流被截断。
                        ec = make_error_code(error::incomplete);
                        return;
                    }
                }
            }

            void
            finish(boost::system::error_code& ec)
            {
                if (!initialized || finished)
                {
                    return;
                }
                write(net::const_buffer {}, false, ec);
            }

            buffer_storage& buffer;
            bool gzip = false;
            int level = 4;

          private:
            z_stream zs_ {};
            compressor::mode mode_ = compressor::mode::encode;
            bool initialized = false;
            bool finished = false;
        };

        struct gzip_codec : zlib_codec
        {
            explicit gzip_codec(buffer_storage& buf) noexcept : zlib_codec(buf, true, 4) {}
        };

        struct deflate_codec : zlib_codec
        {
            // Z_BEST_SPEED == 1
            explicit deflate_codec(buffer_storage& buf) noexcept : zlib_codec(buf, false, 1) {}
        };
    } // namespace

    codec_ops const gzip_ops = codec_ops_for<gzip_codec>();
    codec_ops const deflate_ops = codec_ops_for<deflate_codec>();
} // namespace httplib::compress::detail
#endif
