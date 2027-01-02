#include "body/codec.hpp"
#include "compress/compressor.hpp"
#include "compress/compressor_error.hpp"
#include "feature_flags.hpp"
#include <boost/asio/buffer.hpp>
#include <catch2/catch_test_macros.hpp>
#include <cstddef>
#include <string>
#include <vector>

namespace body = httplib::detail;

TEST_CASE("Compressor: factory instance is singleton", "[compressor]")
{
    auto& f1 = httplib::compress::compressor_factory::instance();
    auto& f2 = httplib::compress::compressor_factory::instance();
    REQUIRE(&f1 == &f2);
}

TEST_CASE("Compressor: unsupported encoding returns null", "[compressor]")
{
    auto& factory = httplib::compress::compressor_factory::instance();
    REQUIRE_FALSE(factory.is_supported_encoding("unknown-encoding"));
    REQUIRE(factory.create("unknown-encoding") == nullptr);
}

TEST_CASE("Compressor: supported_encoding returns known list", "[compressor]")
{
    auto& factory = httplib::compress::compressor_factory::instance();
    SKIP_WITHOUT_COMPRESS();
    auto encodings = factory.supported_encoding();
    REQUIRE_FALSE(encodings.empty());
    REQUIRE(factory.is_supported_encoding("gzip") == static_cast<bool>(HTTPLIB_TEST_COMPRESS_ZLIB));
    REQUIRE(factory.is_supported_encoding("deflate") == static_cast<bool>(HTTPLIB_TEST_COMPRESS_ZLIB));
    REQUIRE(factory.is_supported_encoding("zstd") == static_cast<bool>(HTTPLIB_TEST_COMPRESS_ZSTD));
    REQUIRE(factory.is_supported_encoding("br") == static_cast<bool>(HTTPLIB_TEST_COMPRESS_BROTLI));
    REQUIRE(encodings.size()
            == static_cast<std::size_t>(HTTPLIB_TEST_COMPRESS_ZLIB) * 2
                   + static_cast<std::size_t>(HTTPLIB_TEST_COMPRESS_ZSTD)
                   + static_cast<std::size_t>(HTTPLIB_TEST_COMPRESS_BROTLI));
}

TEST_CASE("Compressor: gzip encode/decode roundtrip", "[compressor]")
{
    SKIP_WITHOUT_COMPRESS_ZLIB();

    auto& factory = httplib::compress::compressor_factory::instance();
    REQUIRE(factory.is_supported_encoding("gzip"));

    std::string original = "hello world from httplib compressor test!";

    auto encoder = factory.create("gzip");
    REQUIRE(encoder != nullptr);
    boost::system::error_code ec;
    encoder->init(httplib::compress::compressor::mode::encode, ec);
    REQUIRE_FALSE(ec);
    encoder->write(boost::asio::buffer(original), false, ec);
    REQUIRE_FALSE(ec);
    auto compressed_buf = encoder->buffer();
    std::string compressed(static_cast<char const*>(compressed_buf.data()), compressed_buf.size());
    REQUIRE_FALSE(compressed.empty());

    auto decoder = factory.create("gzip");
    REQUIRE(decoder != nullptr);
    decoder->init(httplib::compress::compressor::mode::decode, ec);
    REQUIRE_FALSE(ec);
    decoder->write(boost::asio::buffer(compressed), false, ec);
    REQUIRE_FALSE(ec);
    auto decompressed_buf = decoder->buffer();
    std::string decompressed(static_cast<char const*>(decompressed_buf.data()), decompressed_buf.size());

    REQUIRE(decompressed == original);
}

namespace
{
    std::string encode(std::string_view encoding, std::string const& data);

    std::string
    gzip_encode(std::string const& data)
    {
        return encode("gzip", data);
    }

    std::string
    encode(std::string_view encoding, std::string const& data)
    {
        auto& factory = httplib::compress::compressor_factory::instance();
        boost::system::error_code ec;
        auto encoder = factory.create(std::string(encoding));
        if (!encoder)
        {
            return {};
        }
        encoder->init(httplib::compress::compressor::mode::encode, ec);
        REQUIRE_FALSE(ec);
        encoder->write(boost::asio::buffer(data), false, ec);
        REQUIRE_FALSE(ec);
        auto buf = encoder->buffer();
        return { static_cast<char const*>(buf.data()), buf.size() };
    }

    // 畸形/截断压缩数据不能抛 C++ 异常，必须落到 error_code。
    void
    feed_corrupt(std::string const& wire, httplib::compress::error expected, std::string_view encoding = "gzip")
    {
        body::stream_decoder decoder;
        boost::system::error_code ec;
        decoder.reset(encoding, 0, ec);
        REQUIRE_FALSE(ec);
        decoder.feed(boost::asio::buffer(wire), ec);
        if (!ec)
        {
            decoder.flush(ec);
        }
        REQUIRE(ec == httplib::compress::make_error_code(expected));
    }
} // namespace

TEST_CASE("Compressor: truncated gzip body maps to incomplete, not exception", "[compressor]")
{
    SKIP_WITHOUT_COMPRESS_ZLIB();

    auto compressed = gzip_encode(std::string(4096, 'A'));
    REQUIRE(compressed.size() >= 4);
    feed_corrupt(compressed.substr(0, compressed.size() / 2), httplib::compress::error::incomplete);
}

// 原生 inflate 对非 gzip 头返回 Z_DATA_ERROR("incorrect header check")，可归因为 bad_header。
TEST_CASE("Compressor: corrupt gzip body maps to bad_header, not exception", "[compressor]")
{
    SKIP_WITHOUT_COMPRESS_ZLIB();

    feed_corrupt(std::string("this is definitely not a gzip stream at all", 48), httplib::compress::error::bad_header);
}

TEST_CASE("Compressor: gzip checksum mismatch maps to bad_checksum", "[compressor]")
{
    SKIP_WITHOUT_COMPRESS_ZLIB();

    auto compressed = gzip_encode(std::string(4096, 'A'));
    REQUIRE(compressed.size() >= 8);
    std::string corrupt = compressed;
    corrupt[corrupt.size() - 6] ^= 0xFF;
    feed_corrupt(corrupt, httplib::compress::error::bad_checksum);
}

TEST_CASE("Compressor: zstd bad magic maps to bad_header", "[compressor]")
{
    SKIP_WITHOUT_COMPRESS_ZSTD();

    // zstd 帧魔数错误对应 ZSTD_error_prefix_unknown（-10）→ bad_header。
    std::string wire(32, 0);
    wire[0] ^= 0xFF;
    feed_corrupt(wire, httplib::compress::error::bad_header, "zstd");
}

TEST_CASE("Compressor: deflate corrupt block maps to bad_header", "[compressor]")
{
    SKIP_WITHOUT_COMPRESS_ZLIB();

    // BTYPE=11 是保留块类型，zlib 报 "invalid block type" → bad_header。
    feed_corrupt(std::string(48, '\x07'), httplib::compress::error::bad_header, "deflate");
}

TEST_CASE("Compressor: truncated zstd body maps to incomplete", "[compressor]")
{
    SKIP_WITHOUT_COMPRESS_ZSTD();

    auto compressed = encode("zstd", std::string(4096, 'C'));
    REQUIRE(compressed.size() >= 8);
    feed_corrupt(compressed.substr(0, compressed.size() / 2), httplib::compress::error::incomplete, "zstd");
}

TEST_CASE("Compressor: brotli roundtrip via stream_decoder", "[compressor]")
{
    SKIP_WITHOUT_COMPRESS_BROTLI();

    std::string original = "brotli roundtrip payload 0123456789";
    auto wire = encode("br", original);
    REQUIRE_FALSE(wire.empty());

    body::stream_decoder decoder;
    boost::system::error_code ec;
    decoder.reset("br", 0, ec);
    REQUIRE_FALSE(ec);
    decoder.feed(boost::asio::buffer(wire), ec);
    if (!ec)
    {
        decoder.flush(ec);
    }
    REQUIRE_FALSE(ec);

    std::string out;
    char buf[64];
    for (;;)
    {
        auto n = decoder.drain(boost::asio::buffer(buf), ec);
        REQUIRE_FALSE(ec);
        if (n == 0)
        {
            break;
        }
        out.append(buf, n);
    }
    REQUIRE(out == original);
}

TEST_CASE("Compressor: brotli corrupt input maps to error_code, not exception", "[compressor]")
{
    SKIP_WITHOUT_COMPRESS_BROTLI();

    // 非 brotli 数据：开头即无效 → bad_header。
    feed_corrupt(std::string(64, '\0'), httplib::compress::error::bad_header, "br");
    // 合法流截断 → incomplete。
    auto wire = encode("br", std::string(4096, 'B'));
    REQUIRE_FALSE(wire.empty());
    feed_corrupt(wire.substr(0, wire.size() / 2), httplib::compress::error::incomplete, "br");
}

TEST_CASE("Compressor: stream_encoder resets in place across streams and encodings", "[compressor]")
{
    SKIP_WITHOUT_COMPRESS_ZLIB();
    SKIP_WITHOUT_COMPRESS_ZSTD();
    SKIP_WITHOUT_COMPRESS_BROTLI();

    body::stream_encoder encoder;
    auto roundtrip = [&](std::string_view encoding, std::string const& plain)
    {
        boost::system::error_code ec;
        encoder.reset(encoding, ec);
        REQUIRE_FALSE(ec);
        REQUIRE(encoder.transforms());
        encoder.feed(boost::asio::buffer(plain), false, ec);
        REQUIRE_FALSE(ec);
        encoder.flush(ec);
        REQUIRE_FALSE(ec);
        auto out = encoder.buffer();
        std::string wire(static_cast<char const*>(out.data()), out.size());
        auto decoded = body::decode(wire, encoding);
        REQUIRE(decoded.has_value());
        REQUIRE(*decoded == plain);
        encoder.consume_all();
    };

    roundtrip("gzip", "first gzip payload");
    roundtrip("gzip", "second gzip payload with longer text 0123456789");
    roundtrip("br", "switch to brotli payload");
    roundtrip("deflate", "switch to deflate payload");

    boost::system::error_code ec;
    encoder.reset("identity", ec);
    REQUIRE_FALSE(ec);
    REQUIRE_FALSE(encoder.transforms());
}

TEST_CASE("Compressor: same compressor resets in place across 1000 gzip streams", "[compressor]")
{
    SKIP_WITHOUT_COMPRESS_ZLIB();

    auto& factory = httplib::compress::compressor_factory::instance();
    auto encoder = factory.create("gzip");
    auto decoder = factory.create("gzip");
    REQUIRE(encoder != nullptr);
    REQUIRE(decoder != nullptr);

    boost::system::error_code ec;
    for (int i = 0; i < 1000; ++i)
    {
        std::string const plain = "gzip in-place reset stream " + std::to_string(i) + std::string(i % 64, 'z');

        encoder->init(httplib::compress::compressor::mode::encode, ec);
        REQUIRE_FALSE(ec);
        encoder->write(boost::asio::buffer(plain), false, ec);
        REQUIRE_FALSE(ec);
        encoder->finish(ec);
        REQUIRE_FALSE(ec);
        auto compressed = encoder->buffer();

        decoder->init(httplib::compress::compressor::mode::decode, ec);
        REQUIRE_FALSE(ec);
        decoder->write(compressed, true, ec);
        REQUIRE_FALSE(ec);
        decoder->finish(ec);
        REQUIRE_FALSE(ec);
        auto decompressed = decoder->buffer();
        REQUIRE(std::string(static_cast<char const*>(decompressed.data()), decompressed.size()) == plain);
    }
}
