cmake_minimum_required(VERSION 3.18 FATAL_ERROR)
project(httplib VERSION 1.0.5)

get_directory_property(_HAS_PARENT PARENT_DIRECTORY)
if(_HAS_PARENT)
    set(IS_ROOT_PROJECT OFF)
else()
    set(IS_ROOT_PROJECT ON)
endif()

if(IS_ROOT_PROJECT)

    if(CMAKE_SIZEOF_VOID_P EQUAL 8)
        set(OUTPUT_DIR_DEBUG ${CMAKE_CURRENT_SOURCE_DIR}/bin/x64/Debug)
        set(OUTPUT_DIR_RELEASE ${CMAKE_CURRENT_SOURCE_DIR}/bin/x64/Release)
    else () 
        set(OUTPUT_DIR_DEBUG ${CMAKE_CURRENT_SOURCE_DIR}/bin/x86/Debug)
        set(OUTPUT_DIR_RELEASE ${CMAKE_CURRENT_SOURCE_DIR}/bin/x86/Release)
    endif()

    set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY_DEBUG ${OUTPUT_DIR_DEBUG})
    set(CMAKE_LIBRARY_OUTPUT_DIRECTORY_DEBUG ${OUTPUT_DIR_DEBUG})
    set(CMAKE_RUNTIME_OUTPUT_DIRECTORY_DEBUG ${OUTPUT_DIR_DEBUG})

    set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY_RELEASE ${OUTPUT_DIR_RELEASE})
    set(CMAKE_LIBRARY_OUTPUT_DIRECTORY_RELEASE ${OUTPUT_DIR_RELEASE})
    set(CMAKE_RUNTIME_OUTPUT_DIRECTORY_RELEASE ${OUTPUT_DIR_RELEASE})

    set_property(GLOBAL PROPERTY USE_FOLDERS ON)

endif(IS_ROOT_PROJECT)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(HTTPLIB_ENABLED_UNITY_BUILD "Enable unity/jumbo builds (CI recommended, slower incremental)" OFF)
if(HTTPLIB_ENABLED_UNITY_BUILD)
    set(CMAKE_UNITY_BUILD ON)
    set(CMAKE_UNITY_BUILD_BATCH_SIZE 8)
endif()

if(MSVC)
    add_compile_options(/MP)
endif()

# Sanitizers. MSVC supports only ASan (x64 only). Clang/GCC support address+undefined.
# TSan is mutually exclusive with ASan and must be requested on its own.
#
# NOTE: output directories are shared with normal builds, so an instrumented httplib.lib
# overwrites the non-instrumented one. Clean bin/ when switching between the two.
set(HTTPLIB_SANITIZER "none" CACHE STRING "Enable sanitizers: none, address, undefined, thread")
set_property(CACHE HTTPLIB_SANITIZER PROPERTY STRINGS none address undefined thread)

if(NOT HTTPLIB_SANITIZER STREQUAL "none")
    message(STATUS "HTTPLIB: sanitizer '${HTTPLIB_SANITIZER}' enabled")

    if(HTTPLIB_SANITIZER STREQUAL "thread")
        if(MSVC)
            message(FATAL_ERROR "HTTPLIB: MSVC has no TSan. Use clang with -fsanitize=thread, or -DCMAKE_CXX_COMPILER=clang-cl.")
        endif()
        add_compile_options(-fsanitize=thread -fno-omit-frame-pointer -g)
        add_link_options(-fsanitize=thread)
    elseif(HTTPLIB_SANITIZER STREQUAL "address" OR HTTPLIB_SANITIZER STREQUAL "undefined")
        if(MSVC)
            if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
                message(FATAL_ERROR "HTTPLIB: MSVC ASan requires a 64-bit (x64) target.")
            endif()
            if(HTTPLIB_SANITIZER STREQUAL "undefined")
                message(FATAL_ERROR "HTTPLIB: MSVC has no UBSan. Use clang with -fsanitize=undefined.")
            endif()
            add_compile_options(/fsanitize=address)
            add_link_options(/fsanitize=address)
            # ASan needs the debug CRT to interpose correctly, and optimization off keeps
            # stack traces usable.
            add_compile_options(/Zi /Od)
        else()
            add_compile_options(-fsanitize=${HTTPLIB_SANITIZER} -fno-omit-frame-pointer -g)
            add_link_options(-fsanitize=${HTTPLIB_SANITIZER})
            add_compile_options(-fno-optimize-sibling-calls)
        endif()
    else()
        message(FATAL_ERROR "HTTPLIB: unknown HTTPLIB_SANITIZER '${HTTPLIB_SANITIZER}'. Use none, address, undefined or thread.")
    endif()

    # A unity TU merges unrelated TUs into one, which hides sanitizer reports.
    if(HTTPLIB_ENABLED_UNITY_BUILD)
        message(WARNING "HTTPLIB: HTTPLIB_ENABLED_UNITY_BUILD is forced OFF under sanitizers "
                        "(a unity TU merges unrelated TUs, which hides sanitizer reports).")
    endif()
    set(CMAKE_UNITY_BUILD OFF)
endif()

set(HTTPLIB_INCLUDE_DIR ${CMAKE_CURRENT_SOURCE_DIR}/include)
set(HTTPLIB_LIB_DIR ${CMAKE_CURRENT_SOURCE_DIR}/lib)

# 预编译头：把多数 TU 共用的重头（Boost.Asio）只解析一次。默认开启——单 TU
# 前端时间里约一半花在这些头的解析上。需要逐 TU 验证头文件自包含时用
# -DHTTPLIB_ENABLED_PCH=OFF 关掉。
option(HTTPLIB_ENABLED_PCH "Enable precompiled headers (faster full builds)" ON)
option(HTTPLIB_ENABLED_SIMD "Enable internal SSE2/NEON vectorized primitives" ON)
set(HTTPLIB_PCH_DIR ${CMAKE_CURRENT_SOURCE_DIR}/cmake)
set(HTTPLIB_PCH_HEADERS "")
if(HTTPLIB_ENABLED_PCH)
    set(HTTPLIB_PCH_HEADERS ${HTTPLIB_PCH_DIR}/httplib_pch.hpp)
endif()


option(HTTPLIB_ENABLED_SSL "HTTLIB ENABLED SSL" OFF)
option(HTTPLIB_ENABLED_COMPRESS "HTTLIB ENABLED COMPRESS" OFF)
option(HTTPLIB_ENABLED_COMPRESS_ZLIB "HTTLIB ENABLED COMPRESS zlib backend (gzip/deflate)" ON)
option(HTTPLIB_ENABLED_COMPRESS_ZSTD "HTTLIB ENABLED COMPRESS zstd backend" ON)
option(HTTPLIB_ENABLED_COMPRESS_BROTLI "HTTLIB ENABLED COMPRESS Brotli backend" ON)
option(HTTPLIB_ENABLED_HTTP2 "HTTLIB ENABLED HTTP/2 server (requires nghttp2)" OFF)
option(HTTPLIB_ENABLED_HTTP3 "HTTLIB ENABLED HTTP/3 (QUIC, requires ngtcp2 + nghttp3 + SSL)" OFF)
option(HTTPLIB_ENABLED_IO_URING_SOCKETS "实验：Boost.Asio 的 socket/timer 改用 io_uring 默认后端（仅 Linux）" OFF)
if(HTTPLIB_ENABLED_HTTP3 AND NOT HTTPLIB_ENABLED_SSL)
    message(FATAL_ERROR "HTTPLIB: HTTPLIB_ENABLED_HTTP3 requires HTTPLIB_ENABLED_SSL=ON (QUIC runs over TLS 1.3).")
endif()
if(HTTPLIB_ENABLED_IO_URING_SOCKETS AND NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
    message(FATAL_ERROR "HTTPLIB: HTTPLIB_ENABLED_IO_URING_SOCKETS is supported on Linux only.")
endif()
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    # Linux 常链接 liburing：BOOST_ASIO_HAS_IO_URING 影响 Asio inline 代码，
    # 由 lib/CMakeLists.txt PUBLIC 传播以保证所有 Asio TU 一致；文件读后端由
    # file_io.cpp 按 include 选择，ring 初始化失败在运行期回退线程池 + pread。
    find_path(LIBURING_INCLUDE_DIR NAMES liburing.h)
    find_library(LIBURING_LIBRARY NAMES uring)
    if(NOT LIBURING_INCLUDE_DIR OR NOT LIBURING_LIBRARY)
        message(FATAL_ERROR "HTTPLIB: Linux builds require liburing headers and library.")
    endif()
endif()
# 数据库核心模块（session/pool/绑定/结果）始终编译，无外部依赖。
# 以下开关只按需启用具体后端及其依赖；未启用的后端不注册，
# connect() 会以 unknown_backend 收口。
option(HTTPLIB_ENABLED_DATABASE_MYSQL "HTTLIB ENABLED DATABASE MySQL backend (requires Boost.MySQL 1.85+)" OFF)
option(HTTPLIB_ENABLED_DATABASE_SQLITE "HTTLIB ENABLED DATABASE SQLite backend" OFF)
option(HTTPLIB_ENABLED_DATABASE_ODBC "HTTLIB ENABLED DATABASE ODBC backend" OFF)
option(HTTPLIB_ENABLED_JWT "HTTLIB ENABLED JWT (delegates jwt-cpp; requires OpenSSL)" ON)
option(HTTPLIB_ENABLED_EXAMPLES "HTTLIB Build Examples" ${IS_ROOT_PROJECT})
option(HTTPLIB_ENABLED_TESTS "HTTLIB Build Tests" ${IS_ROOT_PROJECT})
option(HTTPLIB_SHARED_LIBRARY "HTTLIB Build Shared Library" OFF)

# 能力特征位：只以 PRIVATE 编译定义注入库自身（以及本仓库内的测试/示例），
# 不进导出接口。公共头恒定声明全部 API、零宏，能力缺失在运行期以
# protocol_not_supported（或 not_supported 错误码）收口。
set(HTTPLIB_FEATURE_DEFINITIONS "")
foreach(feature IN ITEMS SSL COMPRESS JWT SIMD HTTP2 HTTP3)
    if(HTTPLIB_ENABLED_${feature})
        list(APPEND HTTPLIB_FEATURE_DEFINITIONS HTTPLIB_ENABLED_${feature})
    endif()
endforeach()

# 后端特征位同样只注入 PRIVATE 定义：未启用后端的 TU 整体为空。
foreach(backend IN ITEMS MYSQL SQLITE ODBC)
    if(HTTPLIB_ENABLED_DATABASE_${backend})
        list(APPEND HTTPLIB_FEATURE_DEFINITIONS HTTPLIB_ENABLED_DATABASE_${backend})
    endif()
endforeach()
foreach(codec IN ITEMS ZLIB ZSTD BROTLI)
    if(HTTPLIB_ENABLED_COMPRESS AND HTTPLIB_ENABLED_COMPRESS_${codec})
        list(APPEND HTTPLIB_FEATURE_DEFINITIONS HTTPLIB_ENABLED_COMPRESS_${codec})
    endif()
endforeach()

add_subdirectory(lib)

if(HTTPLIB_ENABLED_EXAMPLES)
    add_subdirectory(examples)
endif()

if(HTTPLIB_ENABLED_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()
