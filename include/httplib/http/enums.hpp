
#pragma once

/// \file
/// \brief HTTP 方法 / 状态码 / 头字段枚举，以及三张枚举表的唯一 X-macro 事实来源。

#include "httplib/export.hpp"

#include <string_view>

namespace httplib
{

    // 本头不能包含任何 Boost 头。枚举与转换函数定义在 httplib::http，并在
    // httplib 根命名空间 using 保留旧名。方法/状态/字段名字表由 lib/http/enums.cpp 的
    // method_from_name / method_name / field_from_name / field_name /
    // status_reason 展开，按字面值映射，勿用 static_cast。
    //
    // 下面三张 X-macro 是枚举值、线上名字（方法名/原因短语/字段名）与标准状态码的
    // 唯一事实来源；lib/http/enums.cpp、lib/server/router_impl.h 与
    // tests/enum_conv_test.cpp 都从这里展开，新增枚举值只改这里一处。宏有意保留定义。

    // clang-format off
#define HTTPLIB_METHOD_TABLE(X) \
    X(unknown, 0, "") \
    X(delete_, 1, "DELETE") \
    X(get, 2, "GET") \
    X(head, 3, "HEAD") \
    X(post, 4, "POST") \
    X(put, 5, "PUT") \
    X(connect, 6, "CONNECT") \
    X(options, 7, "OPTIONS") \
    X(trace, 8, "TRACE") \
    X(copy, 9, "COPY") \
    X(lock, 10, "LOCK") \
    X(mkcol, 11, "MKCOL") \
    X(move, 12, "MOVE") \
    X(propfind, 13, "PROPFIND") \
    X(proppatch, 14, "PROPPATCH") \
    X(search, 15, "SEARCH") \
    X(unlock, 16, "UNLOCK") \
    X(bind, 17, "BIND") \
    X(rebind, 18, "REBIND") \
    X(unbind, 19, "UNBIND") \
    X(acl, 20, "ACL") \
    X(report, 21, "REPORT") \
    X(mkactivity, 22, "MKACTIVITY") \
    X(checkout, 23, "CHECKOUT") \
    X(merge, 24, "MERGE") \
    X(msearch, 25, "M-SEARCH") \
    X(notify, 26, "NOTIFY") \
    X(subscribe, 27, "SUBSCRIBE") \
    X(unsubscribe, 28, "UNSUBSCRIBE") \
    X(patch, 29, "PATCH") \
    X(purge, 30, "PURGE") \
    X(mkcalendar, 31, "MKCALENDAR") \
    X(link, 32, "LINK") \
    X(unlink, 33, "UNLINK")

#define HTTPLIB_STATUS_TABLE(X) \
    X(unknown, 0, "") \
    X(continue_, 100, "Continue") \
    X(switching_protocols, 101, "Switching Protocols") \
    X(processing, 102, "Processing") \
    X(early_hints, 103, "Early Hints") \
    X(ok, 200, "OK") \
    X(created, 201, "Created") \
    X(accepted, 202, "Accepted") \
    X(non_authoritative_information, 203, "Non-Authoritative Information") \
    X(no_content, 204, "No Content") \
    X(reset_content, 205, "Reset Content") \
    X(partial_content, 206, "Partial Content") \
    X(multi_status, 207, "Multi-Status") \
    X(already_reported, 208, "Already Reported") \
    X(im_used, 226, "IM Used") \
    X(multiple_choices, 300, "Multiple Choices") \
    X(moved_permanently, 301, "Moved Permanently") \
    X(found, 302, "Found") \
    X(see_other, 303, "See Other") \
    X(not_modified, 304, "Not Modified") \
    X(use_proxy, 305, "Use Proxy") \
    X(temporary_redirect, 307, "Temporary Redirect") \
    X(permanent_redirect, 308, "Permanent Redirect") \
    X(bad_request, 400, "Bad Request") \
    X(unauthorized, 401, "Unauthorized") \
    X(payment_required, 402, "Payment Required") \
    X(forbidden, 403, "Forbidden") \
    X(not_found, 404, "Not Found") \
    X(method_not_allowed, 405, "Method Not Allowed") \
    X(not_acceptable, 406, "Not Acceptable") \
    X(proxy_authentication_required, 407, "Proxy Authentication Required") \
    X(request_timeout, 408, "Request Timeout") \
    X(conflict, 409, "Conflict") \
    X(gone, 410, "Gone") \
    X(length_required, 411, "Length Required") \
    X(precondition_failed, 412, "Precondition Failed") \
    X(payload_too_large, 413, "Payload Too Large") \
    X(uri_too_long, 414, "URI Too Long") \
    X(unsupported_media_type, 415, "Unsupported Media Type") \
    X(range_not_satisfiable, 416, "Range Not Satisfiable") \
    X(expectation_failed, 417, "Expectation Failed") \
    X(i_am_a_teapot, 418, "I'm a teapot") \
    X(misdirected_request, 421, "Misdirected Request") \
    X(unprocessable_entity, 422, "Unprocessable Entity") \
    X(locked, 423, "Locked") \
    X(failed_dependency, 424, "Failed Dependency") \
    X(too_early, 425, "Too Early") \
    X(upgrade_required, 426, "Upgrade Required") \
    X(precondition_required, 428, "Precondition Required") \
    X(too_many_requests, 429, "Too Many Requests") \
    X(request_header_fields_too_large, 431, "Request Header Fields Too Large") \
    X(unavailable_for_legal_reasons, 451, "Unavailable For Legal Reasons") \
    X(internal_server_error, 500, "Internal Server Error") \
    X(not_implemented, 501, "Not Implemented") \
    X(bad_gateway, 502, "Bad Gateway") \
    X(service_unavailable, 503, "Service Unavailable") \
    X(gateway_timeout, 504, "Gateway Timeout") \
    X(http_version_not_supported, 505, "HTTP Version Not Supported") \
    X(variant_also_negotiates, 506, "Variant Also Negotiates") \
    X(insufficient_storage, 507, "Insufficient Storage") \
    X(loop_detected, 508, "Loop Detected") \
    X(not_extended, 510, "Not Extended") \
    X(network_authentication_required, 511, "Network Authentication Required")

#define HTTPLIB_FIELD_TABLE(X) \
    X(unknown, 0, "") \
    X(accept, 1, "Accept") \
    X(accept_ch, 2, "Accept-CH") \
    X(accept_charset, 3, "Accept-Charset") \
    X(accept_encoding, 4, "Accept-Encoding") \
    X(accept_language, 5, "Accept-Language") \
    X(accept_patch, 6, "Accept-Patch") \
    X(accept_post, 7, "Accept-Post") \
    X(accept_ranges, 8, "Accept-Ranges") \
    X(accept_signature, 9, "Accept-Signature") \
    X(access_control_allow_credentials, 10, "Access-Control-Allow-Credentials") \
    X(access_control_allow_headers, 11, "Access-Control-Allow-Headers") \
    X(access_control_allow_methods, 12, "Access-Control-Allow-Methods") \
    X(access_control_allow_origin, 13, "Access-Control-Allow-Origin") \
    X(access_control_expose_headers, 14, "Access-Control-Expose-Headers") \
    X(access_control_max_age, 15, "Access-Control-Max-Age") \
    X(access_control_request_headers, 16, "Access-Control-Request-Headers") \
    X(access_control_request_method, 17, "Access-Control-Request-Method") \
    X(age, 18, "Age") \
    X(allow, 19, "Allow") \
    X(alt_svc, 20, "Alt-Svc") \
    X(alt_used, 21, "Alt-Used") \
    X(authorization, 22, "Authorization") \
    X(cache_control, 23, "Cache-Control") \
    X(clear_site_data, 24, "Clear-Site-Data") \
    X(connection, 25, "Connection") \
    X(content_digest, 26, "Content-Digest") \
    X(content_disposition, 27, "Content-Disposition") \
    X(content_dpr, 28, "Content-DPR") \
    X(content_encoding, 29, "Content-Encoding") \
    X(content_language, 30, "Content-Language") \
    X(content_length, 31, "Content-Length") \
    X(content_location, 32, "Content-Location") \
    X(content_range, 33, "Content-Range") \
    X(content_security_policy, 34, "Content-Security-Policy") \
    X(content_security_policy_report_only, 35, "Content-Security-Policy-Report-Only") \
    X(content_type, 36, "Content-Type") \
    X(cookie, 37, "Cookie") \
    X(cross_origin_embedder_policy, 38, "Cross-Origin-Embedder-Policy") \
    X(cross_origin_opener_policy, 39, "Cross-Origin-Opener-Policy") \
    X(cross_origin_resource_policy, 40, "Cross-Origin-Resource-Policy") \
    X(date, 41, "Date") \
    X(deprecation, 42, "Deprecation") \
    X(device_memory, 43, "Device-Memory") \
    X(digest, 44, "Digest") \
    X(dnt, 45, "DNT") \
    X(dpr, 46, "DPR") \
    X(etag, 47, "ETag") \
    X(expect, 48, "Expect") \
    X(expect_ct, 49, "Expect-CT") \
    X(expires, 50, "Expires") \
    X(forwarded, 51, "Forwarded") \
    X(from, 52, "From") \
    X(host, 53, "Host") \
    X(http2_settings, 54, "HTTP2-Settings") \
    X(if_match, 55, "If-Match") \
    X(if_modified_since, 56, "If-Modified-Since") \
    X(if_none_match, 57, "If-None-Match") \
    X(if_range, 58, "If-Range") \
    X(if_unmodified_since, 59, "If-Unmodified-Since") \
    X(keep_alive, 60, "Keep-Alive") \
    X(last_modified, 61, "Last-Modified") \
    X(link, 62, "Link") \
    X(location, 63, "Location") \
    X(max_forwards, 64, "Max-Forwards") \
    X(origin, 65, "Origin") \
    X(origin_agent_cluster, 66, "Origin-Agent-Cluster") \
    X(pragma, 67, "Pragma") \
    X(prefer, 68, "Prefer") \
    X(preference_applied, 69, "Preference-Applied") \
    X(priority, 70, "Priority") \
    X(proxy_authenticate, 71, "Proxy-Authenticate") \
    X(proxy_authorization, 72, "Proxy-Authorization") \
    X(proxy_connection, 73, "Proxy-Connection") \
    X(range, 74, "Range") \
    X(referer, 75, "Referer") \
    X(referrer_policy, 76, "Referrer-Policy") \
    X(refresh, 77, "Refresh") \
    X(report_to, 78, "Report-To") \
    X(reporting_endpoints, 79, "Reporting-Endpoints") \
    X(repr_digest, 80, "Repr-Digest") \
    X(retry_after, 81, "Retry-After") \
    X(sec_ch_ua_full_version, 82, "Sec-CH-UA-Full-Version") \
    X(sec_fetch_dest, 83, "Sec-Fetch-Dest") \
    X(sec_fetch_mode, 84, "Sec-Fetch-Mode") \
    X(sec_fetch_site, 85, "Sec-Fetch-Site") \
    X(sec_fetch_user, 86, "Sec-Fetch-User") \
    X(sec_purpose, 87, "Sec-Purpose") \
    X(sec_websocket_accept, 88, "Sec-WebSocket-Accept") \
    X(sec_websocket_extensions, 89, "Sec-WebSocket-Extensions") \
    X(sec_websocket_key, 90, "Sec-WebSocket-Key") \
    X(sec_websocket_protocol, 91, "Sec-WebSocket-Protocol") \
    X(sec_websocket_version, 92, "Sec-WebSocket-Version") \
    X(server, 93, "Server") \
    X(server_timing, 94, "Server-Timing") \
    X(service_worker, 95, "Service-Worker") \
    X(service_worker_allowed, 96, "Service-Worker-Allowed") \
    X(service_worker_navigation_preload, 97, "Service-Worker-Navigation-Preload") \
    X(set_cookie, 98, "Set-Cookie") \
    X(set_login, 99, "Set-Login") \
    X(signature, 100, "Signature") \
    X(signature_input, 101, "Signature-Input") \
    X(sourcemap, 102, "SourceMap") \
    X(strict_transport_security, 103, "Strict-Transport-Security") \
    X(te, 104, "TE") \
    X(timing_allow_origin, 105, "Timing-Allow-Origin") \
    X(tk, 106, "Tk") \
    X(trailer, 107, "Trailer") \
    X(transfer_encoding, 108, "Transfer-Encoding") \
    X(upgrade, 109, "Upgrade") \
    X(upgrade_insecure_requests, 110, "Upgrade-Insecure-Requests") \
    X(user_agent, 111, "User-Agent") \
    X(vary, 112, "Vary") \
    X(via, 113, "Via") \
    X(viewport_width, 114, "Viewport-Width") \
    X(want_content_digest, 115, "Want-Content-Digest") \
    X(want_repr_digest, 116, "Want-Repr-Digest") \
    X(warning, 117, "Warning") \
    X(width, 118, "Width") \
    X(www_authenticate, 119, "WWW-Authenticate") \
    X(x_content_type_options, 120, "X-Content-Type-Options") \
    X(x_dns_prefetch_control, 121, "X-DNS-Prefetch-Control") \
    X(x_forwarded_for, 122, "X-Forwarded-For") \
    X(x_forwarded_host, 123, "X-Forwarded-Host") \
    X(x_forwarded_proto, 124, "X-Forwarded-Proto") \
    X(x_frame_options, 125, "X-Frame-Options") \
    X(x_permitted_cross_domain_policies, 126, "X-Permitted-Cross-Domain-Policies") \
    X(x_powered_by, 127, "X-Powered-By") \
    X(x_robots_tag, 128, "X-Robots-Tag") \
    X(x_xss_protection, 129, "X-XSS-Protection")
    // clang-format on

    namespace http
    {
        /// \brief HTTP 方法（GET/POST/...）。
        enum class method : unsigned
        {
#define HTTPLIB_ENUM_VALUE(N, V, S) N = V,
            HTTPLIB_METHOD_TABLE(HTTPLIB_ENUM_VALUE)
#undef HTTPLIB_ENUM_VALUE
        };

        /// \brief HTTP 状态码。未知 / 非标准码用 \c static_cast<status>(数字) 构造。
        enum class status : unsigned
        {
#define HTTPLIB_ENUM_VALUE(N, V, S) N = V,
            HTTPLIB_STATUS_TABLE(HTTPLIB_ENUM_VALUE)
#undef HTTPLIB_ENUM_VALUE
        };

        /// \brief HTTP 头字段名。非标准头用 \c std::string_view 重载，不走本枚举。
        enum class field : unsigned short
        {
#define HTTPLIB_ENUM_VALUE(N, V, S) N = V,
            HTTPLIB_FIELD_TABLE(HTTPLIB_ENUM_VALUE)
#undef HTTPLIB_ENUM_VALUE
        };

        /// \brief 解析方法名字符串（按线上大写写法精确匹配，如 \c "GET" 、 \c "DELETE" ）。
        /// \param s 待解析的方法名字符串。
        /// \return 对应的 \ref method ；认不出的 token 返回 \c http::method::unknown 。
        HTTPLIB_API method method_from_name(std::string_view s) noexcept;

        /// \brief 方法码 -> 线上方法名（\ref HTTPLIB_METHOD_TABLE 的字面值）。
        /// \param m 方法码。
        /// \return 方法名字符串；未知方法返回空串。
        HTTPLIB_API std::string_view method_name(method m) noexcept;

        /// \brief 解析头字段名字符串（ASCII 大小写不敏感，如 \c "content-type" 或 \c "Content-Type" ）。
        /// \param name 待解析的字段名。
        /// \return 对应的 \ref field ；认不出的名字返回 \c http::field::unknown 。
        HTTPLIB_API field field_from_name(std::string_view name) noexcept;

        /// \brief 字段码 -> 线上字段名（\ref HTTPLIB_FIELD_TABLE 的字面值）。
        /// \param v 字段码。
        /// \return 字段名字符串；未知字段返回空串。
        HTTPLIB_API std::string_view field_name(field v) noexcept;

        /// \brief 状态码 -> 标准原因短语。
        /// \param s 状态码。
        /// \return 标准原因短语（如 \c http::status::not_found -> \c "Not Found" ）；
        ///         未知码返回 \c "<unknown-status>" 。
        HTTPLIB_API std::string_view status_reason(status s) noexcept;
    } // namespace http

} // namespace httplib
