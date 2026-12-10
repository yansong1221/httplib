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
#include <boost/system/system_error.hpp>
#include <charconv>
#include <cstddef>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>

namespace httplib::server
{

    /// \brief 单个 HTTP 请求。
    /// \par 使用窗口
    /// request（包括 headers 借用视图、query_params、decoded_segments，以及 lazy body
    /// 读取接口 / stream_reader）必须在处理该请求的 handler 协程返回前用完，不得移入
    /// detached / 延迟协程带出 handler。handler 返回后连接会继续解析下一请求，二者共享
    /// 同一 `http_task::buffer_` / parser；跨窗口读取会与下一请求竞争缓冲。
    /// \par 线程安全
    /// 非线程安全；只能在处理该请求的连接 strand 上访问。socket I/O 内部会投递到该
    /// strand，但这只串行化 I/O，不保护 headers / Beast message 等对象状态。
    class HTTPLIB_API request
    {
      public:
        class impl;

        request(std::unique_ptr<impl>&& _impl);

        request& operator=(request&& other) noexcept;
        request(request&& other) noexcept;

        ~request();

      public:
        /// \brief 已识别的请求方法枚举；自定义方法退化为 \c unknown，用 method_string() 取原文。
        httplib::method method() const;
        /// \brief 请求方法原文（保留大小写与自定义方法）。
        std::string_view method_string() const;
        /// \brief 请求行 target 原文（含 \c '?' 与 query），保留百分号编码。
        std::string_view target() const;

        /// \brief 全部请求头。非 const 重载返回可写借用视图（写入直接落到本请求）；
        ///        const 重载返回 \ref httplib::headers_view 只读视图。
        /// \note 遍历用 fields()，按名字查用 operator[]/at/count/values。
        httplib::headers base();
        httplib::headers_view base() const;

        /// \name 请求头取值（多值头取第一个）
        /// \c operator[] 不存在时返回空视图；\c at 不存在时抛 \c std::out_of_range。
        /// @{
        std::string_view operator[](httplib::field name) const;
        std::string_view operator[](std::string_view name) const;
        std::string_view at(httplib::field name) const;
        std::string_view at(std::string_view name) const;
        /// @}

        /// \brief 是否存在指定请求头。
        bool has(httplib::field name) const;
        bool has(std::string_view name) const;
        /// \brief 该请求头出现的次数（1 = 无重复头）。
        std::size_t count(httplib::field name) const;
        std::size_t count(std::string_view name) const;

        /// \brief 请求路径（target 中 '?' 之前的部分），<b>原样返回</b>：保留百分号编码，
        /// 不做路径归一化。路由匹配按 '/' 分段后逐段解码，因此段内的 "%2F" 是段内容，
        /// 不是分隔符。
        std::string_view path() const;

        /// \brief 对 \ref path 做完整百分号解码后的新字符串。因为 "%2F" 也会变成 '/'，
        /// 该字符串无法区分「段内斜杠」与「段分隔符」，只适合日志、展示和兼容旧代码；
        /// 需要精确的段边界时用 \ref decoded_segments。该接口按需分配，不参与路由。
        std::string decoded_path() const;

        /// \brief 原始 path 按字面 '/' 分段后逐段百分号解码的结果。段边界不会因为 "%2F"
        /// 丢失；尾随 '/' 会产生一个空段。解码后的段仍可能包含 '/'、'\\' 或 NUL，
        /// 用作文件路径或下游 URL 前必须自行校验。视图在 request 存活期间有效。
        std::span<std::string const> decoded_segments() const;

        /// \brief URL query 参数（已解码），与 body 的 \ref as_form_urlencoded 不同。
        httplib::query_params const& query_params() const;

        /// \brief 客户端 IP（依 \c trusted_proxies 决定是否采信 X-Forwarded-For）。
        net::ip::address get_client_ip() const;
        /// \brief 本地 socket 地址（accept 侧），未启用 TLS 不影响。
        tcp::endpoint const& local_endpoint() const;
        /// \brief 对端 socket 地址，即 TCP 层地址；被代理时仍是代理地址，
        ///        判断真实客户端请用 \ref get_client_ip。
        tcp::endpoint const& remote_endpoint() const;
        /// \brief 本请求是否经 TLS 传输。
        bool is_ssl() const;

        /// \brief 请求级类型化数据槽；只能在会话 strand 上访问，内部不加锁。
        request_data& data();
        request_data const& data() const;

        /// \name 已物化请求体访问器（引用，不拷贝）
        /// body 为显式空（无 body 的 GET 等）时返回静态空值。
        /// \throws boost::system::system_error 错误码为 \ref body_error（not_read / type_mismatch）。
        /// \note 返回的引用在 request 存活期间有效：非 lazy 路由在 handler 进入前已完成物化，
        ///       \ref read_body 幂等（已物化直接成功、不覆盖），同一 request 上多次 read_body()
        ///       不会使引用失效。例外是 \ref read_string / \ref read_json / \ref read_form_data /
        ///       \ref read_form_urlencoded —— 这些接口把 body 移出、request 不再持有，
        ///       调用后不得再使用之前 as_*() 取得的引用。
        /// @{
        std::string const& as_string() const;
        boost::json::value const& as_json() const;
        httplib::form_data const& as_form_data() const;
        httplib::query_params const& as_form_urlencoded() const;
        /// @}

        /// \brief 已物化的 body 类型（\ref body_type）；未读取为 \c none，无 body 为 \c empty。
        body_type type() const;

        /// \name 未读完 body（lazy）：异步读取
        /// 读取剩余 body 并按指定类型物化后移动返回（不拷贝，request 不再持有该 body）；
        /// 失败时把错误码写入 \p ec 并返回默认构造值，不抛异常。
        /// \throws boost::system::system_error 无 ec 重载失败时抛出，错误码为 \ref body_error。
        /// @{
        net::awaitable<std::string>
        read_string()
        {
            boost::system::error_code ec;
            auto body = co_await read_string(ec);
            if (ec)
            {
                throw boost::system::system_error(ec);
            }
            co_return body;
        }
        net::awaitable<std::string> read_string(boost::system::error_code& ec);

        net::awaitable<boost::json::value>
        read_json()
        {
            boost::system::error_code ec;
            auto body = co_await read_json(ec);
            if (ec)
            {
                throw boost::system::system_error(ec);
            }
            co_return body;
        }
        net::awaitable<boost::json::value> read_json(boost::system::error_code& ec);

        net::awaitable<httplib::form_data>
        read_form_data()
        {
            boost::system::error_code ec;
            auto body = co_await read_form_data(ec);
            if (ec)
            {
                throw boost::system::system_error(ec);
            }
            co_return body;
        }
        net::awaitable<httplib::form_data> read_form_data(boost::system::error_code& ec);

        net::awaitable<httplib::query_params>
        read_form_urlencoded()
        {
            boost::system::error_code ec;
            auto body = co_await read_form_urlencoded(ec);
            if (ec)
            {
                throw boost::system::system_error(ec);
            }
            co_return body;
        }
        net::awaitable<httplib::query_params> read_form_urlencoded(boost::system::error_code& ec);
        /// @}

        /// \brief 读取剩余 body 并物化到本请求（按 content-type 自动派发 body 类型，用 as_* 取引用）。
        /// \note 幂等：已物化时直接返回成功，不覆盖现有 body。
        /// 带 \p ec 的重载失败时把错误码写入 \p ec，不抛异常；无 ec 重载失败抛
        /// boost::system::system_error，错误码为 \ref body_error。
        net::awaitable<void>
        read_body()
        {
            boost::system::error_code ec;
            co_await read_body(ec);
            if (ec)
            {
                throw boost::system::system_error(ec);
            }
        }
        net::awaitable<void> read_body(boost::system::error_code& ec);

        /// \name 低层流式读（原始字节，未解压）
        /// 带 \p ec 的重载失败时置 \p ec，不抛异常；无 ec 重载失败抛 \c boost::system::system_error。
        /// @{
        net::awaitable<std::size_t> read_some_raw(net::mutable_buffer const& buffer, boost::system::error_code& ec);
        net::awaitable<std::size_t>
        read_some_raw(net::mutable_buffer const& buffer)
        {
            boost::system::error_code ec;
            auto bytes = co_await read_some_raw(buffer, ec);
            if (ec)
            {
                throw boost::system::system_error(ec);
            }
            co_return bytes;
        }
        /// @}

        /// \name 低层流式读（解压后字节，content-encoding 已解码）
        /// \copydetails read_some_raw
        /// @{
        net::awaitable<std::size_t> read_some_decoded(net::mutable_buffer const& buffer, boost::system::error_code& ec);
        net::awaitable<std::size_t>
        read_some_decoded(net::mutable_buffer const& buffer)
        {
            boost::system::error_code ec;
            auto bytes = co_await read_some_decoded(buffer, ec);
            if (ec)
            {
                throw boost::system::system_error(ec);
            }
            co_return bytes;
        }
        /// @}

        /// \brief body 是否已读到底（已物化、已读尽或本就无 body）。
        bool is_body_done() const;

        /// \brief 取路径参数并转换为 \p T（默认 \c std::string_view）。
        /// \tparam T 目标类型：\c std::string_view / \c std::string / 算术类型。
        /// \note 参数已逐段百分号解码，注意 "%2F" 会变成 '/'、"%00" 会变成 NUL；
        ///       把参数当文件名、路径或下游 URL 使用前必须自行校验，不能直接拼接。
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
        friend impl& get_impl(request& self);
        friend impl const& get_impl(request const& self);
        std::unique_ptr<impl> impl_;
    };

} // namespace httplib::server
