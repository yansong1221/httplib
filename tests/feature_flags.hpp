#pragma once

// Compile-time mirrors of the optional CMake features, so a test that exercises an
// unbuilt feature SKIPs instead of failing. The feature macros are PRIVATE compile
// definitions shared by the library and the in-tree test targets; they never reach
// the exported/public surface.
//
// Prefer SKIP() over #ifdef: it keeps the test case registered and visible, so a run
// reports "skipped: needs HTTPLIB_ENABLED_COMPRESS" rather than silently disappearing.
// A silently-absent test looks exactly like a passing one.

#ifdef HTTPLIB_ENABLED_SSL
#define HTTPLIB_TEST_SSL 1
#else
#define HTTPLIB_TEST_SSL 0
#endif

#ifdef HTTPLIB_ENABLED_COMPRESS
#define HTTPLIB_TEST_COMPRESS 1
#else
#define HTTPLIB_TEST_COMPRESS 0
#endif

#ifdef HTTPLIB_ENABLED_COMPRESS_ZLIB
#define HTTPLIB_TEST_COMPRESS_ZLIB 1
#else
#define HTTPLIB_TEST_COMPRESS_ZLIB 0
#endif

#ifdef HTTPLIB_ENABLED_COMPRESS_ZSTD
#define HTTPLIB_TEST_COMPRESS_ZSTD 1
#else
#define HTTPLIB_TEST_COMPRESS_ZSTD 0
#endif

#ifdef HTTPLIB_ENABLED_COMPRESS_BROTLI
#define HTTPLIB_TEST_COMPRESS_BROTLI 1
#else
#define HTTPLIB_TEST_COMPRESS_BROTLI 0
#endif

#ifdef HTTPLIB_ENABLED_DATABASE_MYSQL
#define HTTPLIB_TEST_DATABASE_MYSQL 1
#else
#define HTTPLIB_TEST_DATABASE_MYSQL 0
#endif

#ifdef HTTPLIB_ENABLED_DATABASE_SQLITE
#define HTTPLIB_TEST_DATABASE_SQLITE 1
#else
#define HTTPLIB_TEST_DATABASE_SQLITE 0
#endif

#ifdef HTTPLIB_ENABLED_DATABASE_ODBC
#define HTTPLIB_TEST_DATABASE_ODBC 1
#else
#define HTTPLIB_TEST_DATABASE_ODBC 0
#endif

#ifdef HTTPLIB_ENABLED_HTTP2
#define HTTPLIB_TEST_HTTP2 1
#else
#define HTTPLIB_TEST_HTTP2 0
#endif

#ifdef HTTPLIB_ENABLED_HTTP3
#define HTTPLIB_TEST_HTTP3 1
#else
#define HTTPLIB_TEST_HTTP3 0
#endif

#include <catch2/catch_test_macros.hpp>

#define SKIP_WITHOUT_SSL()                        \
    do                                            \
    {                                             \
        if (!HTTPLIB_TEST_SSL)                    \
        {                                         \
            SKIP("requires HTTPLIB_ENABLED_SSL"); \
        }                                         \
    } while (false)

#define SKIP_WITHOUT_COMPRESS()                        \
    do                                                 \
    {                                                  \
        if (!HTTPLIB_TEST_COMPRESS)                    \
        {                                              \
            SKIP("requires HTTPLIB_ENABLED_COMPRESS"); \
        }                                              \
    } while (false)

#define SKIP_WITHOUT_COMPRESS_ZLIB()                        \
    do                                                      \
    {                                                       \
        if (!HTTPLIB_TEST_COMPRESS_ZLIB)                    \
        {                                                   \
            SKIP("requires HTTPLIB_ENABLED_COMPRESS_ZLIB"); \
        }                                                   \
    } while (false)

#define SKIP_WITHOUT_COMPRESS_ZSTD()                        \
    do                                                      \
    {                                                       \
        if (!HTTPLIB_TEST_COMPRESS_ZSTD)                    \
        {                                                   \
            SKIP("requires HTTPLIB_ENABLED_COMPRESS_ZSTD"); \
        }                                                   \
    } while (false)

#define SKIP_WITHOUT_COMPRESS_BROTLI()                        \
    do                                                        \
    {                                                         \
        if (!HTTPLIB_TEST_COMPRESS_BROTLI)                    \
        {                                                     \
            SKIP("requires HTTPLIB_ENABLED_COMPRESS_BROTLI"); \
        }                                                     \
    } while (false)

#define SKIP_WITHOUT_DATABASE_MYSQL()                        \
    do                                                       \
    {                                                        \
        if (!HTTPLIB_TEST_DATABASE_MYSQL)                    \
        {                                                    \
            SKIP("requires HTTPLIB_ENABLED_DATABASE_MYSQL"); \
        }                                                    \
    } while (false)

#define SKIP_WITHOUT_DATABASE_SQLITE()                        \
    do                                                        \
    {                                                         \
        if (!HTTPLIB_TEST_DATABASE_SQLITE)                    \
        {                                                     \
            SKIP("requires HTTPLIB_ENABLED_DATABASE_SQLITE"); \
        }                                                     \
    } while (false)

#define SKIP_WITHOUT_DATABASE_ODBC()                        \
    do                                                      \
    {                                                       \
        if (!HTTPLIB_TEST_DATABASE_ODBC)                    \
        {                                                   \
            SKIP("requires HTTPLIB_ENABLED_DATABASE_ODBC"); \
        }                                                   \
    } while (false)

#define SKIP_WITHOUT_HTTP2()                        \
    do                                              \
    {                                               \
        if (!HTTPLIB_TEST_HTTP2)                    \
        {                                           \
            SKIP("requires HTTPLIB_ENABLED_HTTP2"); \
        }                                           \
    } while (false)

#define SKIP_WITHOUT_HTTP3()                        \
    do                                              \
    {                                               \
        if (!HTTPLIB_TEST_HTTP3)                    \
        {                                           \
            SKIP("requires HTTPLIB_ENABLED_HTTP3"); \
        }                                           \
    } while (false)
