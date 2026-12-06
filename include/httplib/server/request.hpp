#pragma once
#include "httplib/body_error.hpp"
#include "httplib/body_type.hpp"
#include "httplib/config.hpp"
#include "httplib/form_data.hpp"
#include "httplib/headers.hpp"
#include "httplib/query_params.hpp"
#include "httplib/server/request_data.hpp"
#include "httplib/server/server_fwd.hpp"
#include "httplib/util/misc.hpp"
#include <any>
#include <boost/asio/awaitable.hpp>
#include <boost/asio/buffer.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/json/value.hpp>
#include <boost/system/error_code.hpp>
#include <charconv>
#include <cstddef>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>

namespace httplib::server
{

    class HTTPLIB_API request
    {
      public:
        class impl;

        request(std::unique_ptr<impl>&& _impl);

        request& operator=(request&& other) noexcept;
        request(request&& other) noexcept;

        ~request();

      public:
        httplib::method method() const;
        std::string_view method_string() const;
        std::string_view target() const;

        /// 全部请求头。返回的是「借用」视图：写入直接落到本请求上，拷贝它仍指向同一集合。
        /// 遍历用 all()，按名字查用 operator[]/at/count/values。
        httplib::headers base();
        httplib::headers base() const;

        std::string_view operator[](httplib::field name) const;
        std::string_view operator[](std::string_view name) const;
        std::string_view at(httplib::field name) const;
        std::string_view at(std::string_view name) const;

        bool has(httplib::field name) const;
        bool has(std::string_view name) const;
        /// 该请求头出现的次数（1 = 无重复头）。
        std::size_t count(httplib::field name) const;
        std::size_t count(std::string_view name) const;

        /// 请求路径（target 中 '?' 之前的部分），<b>原样返回</b>：保留百分号编码，
        /// 不做路径归一化。路由匹配按 '/' 分段后逐段解码，因此段内的 "%2F" 是段内容，
        /// 不是分隔符。
        std::string_view path() const;

        /// 对 path() 做完整百分号解码后的新字符串。因为 "%2F" 也会变成 '/'，该字符串
        /// 无法区分「段内斜杠」与「段分隔符」，只适合日志、展示和兼容旧代码；
        /// 需要精确的段边界时用 decoded_segments()。该接口按需分配，不参与路由。
        std::string decoded_path() const;

        /// 原始 path 按字面 '/' 分段后逐段百分号解码的结果。段边界不会因为 "%2F"
        /// 丢失；尾随 '/' 会产生一个空段。解码后的段仍可能包含 '/'、'\\' 或 NUL，
        /// 用作文件路径或下游 URL 前必须自行校验。视图在 request 存活期间有效。
        std::span<std::string const> decoded_segments() const;

        httplib::query_params const& query_params() const;

        net::ip::address get_client_ip() const;
        tcp::endpoint const& local_endpoint() const;
        tcp::endpoint const& remote_endpoint() const;
        /// Whether the client connection arrived over TLS (HTTPS).
        bool is_ssl() const;

        request_data& data();
        request_data const& data() const;

        // 按内容类型取请求体（引用，不拷贝）；body 为显式空（无 body 的 GET 等）时返回空值。
        // 失败抛 boost::system::system_error，错误码为 body_error。
        std::string const& as_string() const;
        boost::json::value const& as_json() const;
        httplib::form_data const& as_form_data() const;
        /// `application/x-www-form-urlencoded` body；与 URL query 的 `query_params()` 不同。
        httplib::query_params const& as_form_urlencoded() const;

        body_type type() const;

        // ---- 未读完 body（lazy）：异步读取 ----
        // 读取剩余 body 并按指定类型物化后移动返回（不拷贝，request 不再持有该 body）；
        // 失败抛 boost::system::system_error，错误码为 body_error。
        net::awaitable<std::string> read_string();
        net::awaitable<boost::json::value> read_json();
        net::awaitable<httplib::form_data> read_form_data();
        net::awaitable<httplib::query_params> read_form_urlencoded();

        // 读取剩余 body 并物化到本请求（按 content-type 自动派发 body 类型，用 as_* 取引用）
        net::awaitable<boost::system::error_code> read_body();

        // 低层流式读：返回未解压的（原始）body 字节
        net::awaitable<std::size_t> read_some_raw(net::mutable_buffer const& buffer, boost::system::error_code& ec);
        net::awaitable<std::size_t> read_some_raw(net::mutable_buffer const& buffer);

        // 低层流式读：返回解压后的（content-encoding 已解码）body 字节
        net::awaitable<std::size_t> read_some_decoded(net::mutable_buffer const& buffer, boost::system::error_code& ec);
        net::awaitable<std::size_t> read_some_decoded(net::mutable_buffer const& buffer);

        bool is_body_done() const;

        /// 路径参数已经逐段百分号解码。注意 "%2F" 会变成 '/'、"%00" 会变成 NUL；
        /// 把参数当文件名、路径或下游 URL 使用前必须自行校验，不能直接拼接。
        template <typename T = std::string_view>
            requires std::integral<T> || std::floating_point<T> || std::same_as<T, std::string>
                     || std::same_as<T, std::string_view>
        T
        path_param(std::string const& key) const
        {
            auto sv = this->path_param_raw(key);
            if constexpr (std::same_as<T, std::string_view>)
            {
                return sv;
            }
            else if constexpr (std::same_as<T, std::string>)
            {
                return std::string(sv);
            }
            else
            {
                return util::from_chars_strict<T>(sv);
            }
        }

      private:
        std::string_view path_param_raw(std::string const& key) const;

      private:
        friend impl&
        get_impl(request& self)
        {
            return *self.impl_;
        }
        friend impl const&
        get_impl(request const& self)
        {
            return *self.impl_;
        }
        std::unique_ptr<impl> impl_;
    };

} // namespace httplib::server