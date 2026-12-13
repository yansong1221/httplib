#pragma once
#include <boost/system/error_code.hpp>
#include <string>
#include <type_traits>

// ============================================================================
// 压缩层错误码。
//
// 本头只放 error 枚举与 make_error_code——它们被压缩路径的调用方（codec、
// body reader/writer）与测试直接使用。底层编解码库（boost::iostreams 的
// gzip/zlib/zstd 与 brotli）以异常形式报错，把异常收敛成 error_code 的
// map_*_error 只被 compressor.cpp 使用，定义也已搬进该 .cpp：这样
// body_writer.hpp → codec.hpp → 本头 的包含链不再拖进四套编解码头。
// ============================================================================
namespace httplib::compress
{
    enum class error
    {
        encode_error = 1,      // 压缩/收尾失败
        decode_error = 2,      // 解码失败，无法归因到更细类
        bad_header = 3,        // 头无效或压缩方法不受支持
        bad_data = 4,          // 压缩数据流损坏（zlib data error）
        bad_checksum = 5,      // CRC-32 / 原始长度校验不符
        incomplete = 6,        // 流不完整 / 输入不足（含非 gzip 流的无进展情形）
        invalid_parameter = 7, // encode 专属：压缩参数/配置非法（级别、窗口等越界）
    };
    inline boost::system::error_code
    make_error_code(error e)
    {
        // error 枚举的自定义分类：message() 提供更可读的文本。
        struct category final : boost::system::error_category
        {
            char const*
            name() const noexcept override
            {
                return "httplib.compress";
            }

            std::string
            message(int ev) const override
            {
                switch (static_cast<error>(ev))
                {
                    case error::encode_error:
                        return "compression stream encode failure";
                    case error::decode_error:
                        return "compression stream decode failure";
                    case error::bad_header:
                        return "compression stream invalid or unsupported header";
                    case error::bad_data:
                        return "compression stream data corrupted";
                    case error::bad_checksum:
                        return "compression stream checksum mismatch";
                    case error::incomplete:
                        return "compression stream truncated or insufficient input";
                    case error::invalid_parameter:
                        return "compression stream invalid parameter";
                    default:
                        return "unknown compression error";
                }
            }
        };

        static category instance;
        return { static_cast<int>(e), instance };
    }
} // namespace httplib::compress

namespace boost::system
{
    template <>
    struct is_error_code_enum<httplib::compress::error> : std::true_type
    {
    };
} // namespace boost::system
