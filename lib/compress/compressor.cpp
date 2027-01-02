#include "compress/codec.hpp"
#include "httplib/util/string_util.hpp"
#include <array>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace httplib::compress
{
#ifdef HTTPLIB_ENABLED_COMPRESS
    namespace
    {
        struct codec_entry
        {
            std::string_view name;
            detail::codec_ops const* ops;
        };

        // 编码表由单一清单展开；工厂查询、supported_encoding() 与 compressor 构造都来源于此。
#define HTTPLIB_COMPRESS_CODEC(name, ops) { #name, &detail::ops },
        constexpr auto codecs = std::to_array<codec_entry>({
#include "compress/codec_list.hpp"
        });
#undef HTTPLIB_COMPRESS_CODEC

        codec_entry const*
        find_codec(std::string_view encoding)
        {
            for (auto const& entry : codecs)
            {
                if (httplib::util::iequals(entry.name, encoding))
                {
                    return &entry;
                }
            }
            return nullptr;
        }
    } // namespace

    struct compressor::impl
    {
        explicit impl(std::string_view encoding)
        {
            auto const* entry = find_codec(encoding);
            if (!entry)
            {
                throw std::invalid_argument("httplib: unsupported content encoding");
            }
            ops_ = entry->ops;
        }

        ~impl() { ops_->destroy(state_); }

        impl(impl const&) = delete;
        impl& operator=(impl const&) = delete;

        void
        init(mode m, boost::system::error_code& ec)
        {
            ops_->init(state_, buffer_, m, ec);
        }

        net::const_buffer
        buffer() const
        {
            return buffer_.buffer();
        }

        void
        write(net::const_buffer const& buf, bool more, boost::system::error_code& ec)
        {
            ops_->write(state_, buf, more, ec);
        }

        void
        finish(boost::system::error_code& ec)
        {
            ops_->finish(state_, ec);
        }

        void
        consume_all()
        {
            buffer_.clear();
        }

        void
        consume(std::size_t bytes)
        {
            buffer_.consume(bytes);
        }

      private:
        detail::codec_ops const* ops_ = nullptr;
        detail::buffer_storage buffer_;
        detail::codec_slot state_;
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
