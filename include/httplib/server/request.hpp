#pragma once
#include "httplib/export.hpp"
#include "httplib/forward.hpp"
#include "httplib/http/body.hpp"
#include "httplib/http/form_data.hpp"
#include "httplib/http/headers.hpp"
#include "httplib/json/conversion.hpp"
#include "httplib/query/conversion.hpp"
#include "httplib/query/params.hpp"
#include "httplib/server/fwd.hpp"
#include "httplib/server/request_data.hpp"
#include "httplib/util/misc.hpp"
#include "httplib/util/throw.hpp"
#include <any>
#include <boost/asio/awaitable.hpp>
#include <boost/asio/buffer.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/json/value.hpp>
#include <boost/system/error_code.hpp>
#include <boost/system/result.hpp>
#include <boost/system/system_error.hpp>
#include <charconv>
#include <cstddef>
#include <memory>
#include <optional>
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
    /// 同一 `session::buffer_` / parser；跨窗口读取会与下一请求竞争缓冲。
    /// \par 线程安全
    /// 非线程安全；只能在处理该请求的连接所属核执行器上访问。socket I/O 直接在该
    /// 执行器上执行，不代做跨线程投递，也不保护 headers / 私有 HTTP message 等对象状态。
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
        httplib::http::method method() const;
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
        std::string_view operator[](httplib::http::field name) const;
        std::string_view operator[](std::string_view name) const;
        std::string_view at(httplib::http::field name) const;
        std::string_view at(std::string_view name) const;
        /// @}

        /// \brief 是否存在指定请求头。
        bool has(httplib::http::field name) const;
        bool has(std::string_view name) const;
        /// \brief 该请求头出现的次数（1 = 无重复头）。
        std::size_t count(httplib::http::field name) const;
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
        httplib::query::params const& query_params() const;

        /// \brief 零拷贝读取第一个匹配的 query 参数值。
        /// \param key 键（按原始未编码文本比较）。
        /// \return 找到时返回值视图；未找到返回 \c std::nullopt 。
        /// \note 视图指向 \ref target 内部存储，在 request 存活期间有效；若查询串含
        ///       \c % 转义、\c + 或畸形片段，退回到 \ref query_params 的完整解码语义。
        std::optional<std::string_view> query_param(std::string_view key) const;

        /// \brief 客户端 IP（依 \c trusted_proxies 决定是否采信 X-Forwarded-For）。
        net::ip::address get_client_ip() const;
        /// \brief 本地 socket 地址（accept 侧），未启用 TLS 不影响。
        tcp::endpoint const& local_endpoint() const;
        /// \brief 对端 socket 地址，即 TCP 层地址；被代理时仍是代理地址，
        ///        判断真实客户端请用 \ref get_client_ip。
        tcp::endpoint const& remote_endpoint() const;
        /// \brief 本请求是否经 TLS 传输。
        bool is_ssl() const;

        /// \brief 请求级类型化数据槽；只能在连接所属核执行器上访问，内部不加锁。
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
        httplib::query::params const& as_form_urlencoded() const;
        /// @}

        /// \name DTO 反射
        /// 把查询串 / 表单体 / JSON 直接读成 DTO：键名与字段名遵循 \ref HTTPLIB_DTO_ALIAS
        /// 别名（query 侧用 \c httplib::dto::query 作用域，JSON 侧用 \c httplib::dto::json），
        /// 成员参与标志遵循 \ref HTTPLIB_DTO_COLUMN，类型须先用 \ref HTTPLIB_DTO 登记。
        /// 转换失败时：无 \c try_ 的重载抛 \c boost::system::system_error，\c try_ 重载返回
        /// \c boost::system::result<T>；读取已物化 body 自身失败（未读取 / 类型不符）仍按
        /// \c as_* 约定抛 \ref body_error。
        /// @{
        /// \brief 把 URL 查询参数读成 DTO（\ref httplib::query::from）。
        template <typename T>
        T
        query_as() const
        {
            return httplib::query::from<T>(query_params());
        }
        template <typename T>
        boost::system::result<T>
        try_query_as() const
        {
            return httplib::query::try_from<T>(query_params());
        }

        /// \brief 把已物化的 \c application/x-www-form-urlencoded 表单体读成 DTO。
        template <typename T>
        T
        as_form_urlencoded() const
        {
            return httplib::query::from<T>(as_form_urlencoded());
        }
        template <typename T>
        boost::system::result<T>
        try_as_form_urlencoded() const
        {
            return httplib::query::try_from<T>(as_form_urlencoded());
        }

        /// \brief 把已物化的 JSON 请求体读成 DTO（\ref httplib::json::value_to）。
        template <typename T>
        T
        as_json() const
        {
            return httplib::json::value_to<T>(as_json());
        }
        template <typename T>
        boost::system::result<T>
        try_as_json() const
        {
            return httplib::json::try_value_to<T>(as_json());
        }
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
            util::throw_if_error(ec);
            co_return body;
        }
        net::awaitable<std::string> read_string(boost::system::error_code& ec);

        net::awaitable<boost::json::value>
        read_json()
        {
            boost::system::error_code ec;
            auto body = co_await read_json(ec);
            util::throw_if_error(ec);
            co_return body;
        }
        net::awaitable<boost::json::value> read_json(boost::system::error_code& ec);

        /// \name 惰性 body 的 DTO 反射
        /// 读取剩余 body 后直接转换成 DTO；失败时带 \p ec 的重载写入错误码
        /// （body 错误或转换错误）并返回默认构造的 \c T，无 \p ec 重载抛 \c system_error。
        /// @{
        template <typename T>
        net::awaitable<T>
        read_json()
        {
            boost::system::error_code ec;
            auto body = co_await read_json<T>(ec);
            util::throw_if_error(ec);
            co_return body;
        }
        template <typename T>
        net::awaitable<T>
        read_json(boost::system::error_code& ec)
        {
            auto body = co_await this->read_json(ec);
            if (ec)
            {
                co_return T {};
            }
            auto converted = httplib::json::try_value_to<T>(std::move(body));
            if (!converted)
            {
                ec = converted.error();
                co_return T {};
            }
            ec.clear();
            co_return *std::move(converted);
        }
        /// @}

        net::awaitable<httplib::form_data>
        read_form_data()
        {
            boost::system::error_code ec;
            auto body = co_await read_form_data(ec);
            util::throw_if_error(ec);
            co_return body;
        }
        net::awaitable<httplib::form_data> read_form_data(boost::system::error_code& ec);

        net::awaitable<httplib::query::params>
        read_form_urlencoded()
        {
            boost::system::error_code ec;
            auto body = co_await read_form_urlencoded(ec);
            util::throw_if_error(ec);
            co_return body;
        }
        net::awaitable<httplib::query::params> read_form_urlencoded(boost::system::error_code& ec);

        template <typename T>
        net::awaitable<T>
        read_form_urlencoded()
        {
            boost::system::error_code ec;
            auto body = co_await read_form_urlencoded<T>(ec);
            util::throw_if_error(ec);
            co_return body;
        }
        template <typename T>
        net::awaitable<T>
        read_form_urlencoded(boost::system::error_code& ec)
        {
            auto body = co_await this->read_form_urlencoded(ec);
            if (ec)
            {
                co_return T {};
            }
            auto converted = httplib::query::try_from<T>(body);
            if (!converted)
            {
                ec = converted.error();
                co_return T {};
            }
            ec.clear();
            co_return *std::move(converted);
        }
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
            util::throw_if_error(ec);
        }
        net::awaitable<void> read_body(boost::system::error_code& ec);

        /// \name 流式读取 body（增量）
        /// 每次读取一小段请求体到 \p buffer，返回本次读到的字节数；返回 0 表示 body 已读完。
        /// body 声明了 \c Content-Encoding 时在读取过程中解压，调用方拿到的始终是明文。
        /// 适合大文件或边读边处理的场景；只需要整体内容时用 \ref read_body / \ref read_string。
        ///
        /// 带 \p ec 的重载失败时置 \p ec 而不抛异常；无 ec 重载失败抛 \c boost::system::system_error。
        ///
        /// \note 一旦开始流式读取，body 就交给调用方消费，不能再走 as_* / read_string 等
        ///       物化接口（返回 \ref body_error::already_streamed）。读取量由调用方缓冲决定，
        ///       每次只返回当前能拿到的字节数，不保证填满 \p buffer。
        /// @{
        net::awaitable<std::size_t> read_some_body(net::mutable_buffer const& buffer, boost::system::error_code& ec);
        net::awaitable<std::size_t>
        read_some_body(net::mutable_buffer const& buffer)
        {
            boost::system::error_code ec;
            auto bytes = co_await read_some_body(buffer, ec);
            util::throw_if_error(ec);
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
