#pragma once
#include "httplib/export.hpp"
#include "httplib/url/scheme.hpp"
#include <boost/system/error_code.hpp>
#include <boost/system/result.hpp>
#include <cstdint>
#include <string>
#include <string_view>

namespace httplib::url
{

    /// 解析后的绝对 URL 组成部分。集中接管 boost::urls::parse_uri，
    /// 供 client/server 各模块复用（缺省端口、TLS 推导、target() 提取）。
    ///
    /// 字符串字段分两类语义：
    /// - 明文：`scheme`、`host`（host 不含 IPv6 方括号）；`port` 为数值。
    /// - 百分号编码：`userinfo`、`path`、`query`、`fragment`；`userinfo` 不含 `'@'`，
    ///   `query` 不含 `'?'`，`fragment` 不含 `'#'`，`path` 保留前导 `'/'`。这样 `to_url()` / `target()`
    ///   可以原样拼回，不会因 `%2F`、`%40` 被解码而改变 URL 结构。
    /// 需要明文时走各自的解码接口（如 `query_params()`、`decoded_segments()`）。
    struct HTTPLIB_API url_info
    {
        std::string scheme;   ///< 明文协议名，如 "http"/"https"/"ws"/"wss"
        std::string userinfo; ///< 编码后的 `user[:password]`，不含 '@'；缺省为空串
        std::string host;     ///< 明文主机名/IP；IPv6 字面量不含方括号
        uint16_t port = 0;    ///< 显式端口；未指定时为 0
        std::string path;     ///< 编码后的 path（含前导 '/'）；缺省为空串，target() 补 "/"
        std::string query;    ///< 编码后的 query（不含 '?'）；缺省为空串
        std::string fragment; ///< 编码后的 fragment（不含 '#'）；缺省为空串

        bool
        has_port() const noexcept
        {
            return port != 0;
        }

        /// https/wss -> tls，其余 -> plain
        bool is_ssl() const noexcept;

        url::scheme
        transport() const noexcept
        {
            return is_ssl() ? url::scheme::tls : url::scheme::plain;
        }

        /// 显式端口；缺省时按 scheme 返回默认端口（plain=80 / tls=443）。
        uint16_t
        effective_port() const noexcept
        {
            return port ? port : default_port(transport());
        }

        /// origin-form：path + "?" + query + ["#" + fragment]。
        /// path 缺省时补 "/"（authority-form 规范化）。
        /// include_fragment=true 时含 fragment（仿 boost::urls::url::target()）；
        /// 置 false 得到请求目标（fragment 不进请求行，RFC 9110）。
        std::string target(bool include_fragment = true) const;

        /// 拼回完整 URL：scheme://[userinfo@]host[:port]path[?query][#fragment]。
        /// port==0（未显式指定）或等于该 scheme 默认端口（80/443）时省略端口；IPv6 字面量自动补方括号。
        std::string to_url() const;
    };

    /// 解析绝对 URL。失败时返回 boost::urls 的解析错误码。
    HTTPLIB_API boost::system::result<url_info> parse_url(std::string_view url);

    /// 以 base_target（绝对 path[?query]）为基准，按 RFC 3986 §5.2 解析（可能相对的）location，
    /// 返回同 authority 的请求目标 path[?query]（不含 fragment）。location 为空时返回 base_target 的
    /// target；无法解析时回退返回 base_target。location 为绝对/scheme-relative 时其 authority 变化
    /// 不在此函数契约内（仅取其 path）。
    HTTPLIB_API std::string resolve(std::string_view base_target, std::string_view location);

    /// 拼装 Host 头 / 连接地址：host[:port]，非默认端口省略端口；IPv6 字面量自动加方括号。
    HTTPLIB_API std::string make_host_value(std::string_view host, uint16_t port, url::scheme s);

    /// 拼装完整 URL：scheme://host[:port]target。url_scheme 非空时覆盖默认协议名。
    HTTPLIB_API std::string make_url_value(std::string_view host,
                                           uint16_t port,
                                           url::scheme s,
                                           std::string_view target = {},
                                           std::string_view url_scheme = {});

    /**
     * \brief RFC 3986 百分号解码；`+` 保持原样。遇到非法 `%` 转义时原样返回输入字符串，
     *        不做部分解码。适用于 path / query 的原始百分号编码值。
     */
    /**
     * \brief RFC 3986 百分号编码；仅 unreserved 字符（`A-Z a-z 0-9 -._~`）原样保留，
     *        空格编码为 `%20`，其余字节使用大写十六进制转义。
     */
    HTTPLIB_API std::string url_decode(std::string_view str);
    HTTPLIB_API std::string url_encode(std::string_view value);

    /**
     * \brief `application/x-www-form-urlencoded` 解码：除百分号解码外，`+` 还原为空格；
     *        非法 `%` 转义时整串原样返回。
     */
    /**
     * \brief `application/x-www-form-urlencoded` 编码：空格编码为 `+`，其余与 `url_encode` 相同。
     */
    HTTPLIB_API std::string form_urldecode(std::string_view str);
    HTTPLIB_API std::string form_urlencode(std::string_view value);

} // namespace httplib::url
