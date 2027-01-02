set(MODULE httplib)

set(GENERATED_INCLUDE_DIR ${CMAKE_CURRENT_BINARY_DIR}/generated)
configure_file(
    ${HTTPLIB_INCLUDE_DIR}/httplib/version.hpp.in
    ${GENERATED_INCLUDE_DIR}/httplib/version.hpp
    @ONLY
)

file(GLOB_RECURSE HTTPLIB_HEADER_FILES CONFIGURE_DEPENDS "${HTTPLIB_INCLUDE_DIR}/*.h" "${HTTPLIB_INCLUDE_DIR}/*.hpp" "${HTTPLIB_INCLUDE_DIR}/*.inl")
source_group(TREE ${HTTPLIB_INCLUDE_DIR} PREFIX "include" FILES ${HTTPLIB_HEADER_FILES})

file(GLOB_RECURSE HTTPLIB_SOURCE_FILES CONFIGURE_DEPENDS ${HTTPLIB_LIB_DIR}/*.h ${HTTPLIB_LIB_DIR}/*.c ${HTTPLIB_LIB_DIR}/*.cxx ${HTTPLIB_LIB_DIR}/*.cpp ${HTTPLIB_LIB_DIR}/*.hpp)
if(NOT HTTPLIB_ENABLED_HTTP2)
    # HTTP/2 前端与共用桥接器依赖 nghttp2，未启用时相关目录/文件不参与编译
    #（其他 TU 已用 HTTPLIB_ENABLED_HTTP2 门控相应分支）。
    list(FILTER HTTPLIB_SOURCE_FILES EXCLUDE REGEX "/server/http2/")
    list(FILTER HTTPLIB_SOURCE_FILES EXCLUDE REGEX "/client/http2/")
    list(FILTER HTTPLIB_SOURCE_FILES EXCLUDE REGEX "/http/http2_bridge\\.")
endif()
if(NOT HTTPLIB_ENABLED_HTTP3)
    # HTTP/3（QUIC）前端与共用桥接器依赖 ngtcp2 + nghttp3，未启用时相关目录/文件不参与编译
    #（其他 TU 已用 HTTPLIB_ENABLED_HTTP3 门控相应分支）。
    list(FILTER HTTPLIB_SOURCE_FILES EXCLUDE REGEX "/server/http3/")
    list(FILTER HTTPLIB_SOURCE_FILES EXCLUDE REGEX "/client/http3/")
    list(FILTER HTTPLIB_SOURCE_FILES EXCLUDE REGEX "/http/http3_bridge\\.")
endif()
source_group(TREE ${HTTPLIB_LIB_DIR} PREFIX "lib" FILES ${HTTPLIB_SOURCE_FILES})

find_package(Boost REQUIRED COMPONENTS asio json url uuid CONFIG)
find_package(spdlog CONFIG REQUIRED)
find_package(fmt CONFIG REQUIRED)

if(HTTPLIB_SHARED_LIBRARY)
    add_library(${MODULE} SHARED ${HTTPLIB_HEADER_FILES} ${HTTPLIB_SOURCE_FILES})
    target_compile_definitions(${MODULE} PUBLIC HTTPLIB_SHARED_LIBRARY PRIVATE HTTPLIB_EXPORTS)
else()
    add_library(${MODULE} STATIC ${HTTPLIB_HEADER_FILES} ${HTTPLIB_SOURCE_FILES})
endif()

if(WIN32 AND HTTPLIB_SHARED_LIBRARY)
    set(RC_FILE ${GENERATED_INCLUDE_DIR}/win32_version.rc)
    configure_file(
        ${HTTPLIB_LIB_DIR}/win32_version.rc.in
        ${RC_FILE}
        @ONLY
    )
    target_sources(${MODULE} PRIVATE ${RC_FILE})
endif()

target_link_libraries(${MODULE}
PUBLIC  Boost::json Boost::asio
PUBLIC  spdlog::spdlog fmt::fmt
PRIVATE Boost::url Boost::uuid
)

target_include_directories(${MODULE} 
    PUBLIC 
        $<BUILD_INTERFACE:${HTTPLIB_INCLUDE_DIR}>
        $<BUILD_INTERFACE:${GENERATED_INCLUDE_DIR}>
        $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
    PRIVATE ${HTTPLIB_LIB_DIR}
)

if (MSVC)
    target_compile_options(${MODULE} PRIVATE /bigobj)
endif()

if(HTTPLIB_ENABLED_PCH)
    # SSL 头只挂给库自身：它经 ssl_category::message() 引 libcrypto 符号，而
    # OpenSSL 是本库的 PRIVATE 依赖，不向 examples 等消费者传播（见 cmake/
    # httplib_pch.hpp 顶部的说明）。
    set(_httplib_pch_headers ${HTTPLIB_PCH_HEADERS})
    if(HTTPLIB_ENABLED_SSL)
        list(APPEND _httplib_pch_headers ${HTTPLIB_PCH_DIR}/httplib_pch_ssl.hpp)
    endif()
    target_precompile_headers(${MODULE} PRIVATE ${_httplib_pch_headers})
endif()

# 能力特征位只注入本库编译单元：公共头零宏，未启用能力的运行期收口见
# server_impl.cpp / http_stream.hpp 的 #else 分支与 lib/jwt/*.cpp 的失效桩段。
target_compile_definitions(${MODULE} PRIVATE ${HTTPLIB_FEATURE_DEFINITIONS})

# jwt 模块条件编译：门控由 HTTPLIB_FEATURE_DEFINITIONS（PRIVATE 定义，见
# 根 CMakeLists）驱动，jwt 头文件树与 lib 编译单元自行 #ifdef 感知——CMake 只
# 负责依赖查找与链接，宏不进任何导出接口（DATABASE/COMPRESS/SSL 同规）。
# HTTPS/WSS 通道（HTTPLIB_ENABLED_SSL 走 boost::asio::ssl）与 jwt-cpp 都要
# OpenSSL：历史上通道的链路是被 jwt 的无条件 OpenSSL 链接顺带 carry 的，jwt
# 抽门控后两处显式声明，SSL=ON + JWT=OFF 与 SSL=OFF + JWT=ON 都自洽。
if(HTTPLIB_ENABLED_SSL OR HTTPLIB_ENABLED_JWT)
    find_package(OpenSSL REQUIRED)
    target_link_libraries(${MODULE} PRIVATE OpenSSL::SSL OpenSSL::Crypto)
endif()

if(HTTPLIB_ENABLED_JWT)
    find_package(jwt-cpp CONFIG REQUIRED)
    target_link_libraries(${MODULE} PRIVATE jwt-cpp::jwt-cpp)
    # jwt-cpp 0.7.1 起 builder 模板改为 <Clock, Traits>；0.7.0 仍是 <Traits>。
    if(jwt-cpp_VERSION VERSION_LESS "0.7.1")
        target_compile_definitions(${MODULE} PRIVATE HTTPLIB_JWT_CPP_LEGACY_BUILDER=1)
    endif()
endif()

if(HTTPLIB_ENABLED_COMPRESS)
    # 压缩层直接用 zlib / zstd / Brotli C API，不再经过 Boost.Iostreams。
    # 各后端按子开关独立裁剪：未启用者 TU 整体为空，也不查找/链接其依赖。
    if(HTTPLIB_ENABLED_COMPRESS_ZLIB)
        find_package(ZLIB REQUIRED)
        target_link_libraries(${MODULE} PRIVATE ZLIB::ZLIB)
    endif()
    if(HTTPLIB_ENABLED_COMPRESS_ZSTD)
        find_package(zstd CONFIG REQUIRED)
        if(TARGET zstd::libzstd_static)
            set(HTTPLIB_ZSTD_TARGET zstd::libzstd_static)
        elseif(TARGET zstd::libzstd_shared)
            set(HTTPLIB_ZSTD_TARGET zstd::libzstd_shared)
        else()
            set(HTTPLIB_ZSTD_TARGET zstd::libzstd)
        endif()
        target_link_libraries(${MODULE} PRIVATE ${HTTPLIB_ZSTD_TARGET})
    endif()
    if(HTTPLIB_ENABLED_COMPRESS_BROTLI)
        find_package(unofficial-brotli CONFIG REQUIRED)
        target_link_libraries(${MODULE} PRIVATE unofficial::brotli::brotlidec unofficial::brotli::brotlienc)
    endif()
endif()

if(HTTPLIB_ENABLED_HTTP2)
    # nghttp2 只被 HTTP/2 前端内部（服务端与客户端共用）使用，按 PRIVATE 依赖链接；
    # vcpkg 的 nghttp2 port 只安装 pkg-config 不安装 CMake config，因此找不到 config
    # 时回退到头/库查找。
    find_package(nghttp2 CONFIG QUIET)
    if(NOT TARGET nghttp2::nghttp2)
        find_path(NGHTTP2_INCLUDE_DIR NAMES nghttp2/nghttp2.h REQUIRED)
        find_library(NGHTTP2_LIBRARY NAMES nghttp2 libnghttp2 REQUIRED)
        add_library(nghttp2::nghttp2 UNKNOWN IMPORTED)
        set_target_properties(nghttp2::nghttp2 PROPERTIES
            IMPORTED_LOCATION "${NGHTTP2_LIBRARY}"
            INTERFACE_INCLUDE_DIRECTORIES "${NGHTTP2_INCLUDE_DIR}")
    endif()
    target_link_libraries(${MODULE} PRIVATE nghttp2::nghttp2)
endif()

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    # Linux 常链接 liburing：BOOST_ASIO_HAS_IO_URING 影响 Asio 的 inline 代码与
    # io_context 服务集，必须 PUBLIC 让库、测试/示例与下游消费者所有 Asio TU 一致；
    # 它同时让 Asio 推导出 BOOST_ASIO_HAS_FILE，由 file_io.cpp 按 include 选择后端，
    # ring 初始化失败在运行期回退线程池 + pread。
    target_compile_definitions(${MODULE} PUBLIC BOOST_ASIO_HAS_IO_URING=1)
    target_include_directories(${MODULE} PUBLIC ${LIBURING_INCLUDE_DIR})
    target_link_libraries(${MODULE} PUBLIC ${LIBURING_LIBRARY})
    if(HTTPLIB_ENABLED_IO_URING_SOCKETS)
        # 实验开关：Asio io_uring 默认后端（无 epoll）。IO_URING_AS_DEFAULT 由
        # !EPOLL && IO_URING 推导，socket/acceptor/timer 全走 io_uring_service。
        target_compile_definitions(${MODULE} PUBLIC BOOST_ASIO_DISABLE_EPOLL=1)
    endif()
endif()

if(HTTPLIB_ENABLED_HTTP3)
    # ngtcp2（OpenSSL 后端）+ nghttp3 只被 HTTP/3 前端内部（服务端与客户端共用）使用，
    # 按 PRIVATE 依赖链接；vcpkg 同时安装 CMake config，找不到时回退到头/库查找。
    find_package(ngtcp2 CONFIG QUIET)
    if(NOT TARGET ngtcp2::ngtcp2)
        find_path(NGTCP2_INCLUDE_DIR NAMES ngtcp2/ngtcp2.h REQUIRED)
        find_library(NGTCP2_LIBRARY NAMES ngtcp2 libngtcp2 REQUIRED)
        find_library(NGTCP2_CRYPTO_OSSL_LIBRARY NAMES ngtcp2_crypto_ossl libngtcp2_crypto_ossl REQUIRED)
        add_library(ngtcp2::ngtcp2 UNKNOWN IMPORTED)
        set_target_properties(ngtcp2::ngtcp2 PROPERTIES
            IMPORTED_LOCATION "${NGTCP2_LIBRARY}"
            INTERFACE_INCLUDE_DIRECTORIES "${NGTCP2_INCLUDE_DIR}")
        add_library(ngtcp2::ngtcp2_crypto_ossl UNKNOWN IMPORTED)
        set_target_properties(ngtcp2::ngtcp2_crypto_ossl PROPERTIES
            IMPORTED_LOCATION "${NGTCP2_CRYPTO_OSSL_LIBRARY}"
            INTERFACE_INCLUDE_DIRECTORIES "${NGTCP2_INCLUDE_DIR}"
            INTERFACE_LINK_LIBRARIES "ngtcp2::ngtcp2;OpenSSL::SSL")
    endif()
    find_package(nghttp3 CONFIG QUIET)
    if(NOT TARGET nghttp3::nghttp3)
        find_path(NGHTTP3_INCLUDE_DIR NAMES nghttp3/nghttp3.h REQUIRED)
        find_library(NGHTTP3_LIBRARY NAMES nghttp3 libnghttp3 REQUIRED)
        add_library(nghttp3::nghttp3 UNKNOWN IMPORTED)
        set_target_properties(nghttp3::nghttp3 PROPERTIES
            IMPORTED_LOCATION "${NGHTTP3_LIBRARY}"
            INTERFACE_INCLUDE_DIRECTORIES "${NGHTTP3_INCLUDE_DIR}")
    endif()
    target_link_libraries(${MODULE} PRIVATE ngtcp2::ngtcp2 ngtcp2::ngtcp2_crypto_ossl nghttp3::nghttp3)
endif()
# 数据库核心模块无外部依赖；每个后端只查找/链接自己需要的依赖，
# 未启用的后端 TU 整体为空。
if(HTTPLIB_ENABLED_DATABASE_MYSQL)
    find_package(Boost REQUIRED COMPONENTS mysql charconv CONFIG)
    target_link_libraries(${MODULE} PRIVATE Boost::mysql Boost::charconv)
endif()

if(HTTPLIB_ENABLED_DATABASE_SQLITE)
    find_package(unofficial-sqlite3 CONFIG REQUIRED)
    target_link_libraries(${MODULE} PRIVATE unofficial::sqlite3::sqlite3)
endif()

if(HTTPLIB_ENABLED_DATABASE_ODBC)
    if(WIN32)
        target_link_libraries(${MODULE} PRIVATE odbc32)
    else()
        find_library(ODBC_LIB odbc REQUIRED)
        target_link_libraries(${MODULE} PRIVATE ${ODBC_LIB} ${CMAKE_DL_LIBS})
    endif()
endif()


if (WIN32)
    include (win32_version.cmake)

    get_WIN32_WINNT(winnt_version)

    target_compile_definitions(
        ${MODULE}
        PUBLIC
            _WIN32_WINNT=${winnt_version}   # Keep this public so user's can't accidentally use conflicting versions
    )
endif()

include(GNUInstallDirs)

install(TARGETS ${MODULE}
    EXPORT httplib-targets
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
)

install(DIRECTORY ${HTTPLIB_INCLUDE_DIR}/httplib
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
    PATTERN "*.hpp.in" EXCLUDE
)
install(FILES ${GENERATED_INCLUDE_DIR}/httplib/version.hpp
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/httplib
)

install(EXPORT httplib-targets
    NAMESPACE httplib::
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/httplib
)

include(CMakePackageConfigHelpers)
configure_package_config_file(
    ${PROJECT_SOURCE_DIR}/cmake/httplib-config.cmake.in
    ${CMAKE_CURRENT_BINARY_DIR}/httplib-config.cmake
    INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/httplib
)
install(FILES ${CMAKE_CURRENT_BINARY_DIR}/httplib-config.cmake
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/httplib
)
