// 压缩算法单一清单（无 include guard，供不同包含点按需重新展开）。
// 包含方先定义 HTTPLIB_COMPRESS_CODEC(name, ops)，再 include 本文件：
//   codec.hpp     展开为 extern codec_ops const ops; 声明
//   compressor.cpp 展开为 { #name, &detail::ops }, 注册表条目
// 增删算法只需在此改一行，并在 lib/CMakeLists.txt 中增删对应依赖与开关。
#ifdef HTTPLIB_ENABLED_COMPRESS_ZLIB
HTTPLIB_COMPRESS_CODEC(gzip, gzip_ops)
HTTPLIB_COMPRESS_CODEC(deflate, deflate_ops)
#endif
#ifdef HTTPLIB_ENABLED_COMPRESS_ZSTD
HTTPLIB_COMPRESS_CODEC(zstd, zstd_ops)
#endif
#ifdef HTTPLIB_ENABLED_COMPRESS_BROTLI
HTTPLIB_COMPRESS_CODEC(br, brotli_ops)
#endif
