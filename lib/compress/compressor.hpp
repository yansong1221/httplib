#pragma once
#include "httplib/forward.hpp"
#include <boost/asio/buffer.hpp>
#include <boost/system/error_code.hpp>
#include <cstddef>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace httplib::compress
{
    /// Content-Encoding 编解码器。非虚 PIMPL：zlib / zstd / Brotli 头只留在
    /// lib/compress/{zlib,zstd,brotli}_codec.cpp，不扩散到包含 codec.hpp 的十几个 TU。
    class compressor
    {
      public:
        using ptr = std::unique_ptr<compressor>;

        enum class mode
        {
            encode,
            decode,
        };

        explicit compressor(std::string_view encoding);
        ~compressor();
        compressor(compressor&&) noexcept;
        compressor& operator=(compressor&&) noexcept;

        /** 初始化或就地复位编解码状态。

            可在同一 compressor 上重复调用以开始新的一条流：原生编解码器状态就地复位
            （zlib deflateReset/inflateReset、zstd *Ctx_reset、Brotli 实例复用），
            不释放已分配的内部状态表，同时保留输出缓冲容量。跨编码复用需另建 compressor。
        */
        void init(mode m, boost::system::error_code& ec);
        net::const_buffer buffer() const;
        void write(net::const_buffer const& buffer, bool more, boost::system::error_code& ec);
        void finish(boost::system::error_code& ec);
        void consume_all();
        void consume(std::size_t bytes);

      private:
        struct impl;
        std::unique_ptr<impl> impl_;
    };

    /// 固定的编码表（gzip / deflate / zstd / br）。未启用压缩时表为空，
    /// create() 返回 nullptr，编解码按 identity 透传。
    class compressor_factory
    {
      public:
        std::vector<std::string> const& supported_encoding() const;

        compressor::ptr create(std::string_view encoding);

        bool is_supported_encoding(std::string_view encoding) const;

        static compressor_factory& instance();

      private:
        compressor_factory() = default;
    };
} // namespace httplib::compress
