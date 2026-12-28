#pragma once
#include "httplib/export.hpp"
#include "httplib/fs.hpp"
#include "httplib/http/form_data.hpp"
#include "httplib/http/headers.hpp"
#include "httplib/json/conversion.hpp"
#include "httplib/query/conversion.hpp"
#include "httplib/query/params.hpp"
#include <boost/json/value.hpp>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

namespace httplib::client
{

    /// \brief 客户端要发送的 HTTP 请求：方法、target、头与 body 的纯数据描述。
    /// \details 不持有连接、不参与收发；交给 http_client 发送时才落到某条连接上。
    /// target 原样保存，不归一化、不做百分号解码；需要拼接 query 时用带 `httplib::query::params` 的构造。
    class HTTPLIB_API request
    {
      public:
        /// \brief 用已编码好的 target 构造请求。
        /// \param method 请求方法。
        /// \param target 请求行 target 原文，query 需自行拼好并编码。
        /// \param headers 附加请求头。
        request(httplib::http::method method, std::string_view target, httplib::headers const& headers = {});
        /// \brief 用路径 + query 参数构造请求；参数在内部编码后拼成 target。
        /// \param method 请求方法。
        /// \param path 请求路径（不含 query）。
        /// \param params 查询参数。
        /// \param headers 附加请求头。
        request(httplib::http::method method,
                std::string_view path,
                httplib::query::params const& params,
                httplib::headers const& headers = {});
        /// \brief 用路径 + query DTO 构造请求；按 \ref httplib::query::to 编码查询参数。
        template <typename T>
            requires ::httplib::dto::detail::has_described_members_v<T>
        request(httplib::http::method method,
                std::string_view path,
                T const& query,
                httplib::headers const& headers = {})
            : request(method, path, httplib::query::to(query), headers)
        {
        }

        request(request&&) noexcept;
        request& operator=(request&&) noexcept;
        ~request();

        /// \name 方法与 target
        /// target 为报文原文（含 query），不含 scheme/host；发送时由 client 补 Host。
        /// @{
        httplib::http::method method() const;
        void method(httplib::http::method v);
        std::string_view target() const;
        void target(std::string_view t);
        /// @}

        /// \name 请求头取值（多值头取第一个）
        /// \c operator[] 不存在时返回空视图；\c at 不存在时抛 \c std::out_of_range。
        /// @{
        std::string_view operator[](httplib::http::field name) const;
        std::string_view operator[](std::string_view name) const;
        std::string_view at(httplib::http::field name) const;
        std::string_view at(std::string_view name) const;
        /// @}

        /// \name 请求头增删改
        /// \c set 覆盖同名头为单值，\c insert 追加并保留已有值，\c erase 删除全部同名项。
        /// @{
        void set(httplib::http::field name, std::string_view value);
        void set(std::string_view name, std::string_view value);

        void insert(httplib::http::field name, std::string_view value);
        void insert(std::string_view name, std::string_view value);

        void erase(httplib::http::field name);
        void erase(std::string_view name);
        /// @}

        /// \brief 是否存在指定请求头。
        bool has(httplib::http::field name) const;
        bool has(std::string_view name) const;
        /// 该请求头出现的次数（1 = 无重复头）。
        std::size_t count(httplib::http::field name) const;
        std::size_t count(std::string_view name) const;

        /// \brief 用 \p fields 整体替换当前全部请求头。
        void replace(httplib::headers const& fields);

        /// 全部请求头。非 const 重载返回可写借用视图；const 重载返回只读视图。
        httplib::headers base();
        httplib::headers_view base() const;

        /// \brief 设置 \c Content-Length 头；不校验与实际 body 长度是否一致。
        void content_length(std::uint64_t n);
        /// \name 连接复用
        /// 写入/清除 \c Connection 头，默认值为保持连接。
        /// @{
        bool keep_alive() const;
        void keep_alive(bool value);
        /// @}

        // ---- body 设置 ----

        /// \name body 设置
        /// 各重载同时写入对应的 \c Content-Type 与 \c Content-Length；
        /// \ref set_file_body 读取文件全部内容，失败时仅写 \p ec，不抛异常。
        /// @{
        void set_body(std::string_view data, std::string_view content_type);
        void set_body(std::string&& data, std::string_view content_type);
        void set_body(boost::json::value&& data);
        void set_body(httplib::form_data&& data);
        void set_body(httplib::query::params&& data);
        /// \brief 把 DTO 序列化为 JSON 请求体（按 \ref httplib::json::value_from）。
        template <typename T>
            requires httplib::json::detail::is_mappable_v<T>
        void
        set_json_body(T const& data)
        {
            set_body(httplib::json::value_from(data));
        }
        /// \brief 把 DTO 编码为 \c application/x-www-form-urlencoded 请求体（按 \ref httplib::query::to）。
        template <typename T>
            requires ::httplib::dto::detail::has_described_members_v<T>
        void
        set_form_urlencoded_body(T const& data)
        {
            set_body(httplib::query::to(data));
        }
        void set_file_body(fs::path const& path, boost::system::error_code& ec);
        /// @}

        class impl;

      private:
        request(std::shared_ptr<impl> impl);
        std::shared_ptr<impl> impl_;

        friend impl& get_impl(request& self);
        friend impl const& get_impl(request const& self);
    };

} // namespace httplib::client
