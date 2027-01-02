#include "compress/compressor.hpp"
#include "httplib/forward.hpp"
#include "httplib/util/string_util.hpp"

#ifdef HTTPLIB_ENABLED_COMPRESS
#include "compress/brotli.hpp"
#include "compress/brotli_error.hpp"
#include "compress/compressor_error.hpp"
#include <array>
#include <boost/iostreams/categories.hpp>
#include <boost/iostreams/filter/gzip.hpp>
#include <boost/iostreams/filter/zlib.hpp>
#include <boost/iostreams/filter/zstd.hpp>
#include <boost/iostreams/filtering_stream.hpp>
#include <cstddef>
#include <cstring>
#include <exception>
#include <ios>
#include <memory>
#include <new>
#include <stdexcept>
#include <variant>
#include <vector>
#include <zlib.h>
#include <zstd_errors.h>
#endif

namespace httplib::compress
{
#ifdef HTTPLIB_ENABLED_COMPRESS
    namespace io = boost::iostreams;

    // 异常→error_code 收敛层：底层编解码（boost::iostreams / brotli）以异常形式
    // 报错，统一在此转化为 error_code，避免 C++ 异常逃出 Beast body reader/writer。
    // 只在这里用得到，所以定义留在本 .cpp，不再把头文件拖进四套编解码头。
    namespace
    {
        // gzip：gzip_error 携带 gzip 命名空间的细化码（gzip::*），内层 zlib 错误走 Z_*。
        boost::system::error_code
        map_gzip_error(io::gzip_error const& e)
        {
            switch (e.error())
            {
                case io::gzip::bad_crc:
                    return make_error_code(error::bad_checksum);
                case io::gzip::bad_length:
                    return make_error_code(error::incomplete);
                case io::gzip::bad_header:
                case io::gzip::bad_method:
                    return make_error_code(error::bad_header);
                case io::gzip::zlib_error:
                    switch (e.zlib_error_code())
                    {
                        case Z_DATA_ERROR:
                            return make_error_code(error::bad_data);
                        case Z_BUF_ERROR:
                            return make_error_code(error::incomplete);
                        default:
                            return make_error_code(error::decode_error);
                    }
                default:
                    return make_error_code(error::decode_error);
            }
        }

        // zlib：使用 zlib.h 的 Z_* 错误码宏。
        boost::system::error_code
        map_zlib_error(io::zlib_error const& e)
        {
            switch (e.error())
            {
                case Z_DATA_ERROR:
                    return make_error_code(error::bad_data);
                case Z_BUF_ERROR:
                    return make_error_code(error::incomplete);
                case Z_STREAM_ERROR:
                    return make_error_code(error::bad_data);
                default:
                    return make_error_code(error::decode_error);
            }
        }

        // zstd：zstd_error::error() 即 ZSTD_ErrorCode 的负值，对照 zstd_errors.h。
        boost::system::error_code
        map_zstd_error(io::zstd_error const& e)
        {
            switch (e.error())
            {
                case -static_cast<int>(ZSTD_error_prefix_unknown):
                case -static_cast<int>(ZSTD_error_version_unsupported):
                case -static_cast<int>(ZSTD_error_frameParameter_unsupported):
                case -static_cast<int>(ZSTD_error_frameParameter_windowTooLarge):
                    return make_error_code(error::bad_header);
                case -static_cast<int>(ZSTD_error_corruption_detected):
                case -static_cast<int>(ZSTD_error_literals_headerWrong):
                case -static_cast<int>(ZSTD_error_dictionary_corrupted):
                    return make_error_code(error::bad_data);
                case -static_cast<int>(ZSTD_error_checksum_wrong):
                    return make_error_code(error::bad_checksum);
                case -static_cast<int>(ZSTD_error_srcSize_wrong):
                case -static_cast<int>(ZSTD_error_noForwardProgress_destFull):
                case -static_cast<int>(ZSTD_error_noForwardProgress_inputEmpty):
                    return make_error_code(error::incomplete);
                default:
                    return make_error_code(error::decode_error);
            }
        }

        // brotli：brotli_error::error() 是抛点明确设定的 brotli 语义码。
        boost::system::error_code
        map_brotli_error(brotli_error const& e)
        {
            switch (e.error())
            {
                case brotli::bad_header:
                    return make_error_code(error::bad_header);
                case brotli::bad_data:
                    return make_error_code(error::bad_data);
                case brotli::incomplete:
                    return make_error_code(error::incomplete);
                case brotli::invalid_parameter:
                    return make_error_code(error::invalid_parameter);
                case brotli::encode_error:
                default:
                    return make_error_code(error::encode_error);
            }
        }

        // 异常→error_code 唯一分发口：按 mode 区分 decode 的协议错误细化与
        // encode 的参数/配置非法判定；算法异常无继承关系，catch 顺序无关，
        // 末尾 catch(...) 兜底，任何异常都不外抛。
        boost::system::error_code
        map_error(compressor::mode m, std::exception_ptr ep)
        {
            try
            {
                std::rethrow_exception(ep);
            }
            catch (io::gzip_error const& e)
            {
                if (m == compressor::mode::encode)
                {
                    // gzip 内层 zlib 错误：Z_STREAM_ERROR = 参数/状态非法。
                    return e.error() == io::gzip::zlib_error && e.zlib_error_code() == Z_STREAM_ERROR
                               ? make_error_code(error::invalid_parameter)
                               : make_error_code(error::encode_error);
                }
                return map_gzip_error(e);
            }
            catch (io::zlib_error const& e)
            {
                if (m == compressor::mode::encode)
                {
                    return e.error() == Z_STREAM_ERROR ? make_error_code(error::invalid_parameter)
                                                       : make_error_code(error::encode_error);
                }
                return map_zlib_error(e);
            }
            catch (io::zstd_error const& e)
            {
                if (m == compressor::mode::encode)
                {
                    switch (e.error())
                    {
                        case -static_cast<int>(ZSTD_error_parameter_unsupported):
                        case -static_cast<int>(ZSTD_error_parameter_combination_unsupported):
                        case -static_cast<int>(ZSTD_error_parameter_outOfBound):
                        case -static_cast<int>(ZSTD_error_tableLog_tooLarge):
                        case -static_cast<int>(ZSTD_error_maxSymbolValue_tooLarge):
                        case -static_cast<int>(ZSTD_error_maxSymbolValue_tooSmall):
                        case -static_cast<int>(ZSTD_error_stage_wrong):
                        case -static_cast<int>(ZSTD_error_init_missing):
                            return make_error_code(error::invalid_parameter);
                        default:
                            return make_error_code(error::encode_error);
                    }
                }
                return map_zstd_error(e);
            }
            catch (brotli_error const& e)
            {
                return map_brotli_error(e);
            }
            catch (...)
            {
                return make_error_code(m == compressor::mode::decode ? error::decode_error : error::encode_error);
            }
        }
    } // namespace

    // 四种编码只是「推入哪个 filter」的差别：用标签联合 + std::visit 静态分派，
    // 不再需要虚基类 / basic_compressor / 四个 adapter。
    namespace
    {
        /// 压缩产物缓冲：就地清空且保留容量。
        /// 不用 net::streambuf：其 gptr / pptr 在 chain::reset() 后错位，复用会把
        /// 未初始化字节暴露给 data()。
        struct buffer_storage
        {
            std::vector<char> data;
            std::size_t size = 0;

            std::streamsize
            write(char const* s, std::streamsize n)
            {
                auto const count = static_cast<std::size_t>(n);
                if (size + count > data.size())
                {
                    data.resize(size + count);
                }
                std::memcpy(data.data() + size, s, count);
                size += count;
                return n;
            }

            net::const_buffer
            buffer() const
            {
                return net::buffer(data.data(), size);
            }

            void
            clear() noexcept
            {
                size = 0;
            }

            void
            consume(std::size_t bytes)
            {
                if (bytes >= size)
                {
                    size = 0;
                    return;
                }
                std::memmove(data.data(), data.data() + bytes, size - bytes);
                size -= bytes;
            }
        };

        /// 推入过滤链的 Sink：chain::push 按值拷贝组件，故以 shared_ptr 共享存储。
        struct output_buffer
        {
            using category = io::sink_tag;
            using char_type = char;

            std::shared_ptr<buffer_storage> storage;

            std::streamsize
            write(char const* s, std::streamsize n)
            {
                return storage->write(s, n);
            }
        };

        struct codec_state
        {
            compressor::mode mode = compressor::mode::decode;
            std::shared_ptr<buffer_storage> buffer_ = std::make_shared<buffer_storage>();
            // 过滤链原地重建：chain::reset() 复用已关闭的链会把未初始化字节带入下一次压缩，
            // 而 filtering_ostreambuf 本身不含堆缓冲，placement new 可零分配复位。
            using stream_type = io::filtering_ostreambuf;
            alignas(stream_type) std::byte stream_storage_[sizeof(stream_type)] {};
            stream_type* stream_ = nullptr;

            ~codec_state()
            {
                if (stream_)
                {
                    stream_->~stream_type();
                }
            }

            template <typename Codec>
            void
            init(compressor::mode m, boost::system::error_code& ec)
            {
                mode = m;
                try
                {
                    if (stream_)
                    {
                        stream_->~stream_type();
                        stream_ = nullptr;
                    }
                    buffer_->clear();
                    stream_ = new (stream_storage_) stream_type();
                    Codec::push_filter(m, *stream_);
                    stream_->push(output_buffer { buffer_ });
                }
                catch (...)
                {
                    ec = map_error(m, std::current_exception());
                }
            }

            void
            write(net::const_buffer const& buffer, bool more, boost::system::error_code& ec)
            {
                try
                {
                    io::write(*stream_, static_cast<char const*>(buffer.data()), buffer.size());
                    if (!more)
                    {
                        io::close(*stream_);
                    }
                }
                catch (...)
                {
                    ec = map_error(mode, std::current_exception());
                }
            }

            void
            finish(boost::system::error_code& ec)
            {
                try
                {
                    io::close(*stream_);
                }
                catch (...)
                {
                    ec = map_error(mode, std::current_exception());
                }
            }

            net::const_buffer
            buffer() const
            {
                return buffer_->buffer();
            }

            void
            consume_all()
            {
                buffer_->clear();
            }

            void
            consume(std::size_t bytes)
            {
                buffer_->consume(bytes);
            }
        };

        struct gzip_tag
        {
            static void
            push_filter(compressor::mode m, io::filtering_ostreambuf& stream)
            {
                switch (m)
                {
                    case compressor::mode::encode:
                        stream.push(io::gzip_compressor(io::gzip_params(4, io::zlib::deflated, 15, 8, Z_FILTERED)));
                        break;
                    case compressor::mode::decode:
                        stream.push(io::gzip_decompressor());
                        break;
                }
            }
        };

        struct deflate_tag
        {
            static void
            push_filter(compressor::mode m, io::filtering_ostreambuf& stream)
            {
                switch (m)
                {
                    case compressor::mode::encode:
                        stream.push(io::zlib_compressor(io::zlib_params(Z_BEST_SPEED)));
                        break;
                    case compressor::mode::decode:
                        stream.push(io::zlib_decompressor());
                        break;
                }
            }
        };

        struct zstd_tag
        {
            static void
            push_filter(compressor::mode m, io::filtering_ostreambuf& stream)
            {
                switch (m)
                {
                    case compressor::mode::encode:
                        stream.push(io::zstd_compressor());
                        break;
                    case compressor::mode::decode:
                        stream.push(io::zstd_decompressor());
                        break;
                }
            }
        };

        struct br_tag
        {
            static void
            push_filter(compressor::mode m, io::filtering_ostreambuf& stream)
            {
                switch (m)
                {
                    case compressor::mode::encode:
                        stream.push(brotli_compressor(5));
                        break;
                    case compressor::mode::decode:
                        stream.push(brotli_decompressor());
                        break;
                }
            }
        };

        using codec_variant = std::variant<gzip_tag, deflate_tag, zstd_tag, br_tag>;

        struct codec_entry
        {
            std::string_view name;
            codec_variant codec;
        };

        // 编码名与标签的唯一映射；工厂查询、supported_encoding() 与 compressor 构造都来源于此。
        constexpr std::array<codec_entry, 4> codecs {
            {
             { "gzip", codec_variant { std::in_place_type<gzip_tag> } },
             { "deflate", codec_variant { std::in_place_type<deflate_tag> } },
             { "zstd", codec_variant { std::in_place_type<zstd_tag> } },
             { "br", codec_variant { std::in_place_type<br_tag> } },
             }
        };

        codec_variant const*
        find_codec(std::string_view encoding)
        {
            for (auto const& entry : codecs)
            {
                if (httplib::util::iequals(entry.name, encoding))
                {
                    return &entry.codec;
                }
            }
            return nullptr;
        }

        codec_variant
        make_codec(std::string_view encoding)
        {
            if (auto const* codec = find_codec(encoding))
            {
                return *codec;
            }
            throw std::invalid_argument("httplib: unsupported content encoding");
        }
    } // namespace

    struct compressor::impl
    {
        explicit impl(std::string_view encoding) : codec_(make_codec(encoding)) {}

        void
        init(mode m, boost::system::error_code& ec)
        {
            std::visit([&](auto codec) { state_.init<decltype(codec)>(m, ec); }, codec_);
        }

        net::const_buffer
        buffer() const
        {
            return state_.buffer();
        }

        void
        write(net::const_buffer const& buffer, bool more, boost::system::error_code& ec)
        {
            state_.write(buffer, more, ec);
        }

        void
        finish(boost::system::error_code& ec)
        {
            state_.finish(ec);
        }

        void
        consume_all()
        {
            state_.consume_all();
        }

        void
        consume(std::size_t bytes)
        {
            state_.consume(bytes);
        }

      private:
        codec_state state_;
        codec_variant codec_;
    };

#else

    // 未启用压缩：factory 不会构造 compressor，这里只为保持 impl 完整定义。
    struct compressor::impl
    {
        explicit impl(std::string_view) {}
        void
        init(mode, boost::system::error_code& ec)
        {
            ec = {};
        }
        net::const_buffer
        buffer() const
        {
            return {};
        }
        void
        write(net::const_buffer const&, bool, boost::system::error_code& ec)
        {
            ec = {};
        }
        void
        finish(boost::system::error_code& ec)
        {
            ec = {};
        }
        void
        consume_all()
        {
        }
        void
        consume(std::size_t)
        {
        }
    };

#endif

    compressor::compressor(std::string_view encoding) : impl_(std::make_unique<impl>(encoding)) {}

    compressor::~compressor() = default;
    compressor::compressor(compressor&&) noexcept = default;
    compressor& compressor::operator=(compressor&&) noexcept = default;

    void
    compressor::init(mode m, boost::system::error_code& ec)
    {
        impl_->init(m, ec);
    }

    net::const_buffer
    compressor::buffer() const
    {
        return impl_->buffer();
    }

    void
    compressor::write(net::const_buffer const& buffer, bool more, boost::system::error_code& ec)
    {
        impl_->write(buffer, more, ec);
    }

    void
    compressor::finish(boost::system::error_code& ec)
    {
        impl_->finish(ec);
    }

    void
    compressor::consume_all()
    {
        impl_->consume_all();
    }

    void
    compressor::consume(std::size_t bytes)
    {
        impl_->consume(bytes);
    }

    compressor_factory&
    compressor_factory::instance()
    {
        static compressor_factory _instance;
        return _instance;
    }

    std::vector<std::string> const&
    compressor_factory::supported_encoding() const
    {
        static std::vector<std::string> const result = []()
        {
#ifdef HTTPLIB_ENABLED_COMPRESS
            std::vector<std::string> names;
            names.reserve(codecs.size());
            for (auto const& entry : codecs)
            {
                names.emplace_back(entry.name);
            }
            return names;
#else
            return std::vector<std::string> {};
#endif
        }();
        return result;
    }

    compressor::ptr
    compressor_factory::create(std::string_view encoding)
    {
        if (!is_supported_encoding(encoding))
        {
            return nullptr;
        }
        return std::make_unique<compressor>(encoding);
    }

    bool
    compressor_factory::is_supported_encoding(std::string_view encoding) const
    {
#ifdef HTTPLIB_ENABLED_COMPRESS
        return find_codec(encoding) != nullptr;
#else
        (void)encoding;
        return false;
#endif
    }

} // namespace httplib::compress
