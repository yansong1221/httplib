find_package(Catch2 CONFIG REQUIRED)
find_package(jwt-cpp CONFIG REQUIRED)

# Shared test support: common helper headers, Catch2 main, internal lib headers.
add_library(httplib_test_support INTERFACE)
set_target_properties(httplib_test_support PROPERTIES FOLDER "tests")
target_link_libraries(httplib_test_support
    INTERFACE
        httplib
        Catch2::Catch2WithMain
)
target_include_directories(httplib_test_support
    INTERFACE
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${HTTPLIB_LIB_DIR}
)

if(HTTPLIB_ENABLED_SSL)
    find_package(OpenSSL REQUIRED)
    target_link_libraries(httplib_test_support INTERFACE OpenSSL::SSL OpenSSL::Crypto)
endif()

# 能力特征位与库共享同一组定义（根 CMakeLists 汇总的 PRIVATE 列表）：这里
# 镜像给测试 TU，供 tests/feature_flags.hpp 的 SKIP 判断使用；不进入导出接口。
target_compile_definitions(httplib_test_support INTERFACE ${HTTPLIB_FEATURE_DEFINITIONS})

# 全局 operator new 计数探针只能观察同一模块内的分配；shared 构建把库放进 DLL 后
# 探针看不到库内分配，只有静态构建有意义。
if(NOT HTTPLIB_SHARED_LIBRARY)
    target_compile_definitions(httplib_test_support INTERFACE HTTPLIB_TEST_STATIC_BUILD=1)
endif()

if(MSVC)
    target_compile_options(httplib_test_support INTERFACE /bigobj)
endif()

# shared 构建下 DLL 只导出公共 API（HTTPLIB_API 只标注在 include/httplib/ 上），
# 而白盒测试直接调用 lib 内部类型（detail:: / db:: / server:: 的内部实现、
# compress::compressor_factory 等），这些符号不在导出表里，链接必然 LNK2019。
# 这类文件继续在静态配置里跑；shared 只保留走公共 API 的黑盒测试。
function(httplib_is_whitebox out src)
    file(READ ${src} _txt)
    if(_txt MATCHES "#include[ \t]+\"(body/|compress/|db/|client/|http/|server/|stream/|util/|html/|jwt/)")
        set(${out} TRUE PARENT_SCOPE)
    else()
        set(${out} FALSE PARENT_SCOPE)
    endif()
endfunction()

function(add_httplib_test name label)
    set(_sources ${ARGN})
    if(HTTPLIB_SHARED_LIBRARY)
        set(_kept "")
        foreach(_src IN LISTS _sources)
            httplib_is_whitebox(_whitebox ${CMAKE_CURRENT_SOURCE_DIR}/${_src})
            if(_whitebox)
                message(STATUS "HTTPLIB: ${name}: skipping white-box ${_src} (shared build exports public API only)")
            else()
                list(APPEND _kept ${_src})
            endif()
        endforeach()
        set(_sources ${_kept})
        if(NOT _sources)
            message(STATUS "HTTPLIB: skipping ${name} (shared build: no black-box sources left)")
            return()
        endif()
    endif()

    add_executable(${name} ${_sources})
    source_group(TREE ${CMAKE_CURRENT_SOURCE_DIR} FILES ${_sources})
    target_link_libraries(${name} PRIVATE httplib_test_support)
    set_target_properties(${name} PROPERTIES FOLDER "tests")

    if(HTTPLIB_ENABLED_PCH)
        target_precompile_headers(${name} PRIVATE
            ${HTTPLIB_PCH_HEADERS}
            ${HTTPLIB_PCH_DIR}/httplib_pch_tests.hpp)
    endif()

    add_test(NAME ${name} COMMAND $<TARGET_FILE:${name}>)
    set_tests_properties(${name} PROPERTIES LABELS "${label}" TIMEOUT 300)

    # 测试必须保持 TU 隔离，不参与 unity build：
    #   1. 各测试文件在匿名 namespace 里定义了同名辅助函数（set_text / read_file /
    #      arm_watchdog / as_string），凑批后匿名 namespace 合并，直接撞名；
    #   2. http_methods_test.cpp 给 httplib::headers 补了构造函数，跨 TU 给库类加
    #      成员只在"每个测试文件自成一个 TU"的前提下才成立。
    set_target_properties(${name} PROPERTIES UNITY_BUILD OFF)
endfunction()

add_httplib_test(httplib_test_core core
    action_queue_test.cpp
    allocation_probe_test.cpp
    aspect_test.cpp
    async_event_test.cpp
    async_mutex_test.cpp
    body_arena_test.cpp
    body_pipeline_test.cpp
    body_reader_test.cpp
    body_utils_test.cpp
    chunked_test.cpp
    client_ip_test.cpp
    controller_test.cpp
    dto_alias_scope_test.cpp
    exchange_contract_test.cpp
    fields_allocator_test.cpp
    fnv_test.cpp
    http_stream_test.cpp
    json_dto_test.cpp
    lazy_request_test.cpp
    middleware_test.cpp
    query_dto_test.cpp
    server_regression_test.cpp
    request_data_test.cpp
    router_group_test.cpp
    router_test.cpp
    server_lifecycle_test.cpp
    session_cookie_test.cpp
    simd_test.cpp
    stream_response_test.cpp
    ticker_test.cpp
    timeout_scheduler_test.cpp
    url_test.cpp
    when_all_test.cpp
)

add_httplib_test(httplib_test_http http
    compressor_test.cpp
    enum_conv_test.cpp
    headers_test.cpp
    http_methods_test.cpp
    mount_point_test.cpp
    ndjson_test.cpp
    response_test.cpp
    sse_test.cpp
    websocket_test.cpp
)

add_httplib_test(httplib_test_client client
    client_contract_test.cpp
    client_error_test.cpp
    client_pool_test.cpp
    client_protocol_test.cpp
    client_test.cpp
    downloader_test.cpp
    request_reflection_test.cpp
)

add_httplib_test(httplib_test_proxy proxy
    proxy_strategy_test.cpp
    proxy_test.cpp
)

if(HTTPLIB_ENABLED_JWT)
    # jwt 模块条件编译：仅依赖 jwt-cpp（HS 也走 OpenSSL 的 HMAC），与库的
    # HTTPLIB_ENABLED_SSL 开关无关。
    add_httplib_test(httplib_test_jwt jwt
        jwt_test.cpp
        jwt_p0_test.cpp
    )
    target_link_libraries(httplib_test_jwt PRIVATE jwt-cpp::jwt-cpp)
else()
    message(STATUS "HTTPLIB: skipping httplib_test_jwt (HTTPLIB_ENABLED_JWT=OFF)")
endif()

if(HTTPLIB_ENABLED_HTTP2)
    # HTTP/2 测试用 nghttp2 作为客户端会话；仅依赖公共 API，shared 构建也保留。
    find_package(nghttp2 CONFIG QUIET)
    if(NOT TARGET nghttp2::nghttp2)
        find_path(NGHTTP2_INCLUDE_DIR NAMES nghttp2/nghttp2.h REQUIRED)
        find_library(NGHTTP2_LIBRARY NAMES nghttp2 libnghttp2 REQUIRED)
        add_library(nghttp2::nghttp2 UNKNOWN IMPORTED)
        set_target_properties(nghttp2::nghttp2 PROPERTIES
            IMPORTED_LOCATION "${NGHTTP2_LIBRARY}"
            INTERFACE_INCLUDE_DIRECTORIES "${NGHTTP2_INCLUDE_DIR}")
    endif()
    add_httplib_test(httplib_test_http2 http2
        http2_test.cpp
        client_http2_test.cpp
    )
    target_link_libraries(httplib_test_http2 PRIVATE nghttp2::nghttp2)
else()
    message(STATUS "HTTPLIB: skipping httplib_test_http2 (HTTPLIB_ENABLED_HTTP2=OFF)")
endif()

if(HTTPLIB_ENABLED_HTTP3)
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
    add_httplib_test(httplib_test_http3 http3
        http3_test.cpp
        client_http3_test.cpp
    )
    target_link_libraries(httplib_test_http3 PRIVATE
        ngtcp2::ngtcp2 ngtcp2::ngtcp2_crypto_ossl nghttp3::nghttp3)
else()
    message(STATUS "HTTPLIB: skipping httplib_test_http3 (HTTPLIB_ENABLED_HTTP3=OFF)")
endif()

# 数据库核心模块始终编译；各后端套件在自己的 TU 里按后端宏
# 编译成 skip 用例（see tests/feature_flags.hpp）。
add_httplib_test(httplib_test_db db
    db_alias_scope_test.cpp
    db_bug_test.cpp
    db_dto_row_test.cpp
    db_error_test.cpp
    db_regression_test.cpp
    db_retry_test.cpp
    db_sql_fragment_test.cpp
    mysql_test.cpp
    odbc_test.cpp
    sqlite_test.cpp
)
# 共享库构建会剔除引用 lib/ 内部头的白盒 db 套件；若所有后端又都关闭，
# 剩余用例全部 SKIP，Catch2 以「无测试运行」退出码 4 结束。向 ctest 声明
# 该退出码为 skip，避免被误报为失败（其他配置不受影响：实际运行时退出码为 0）。
set_tests_properties(httplib_test_db PROPERTIES SKIP_RETURN_CODE 4)
