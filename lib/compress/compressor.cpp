#include "compress/compressor.hpp"
#include "httplib/forward.hpp"

#ifdef HTTPLIB_ENABLED_COMPRESS
#include "compress/brotli.hpp"
#include "compress/brotli_error.hpp"
#include "compress/compressor_error.hpp"
#include <boost/asio/streambuf.hpp>
#include <boost/iostreams/filter/gzip.hpp>
#include <boost/iostreams/filter/zlib.hpp>
#include <boost/iostreams/filter/zstd.hpp>
#include <boost/iostreams/filtering_stream.hpp>
#include <exception>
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

        // decode 侧分发：rethrow exception_ptr 后按算法多 catch；算法异常无继承关系，
        // 顺序无关；末尾 catch(...) 兜底，任何异常都不外抛。
        boost::system::error_code
        map_decode_error(std::exception_ptr ep)
        {
            try
            {
                std::rethrow_exception(ep);
            }
            catch (io::gzip_error const& e)
            {
                return map_gzip_error(e);
            }
            catch (io::zlib_error const& e)
            {
                return map_zlib_error(e);
            }
            catch (io::zstd_error const& e)
            {
                return map_zstd_error(e);
            }
            catch (brotli_error const& e)
            {
                return map_brotli_error(e);
            }
            catch (...)
            {
                return make_error_code(error::decode_error);
            }
        }

        // encode 侧分发：参数/配置非法 → invalid_parameter，其余 → encode_error。
        boost::system::error_code
        map_encode_error(std::exception_ptr ep)
        {
            try
            {
                std::rethrow_exception(ep);
            }
            catch (io::gzip_error const& e)
            {
                // gzip 内层 zlib 错误：Z_STREAM_ERROR = 参数/状态非法。
                return e.error() == io::gzip::zlib_error && e.zlib_error_code() == Z_STREAM_ERROR
                           ? make_error_code(error::invalid_parameter)
                           : make_error_code(error::encode_error);
            }
            catch (io::zlib_error const& e)
            {
                return e.error() == Z_STREAM_ERROR ? make_error_code(error::invalid_parameter)
                                                   : make_error_code(error::encode_error);
            }
            catch (io::zstd_error const& e)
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
            catch (brotli_error const& e)
            {
                return map_brotli_error(e);
            }
            catch (...)
            {
                return make_error_code(error::encode_error);
            }
        }
    } // namespace

    namespace detail
    {
        inline static boost::system::error_code
        map_error(compressor::mode m, std::exception_ptr ep)
        {
            return m == compressor::mode::decode ? map_decode_error(ep) : map_encode_error(ep);
        }
    } // namespace detail

    class basic_compressor : public compressor
    {
      public:
        explicit basic_compressor() {}

        void
        init(mode m, boost::system::error_code& ec) override
        {
            mode_ = m;
            try
            {
                init_filtering_ostreambuf(m, stream_);
                stream_.push(buffer_);
            }
            catch (...)
            {
                auto ep = std::current_exception();
                ec = detail::map_error(m, ep);
            }
        }

        net::const_buffer
        buffer() const
        {
            return buffer_.data();
        }
        void
        write(net::const_buffer const& buffer, bool more, boost::system::error_code& ec) override
        {
            try
            {
                io::write(stream_, (char const*)buffer.data(), buffer.size());
                if (!more)
                {
                    io::close(stream_);
                }
            }
            catch (...)
            {
                auto ep = std::current_exception();
                ec = detail::map_error(mode_, ep);
            }
        }
        void
        finish(boost::system::error_code& ec) override
        {
            try
            {
                io::close(stream_);
            }
            catch (...)
            {
                auto ep = std::current_exception();
                ec = detail::map_error(mode_, ep);
            }
        }
        void
        consume_all()
        {
            buffer_.consume(buffer_.size());
        }
        void
        consume(std::size_t bytes)
        {
            buffer_.consume(bytes);
        }

      protected:
        virtual void init_filtering_ostreambuf(mode m, io::filtering_ostreambuf& stream) = 0;

      private:
        mode mode_ = mode::decode;
        net::streambuf buffer_;
        io::filtering_ostreambuf stream_;
    };

    class gzip_compressor_adapter : public basic_compressor
    {
      protected:
        void
        init_filtering_ostreambuf(mode m, io::filtering_ostreambuf& stream) override
        {
            switch (m)
            {
                case mode::encode:
                    stream.push(io::gzip_compressor());
                    break;
                case mode::decode:
                    stream.push(io::gzip_decompressor());
                    break;
                default:
                    break;
            }
        }
    };
    class zlib_compressor_adapter : public basic_compressor
    {
      protected:
        void
        init_filtering_ostreambuf(mode m, io::filtering_ostreambuf& stream) override
        {
            switch (m)
            {
                case mode::encode:
                    stream.push(io::zlib_compressor());
                    break;
                case mode::decode:
                    stream.push(io::zlib_decompressor());
                    break;
                default:
                    break;
            }
        }
    };
    class zstd_compressor_adapter : public basic_compressor
    {
      protected:
        void
        init_filtering_ostreambuf(mode m, io::filtering_ostreambuf& stream) override
        {
            switch (m)
            {
                case mode::encode:
                    stream.push(io::zstd_compressor());
                    break;
                case mode::decode:
                    stream.push(io::zstd_decompressor());
                    break;
                default:
                    break;
            }
        }
    };
    class brotli_compressor_adapter : public basic_compressor
    {
      protected:
        void
        init_filtering_ostreambuf(mode m, io::filtering_ostreambuf& stream) override
        {
            switch (m)
            {
                case mode::encode:
                    stream.push(brotli_compressor());
                    break;
                case mode::decode:
                    stream.push(brotli_decompressor());
                    break;
                default:
                    break;
            }
        }
    };

#endif

    compressor_factory::compressor_factory()
    {
        register_compressor("identity", []() { return nullptr; }, false);
#ifdef HTTPLIB_ENABLED_COMPRESS
        register_compressor("gzip", []() { return std::make_unique<gzip_compressor_adapter>(); });
        register_compressor("deflate", []() { return std::make_unique<zlib_compressor_adapter>(); });
        register_compressor("zstd", []() { return std::make_unique<zstd_compressor_adapter>(); });
        register_compressor("br", []() { return std::make_unique<brotli_compressor_adapter>(); });
#endif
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
        static std::vector<std::string> result = [this]()
        {
            std::vector<std::string> result;
            for (auto const& v : creators_)
            {
                result.push_back(v.first);
            }
            return result;
        }();
        return result;
    }

    void
    compressor_factory::register_compressor(std::string const& encoding, create_function&& func, bool transforms)
    {
        creators_[encoding] = entry { std::move(func), transforms };
    }

    compressor::ptr
    compressor_factory::create(std::string const& encoding)
    {
        auto iter = creators_.find(encoding);
        if (iter == creators_.end())
        {
            return nullptr;
        }
        return iter->second.create();
    }

    bool
    compressor_factory::is_supported_encoding(std::string_view encoding) const
    {
        auto iter = creators_.find(encoding);
        return iter != creators_.end();
    }

    bool
    compressor_factory::is_transform_encoding(std::string_view encoding) const
    {
        auto iter = creators_.find(encoding);
        return iter != creators_.end() && iter->second.transforms;
    }

} // namespace httplib::compress
