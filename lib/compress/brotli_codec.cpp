#include "compress/codec.hpp"

#ifdef HTTPLIB_ENABLED_COMPRESS_BROTLI
#include "compress/compressor_error.hpp"
#include <brotli/decode.h>
#include <brotli/encode.h>
#include <cstddef>
#include <memory>

namespace httplib::compress::detail
{
    namespace
    {
        boost::system::error_code
        map_brotli_error(BrotliDecoderErrorCode code, std::size_t decoded_total)
        {
            if (code == BROTLI_DECODER_NEEDS_MORE_INPUT)
            {
                return make_error_code(error::incomplete);
            }
            if (code < 0)
            {
                return make_error_code(decoded_total == 0 ? error::bad_header : error::bad_data);
            }
            return make_error_code(error::decode_error);
        }

        // Brotli 后端：直接 C API，复用编码器实例。
        struct brotli_codec
        {
            explicit brotli_codec(buffer_storage& buf) noexcept : buffer(buf) {}
            ~brotli_codec() = default;
            brotli_codec(brotli_codec const&) = delete;
            brotli_codec& operator=(brotli_codec const&) = delete;

            void
            init(compressor::mode m, boost::system::error_code& ec)
            {
                buffer.clear();
                finished = false;
                decoded_total_ = 0;
                mode_ = m;
                if (m == compressor::mode::encode)
                {
                    if (!enc_)
                    {
                        enc_.reset(BrotliEncoderCreateInstance(nullptr, nullptr, nullptr));
                        if (!enc_ || !BrotliEncoderSetParameter(enc_.get(), BROTLI_PARAM_QUALITY, 5))
                        {
                            enc_.reset();
                            ec = make_error_code(error::invalid_parameter);
                        }
                    }
                }
                else
                {
                    // 解码器状态较小，重建以避开跨流残留状态。
                    dec_.reset(BrotliDecoderCreateInstance(nullptr, nullptr, nullptr));
                    if (!dec_)
                    {
                        ec = make_error_code(error::decode_error);
                    }
                }
            }

            void
            write(net::const_buffer const& input, bool more, boost::system::error_code& ec)
            {
                if (finished)
                {
                    return;
                }
                uint8_t const* next_in = reinterpret_cast<uint8_t const*>(static_cast<char const*>(input.data()));
                std::size_t available_in = input.size();
                if (mode_ == compressor::mode::encode)
                {
                    if (!enc_)
                    {
                        ec = make_error_code(error::encode_error);
                        return;
                    }
                    auto const op = more ? BROTLI_OPERATION_PROCESS : BROTLI_OPERATION_FINISH;
                    for (;;)
                    {
                        buffer.ensure(4096);
                        uint8_t* next_out = reinterpret_cast<uint8_t*>(buffer.writable());
                        std::size_t available_out = buffer.spare();
                        if (!BrotliEncoderCompressStream(enc_.get(),
                                                         op,
                                                         &available_in,
                                                         &next_in,
                                                         &available_out,
                                                         &next_out,
                                                         nullptr))
                        {
                            ec = make_error_code(error::encode_error);
                            return;
                        }
                        auto const produced = buffer.spare() - available_out;
                        buffer.commit(produced);
                        if (BrotliEncoderIsFinished(enc_.get()))
                        {
                            finished = true;
                            return;
                        }
                        if (more && available_in == 0 && available_out != 0 && !BrotliEncoderHasMoreOutput(enc_.get()))
                        {
                            return;
                        }
                    }
                }
                if (!dec_)
                {
                    ec = make_error_code(error::decode_error);
                    return;
                }
                for (;;)
                {
                    buffer.ensure(4096);
                    uint8_t* next_out = reinterpret_cast<uint8_t*>(buffer.writable());
                    std::size_t available_out = buffer.spare();
                    auto const result = BrotliDecoderDecompressStream(dec_.get(),
                                                                      &available_in,
                                                                      &next_in,
                                                                      &available_out,
                                                                      &next_out,
                                                                      nullptr);
                    auto const produced = buffer.spare() - available_out;
                    buffer.commit(produced);
                    decoded_total_ += produced;
                    switch (result)
                    {
                        case BROTLI_DECODER_RESULT_NEEDS_MORE_OUTPUT:
                            continue;
                        case BROTLI_DECODER_RESULT_NEEDS_MORE_INPUT:
                            if (!more)
                            {
                                ec = make_error_code(error::incomplete);
                            }
                            return;
                        case BROTLI_DECODER_RESULT_SUCCESS:
                            finished = true;
                            return;
                        case BROTLI_DECODER_RESULT_ERROR:
                        default:
                            ec = map_brotli_error(BrotliDecoderGetErrorCode(dec_.get()), decoded_total_);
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
            std::size_t decoded_total_ = 0;
            std::unique_ptr<BrotliEncoderState, void (*)(BrotliEncoderState*)> enc_ { nullptr,
                                                                                      &BrotliEncoderDestroyInstance };
            std::unique_ptr<BrotliDecoderState, void (*)(BrotliDecoderState*)> dec_ { nullptr,
                                                                                      &BrotliDecoderDestroyInstance };
        };

    } // namespace

    codec_ops const brotli_ops = codec_ops_for<brotli_codec>();
} // namespace httplib::compress::detail
#endif
