#pragma once
#include "httplib/body_type.hpp"
#include "httplib/client/stream_reader.hpp"
#include "httplib/config.hpp"
#include "httplib/form_data.hpp"
#include "httplib/headers.hpp"
#include "httplib/query_params.hpp"
#include <boost/asio/awaitable.hpp>
#include <boost/asio/buffer.hpp>
#include <boost/json/value.hpp>
#include <boost/system/result.hpp>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace httplib::client
{

    class HTTPLIB_API response
    {
      public:
        response();
        response(response&&) noexcept;
        response& operator=(response&&) noexcept;
        ~response();

        /// \brief 是否绑定到真实响应。
        ///
        /// 默认构造或已移出的对象返回 @c false；此时所有成员仍有定义行为：
        /// 查询类返回空值（@c status::unknown / 空头集合 / @c body_type::none），
        /// 读取类返回 @c error::not_initialized，@c as_* 与流式 reader 工厂抛
        /// @c boost::system::system_error。
        bool
        valid() const noexcept
        {
            return impl_ != nullptr;
        }

        httplib::status result() const;
        unsigned result_int() const;
        std::string_view operator[](httplib::field name) const;
        std::string_view operator[](std::string_view name) const;
        std::string_view at(httplib::field name) const;
        std::string_view at(std::string_view name) const;
        bool has(httplib::field name) const;
        bool has(std::string_view name) const;
        /// 该响应头出现的次数（1 = 无重复头）。
        std::size_t count(httplib::field name) const;
        std::size_t count(std::string_view name) const;
        /// 全部响应头。非 const 重载返回可写借用视图；const 重载返回只读视图。
        httplib::headers_view headers() const;
        httplib::headers headers();
        httplib::headers_view base() const;
        httplib::headers base();

        /// Content-Length（由 beast 解析所得），无该字段或非法时为空。
        std::optional<std::uint64_t> content_length() const;

        // ---- 已读完 body（eager）：同步转换 ----
        // 按内容类型取响应体（引用，不拷贝）；body 为显式空（HEAD / 204 等）时返回空值，
        // body 非该类型或尚未读取时抛 std::bad_variant_access
        std::string const& as_string() const;
        boost::json::value const& as_json() const;
        httplib::form_data const& as_form_data() const;
        /// `application/x-www-form-urlencoded` body。
        httplib::query_params const& as_form_urlencoded() const;

        /// 已物化 body 的类型（未读取时为 body_type::none）。
        body_type type() const;

        // ---- 未读完 body（lazy）：异步读取 ----
        net::awaitable<boost::system::result<std::string>> read_string();
        net::awaitable<boost::system::result<boost::json::value>> read_json();
        net::awaitable<boost::system::result<httplib::form_data>> read_form_data();
        net::awaitable<boost::system::result<httplib::query_params>> read_form_urlencoded();

        // 读取剩余 body 并物化到本响应（eager）
        net::awaitable<boost::system::error_code> read_body();

        /// \brief 逐块读取并丢弃剩余 body，不物化到本响应。
        /// \details 用于 3xx 等不需要 body 的响应，避免把大 body 整体读入内存。
        /// 不进行 content-encoding 解码；成功后可安全复用底层连接，但不能再调用
        /// read_* / as_* / 流式读取接口。
        net::awaitable<boost::system::error_code> drain();

        // 流式读取器（接管本响应的 body）
        std::unique_ptr<sse_reader> create_sse_reader();
        std::unique_ptr<ndjson_reader> create_ndjson_reader();

        // 流式读 body 写入文件（含 content-encoding 解压）
        net::awaitable<boost::system::error_code> read_to_file(fs::path const& save_path);

        // 低层流式读（供需要边读边处理的场景）；返回未解压的（原始）body 字节
        net::awaitable<std::size_t> read_some_raw(net::mutable_buffer const& buffer, boost::system::error_code& ec);
        net::awaitable<std::size_t> read_some_raw(net::mutable_buffer const& buffer);

        // 低层流式读：返回解压后的（content-encoding 已解码）body 字节
        net::awaitable<std::size_t> read_some_decoded(net::mutable_buffer const& buffer, boost::system::error_code& ec);
        net::awaitable<std::size_t> read_some_decoded(net::mutable_buffer const& buffer);

        bool is_body_done() const;

        class impl;

      private:
        response(std::shared_ptr<impl> impl);
        std::shared_ptr<impl> impl_;

        friend impl&
        get_impl(response& self)
        {
            return *self.impl_;
        }
        friend impl const&
        get_impl(response const& self)
        {
            return *self.impl_;
        }
    };

} // namespace httplib::client
