#pragma once
#include "httplib/client/stream_reader.hpp"
#include "httplib/export.hpp"
#include "httplib/forward.hpp"
#include "httplib/fs.hpp"
#include "httplib/http/body.hpp"
#include "httplib/http/form_data.hpp"
#include "httplib/http/headers.hpp"
#include "httplib/json/conversion.hpp"
#include "httplib/query/conversion.hpp"
#include "httplib/query/params.hpp"
#include "httplib/util/throw.hpp"
#include <boost/asio/awaitable.hpp>
#include <boost/asio/buffer.hpp>
#include <boost/json/value.hpp>
#include <boost/system/result.hpp>
#include <boost/system/system_error.hpp>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace httplib::client
{

    /// \brief 客户端收到的 HTTP 响应。
    /// \details 由 http_client 返回（见 \ref http_client::body_mode）。eager 模式下 body
    /// 已在返回前读完，可直接用 as_* 同步取；lazy 模式下只有响应头已解析，body 需用
    /// read_* / 流式 reader 消费。
    /// \note response 析构时若 body 仍未读完，会关闭底层连接而不是归还连接池；想保留
    /// 连接就先把 body 读完（或用 \ref drain 读空）。
    /// \par 线程安全
    /// 读取 body 的入口会把 I/O 投递到所属 client 的 strand，但 response 自身状态不做
    /// 重入保护：同一个 response 同一时刻只允许一个读操作。
    class HTTPLIB_API response
    {
      public:
        response();
        response(response&&) noexcept;
        response& operator=(response&&) noexcept;
        ~response();

        /// \brief 是否绑定到真实响应。
        /// \details 默认构造或已移出的对象返回 \c false；此时所有成员仍有定义行为：
        /// 查询类返回空值（\c http::status::unknown / 空头集合 / \c body_type::none），
        /// 读取类的带 ec 重载返回 \c error::not_initialized、抛异常重载抛
        /// \c boost::system::system_error，\c as_* 与流式 reader 工厂同样抛异常。
        bool
        valid() const noexcept
        {
            return impl_ != nullptr;
        }

        /// \brief 已识别的状态码；自定义码退化为 \c http::status::unknown，用 result_int() 取原值。
        httplib::http::status result() const;
        /// \brief 状态码整数值，保留未识别的自定义码。
        unsigned result_int() const;

        /// \name 响应头取值（多值头取第一个）
        /// \c operator[] 不存在时返回空视图；\c at 不存在时抛 \c std::out_of_range。
        /// @{
        std::string_view operator[](httplib::http::field name) const;
        std::string_view operator[](std::string_view name) const;
        std::string_view at(httplib::http::field name) const;
        std::string_view at(std::string_view name) const;
        /// @}

        /// \brief 是否存在指定响应头。
        bool has(httplib::http::field name) const;
        bool has(std::string_view name) const;
        /// \brief 该响应头出现的次数（1 = 无重复头）。
        std::size_t count(httplib::http::field name) const;
        std::size_t count(std::string_view name) const;
        /// \brief 全部响应头。非 const 重载返回可写借用视图；const 重载返回只读视图。
        httplib::headers_view headers() const;
        httplib::headers headers();
        httplib::headers_view base() const;
        httplib::headers base();

        /// \brief \c Content-Length（由 llhttp 响应解析器所得），无该字段或非法时为空。
        std::optional<std::uint64_t> content_length() const;

        /// \name 已读完 body（eager）：同步转换
        /// 按内容类型取响应体（引用，不拷贝）；body 为显式空（HEAD / 204 等）时返回空值，
        /// body 非该类型或尚未读取时抛 \c std::bad_variant_access。
        /// @{
        std::string const& as_string() const;
        boost::json::value const& as_json() const;
        httplib::form_data const& as_form_data() const;
        /// \brief \c application/x-www-form-urlencoded body。
        httplib::query::params const& as_form_urlencoded() const;
        /// @}

        /// \name DTO 反射
        /// 把已物化的 JSON / \c application/x-www-form-urlencoded body 读成 DTO：
        /// 字段名 / 键名遵循 \ref HTTPLIB_DTO_ALIAS 别名，成员参与标志遵循
        /// \ref HTTPLIB_DTO_COLUMN，类型须先用 \ref HTTPLIB_DTO 登记。
        /// 转换失败时：无 \c try_ 的重载抛 \c boost::system::system_error，\c try_ 重载返回
        /// \c boost::system::result<T>；读取已物化 body 自身失败（未读取 / 类型不符）仍按
        /// \c as_* 约定抛 \ref body_error。
        /// @{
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
        /// @}

        /// \brief 已物化 body 的类型（未读取时为 \c body_type::none）。
        body_type type() const;

        /// \name 未读完 body（lazy）：异步读取
        /// 读取剩余 body 并按指定类型物化后移动返回，本响应不再持有该 body（只能读一次）。
        /// 带 \p ec 的重载失败时把错误码写入 \p ec 并返回默认构造值，不抛异常；
        /// 无 ec 重载失败抛 \c boost::system::system_error，错误码为 \ref client::error，
        /// 类型不匹配为 \c error::type_mismatch。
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
        /// 读取剩余 body 后直接转换成 DTO；带 \p ec 的重载失败时写入错误码
        /// （body 错误、\c error::not_initialized 或转换错误）并返回默认构造的 \c T，
        /// 无 \p ec 重载抛 \c system_error。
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

        /// \brief 读取剩余 body 并物化到本响应（eager），之后用 as_* 取引用。
        /// \details 只读一次：body 已物化时直接返回成功，不重复读取。
        /// 带 \p ec 的重载失败时把错误码写入 \p ec，不抛异常；无 ec 重载失败抛
        /// \c boost::system::system_error。
        net::awaitable<void>
        read_body()
        {
            boost::system::error_code ec;
            co_await read_body(ec);
            util::throw_if_error(ec);
        }
        net::awaitable<void> read_body(boost::system::error_code& ec);

        /// \brief 逐块读取并丢弃剩余 body，不物化到本响应。
        /// \details 用于 3xx 等不需要 body 的响应，避免把大 body 整体读入内存。
        /// 不进行 content-encoding 解码；成功后可安全复用底层连接，但不能再调用
        /// read_* / as_* / 流式读取接口。
        /// 带 \p ec 的重载失败时把错误码写入 \p ec，不抛异常；无 ec 重载失败抛
        /// \c boost::system::system_error。
        net::awaitable<void>
        drain()
        {
            boost::system::error_code ec;
            co_await drain(ec);
            util::throw_if_error(ec);
        }
        net::awaitable<void> drain(boost::system::error_code& ec);

        /// \name 流式读取器（接管本响应的 body）
        /// 创建后不得再调用其他读取接口，且 reader 只能在响应存活期内使用。
        /// @{
        std::unique_ptr<sse_reader> create_sse_reader();
        std::unique_ptr<ndjson_reader> create_ndjson_reader();
        /// @}

        /// \brief 流式读 body 写入文件（含 \c Content-Encoding 解压）。
        /// \param save_path 目标文件路径，已存在则截断。
        /// 带 \p ec 的重载失败时把错误码写入 \p ec，不抛异常；无 ec 重载失败抛
        /// \c boost::system::system_error。
        net::awaitable<void>
        read_to_file(fs::path const& save_path)
        {
            boost::system::error_code ec;
            co_await read_to_file(save_path, ec);
            util::throw_if_error(ec);
        }
        net::awaitable<void> read_to_file(fs::path const& save_path, boost::system::error_code& ec);

        /// \name 流式读取 body（增量）
        /// 每次读取一小段响应体到 \p buffer，返回本次读到的字节数；返回 0 表示 body 已读完。
        /// 有 \c Content-Encoding 时在读取过程中解压，调用方拿到的始终是明文。
        /// 与 \ref read_to_file 的区别是不落盘，由调用方决定如何消费；只需要整体内容时用
        /// \ref read_body。eager 模式（body 已读完）下调用直接返回 0。
        ///
        /// 带 \p ec 的重载失败时置 \p ec 而不抛异常；无 ec 重载失败抛 \c boost::system::system_error。
        ///
        /// \note 开始流式读取后 body 由调用方接管，不能再交给 as_* / read_body / 流式 reader；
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

        class impl;

      private:
        response(std::shared_ptr<impl> impl);
        std::shared_ptr<impl> impl_;

        friend impl& get_impl(response& self);
        friend impl const& get_impl(response const& self);
    };

} // namespace httplib::client
