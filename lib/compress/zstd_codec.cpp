#include "compress/codec.hpp"

#ifdef HTTPLIB_ENABLED_COMPRESS_ZSTD
#include "compress/compressor_error.hpp"
#include <algorithm>
#include <cstddef>
#include <zstd.h>
#include <zstd_errors.h>

namespace httplib::compress::detail
{
    namespace
    {
        boost::system::error_code
        map_zstd_error(ZSTD_ErrorCode code, compressor::mode m)
        {
            if (m == compressor::mode::encode)
            {
                switch (code)
                {
                    case ZSTD_error_parameter_unsupported:
                    case ZSTD_error_parameter_combination_unsupported:
                    case ZSTD_error_parameter_outOfBound:
                    case ZSTD_error_tableLog_tooLarge:
                    case ZSTD_error_maxSymbolValue_tooLarge:
                    case ZSTD_error_maxSymbolValue_tooSmall:
                    case ZSTD_error_stage_wrong:
                    case ZSTD_error_init_missing:
                        return make_error_code(error::invalid_parameter);
                    default:
                        return make_error_code(error::encode_error);
                }
            }
            switch (code)
            {
                case ZSTD_error_prefix_unknown:
                case ZSTD_error_version_unsupported:
                case ZSTD_error_frameParameter_unsupported:
                case ZSTD_error_frameParameter_windowTooLarge:
                    return make_error_code(error::bad_header);
                case ZSTD_error_corruption_detected:
                case ZSTD_error_literals_headerWrong:
                case ZSTD_error_dictionary_corrupted:
                    return make_error_code(error::bad_data);
                case ZSTD_error_checksum_wrong:
                    return make_error_code(error::bad_checksum);
                case ZSTD_error_srcSize_wrong:
                case ZSTD_error_noForwardProgress_destFull:
                case ZSTD_error_noForwardProgress_inputEmpty:
                    return make_error_code(error::incomplete);
                default:
                    return make_error_code(error::decode_error);
            }
        }

        // zstd 后端：CCtx / DCtx 跨响应复位。
        struct zstd_codec
        {
            explicit zstd_codec(buffer_storage& buf) noexcept : buffer(buf) {}
            ~zstd_codec()
            {
                if (cctx_)
                {
                    ZSTD_freeCCtx(cctx_);
                }
                if (dctx_)
                {
                    ZSTD_freeDCtx(dctx_);
                }
            }
            zstd_codec(zstd_codec const&) = delete;
            zstd_codec& operator=(zstd_codec const&) = delete;

            void
            init(compressor::mode m, boost::system::error_code& ec)
            {
                buffer.clear();
                finished = false;
                mode_ = m;
                if (m == compressor::mode::encode)
                {
                    if (!cctx_)
                    {
                        cctx_ = ZSTD_createCCtx();
                    }
                    else if (ZSTD_isError(ZSTD_CCtx_reset(cctx_, ZSTD_reset_session_only)))
                    {
                        ec = make_error_code(error::encode_error);
                        return;
                    }
                    if (!cctx_)
                    {
                        ec = make_error_code(error::encode_error);
                    }
                }
                else
                {
                    if (!dctx_)
                    {
                        dctx_ = ZSTD_createDCtx();
                    }
                    else if (ZSTD_isError(ZSTD_DCtx_reset(dctx_, ZSTD_reset_session_only)))
                    {
                        ec = make_error_code(error::decode_error);
                        return;
                    }
                    if (!dctx_)
                    {
                        ec = make_error_code(error::decode_error);
                    }
                }
            }

            void
            write(net::const_buffer const& input, bool more, boost::system::error_code& ec)
            {
                if (finished || (mode_ == compressor::mode::encode ? !cctx_ : !dctx_))
                {
                    return;
                }
                ZSTD_inBuffer in { input.data(), input.size(), 0 };
                for (;;)
                {
                    std::size_t const hint = (mode_ == compressor::mode::encode)
                                                 ? ZSTD_compressBound(std::max<std::size_t>(in.size - in.pos, 1)) + 64
                                                 : std::max<std::size_t>(ZSTD_DStreamOutSize(), 4096);
                    buffer.ensure(hint);
                    ZSTD_outBuffer out { buffer.writable(), buffer.spare(), 0 };
                    std::size_t rc = 0;
                    if (mode_ == compressor::mode::encode)
                    {
                        rc = ZSTD_compressStream2(cctx_, &out, &in, more ? ZSTD_e_continue : ZSTD_e_end);
                    }
                    else
                    {
                        rc = ZSTD_decompressStream(dctx_, &out, &in);
                    }
                    buffer.commit(out.pos);
                    if (ZSTD_isError(rc))
                    {
                        ec = map_zstd_error(ZSTD_getErrorCode(rc), mode_);
                        return;
                    }
                    if (mode_ == compressor::mode::encode)
                    {
                        if (!more && rc == 0)
                        {
                            finished = true;
                            return;
                        }
                    }
                    else if (rc == 0)
                    {
                        finished = true;
                        return;
                    }
                    if (more && in.pos == in.size && out.pos != out.size)
                    {
                        return;
                    }
                    if (!more && in.pos == in.size && out.pos == 0 && rc != 0)
                    {
                        ec = make_error_code(error::incomplete);
                        return;
                    }
                }
            }

            void
            finish(boost::system::error_code& ec)
            {
                if (finished)
                {
                    return;
                }
                write(net::const_buffer {}, false, ec);
            }

            buffer_storage& buffer;

          private:
            compressor::mode mode_ = compressor::mode::encode;
            bool finished = false;
            ZSTD_CCtx* cctx_ = nullptr;
            ZSTD_DCtx* dctx_ = nullptr;
        };

    } // namespace

    codec_ops const zstd_ops = codec_ops_for<zstd_codec>();
} // namespace httplib::compress::detail
#endif
