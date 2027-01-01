#pragma once
#include "httplib/export.hpp"
#include "httplib/fs.hpp"
#include "httplib/http/form_data.hpp"
#include "httplib/http/headers.hpp"
#include "httplib/json/conversion.hpp"
#include "httplib/server/fwd.hpp"
#include <cstddef>
#include <memory>
#include <string_view>
#include <vector>

namespace boost::json
{
    class value;
}

namespace httplib::server
{

    /// \brief 单个 HTTP 响应。
    /// \par 使用窗口
    /// response 及其 writer（stream_writer / sse_writer / ndjson_writer）必须在 handler
    /// 协程返回前用完，不得移入 detached / 延迟协程带出 handler。handler 返回后连接进入
    /// 下一请求，response 关联的连接状态会被复用。writer 在 response 销毁后返回
    /// `operation_aborted` 只是兜底，不是跨窗口使用的许可；若需 handler 返回后继续推流，
    /// 需要 session 侧等待流结束的握手，目前不支持。
    /// \par 线程安全
    /// 非线程安全。response 及其 writer（stream_writer / sse_writer / ndjson_writer）
    /// 只能在处理该请求的连接所属核执行器上访问。需要跨线程写入时，调用方必须自行
    /// post/dispatch 回该执行器，不能并发调用。socket I/O 直接在该执行器上执行，
    /// 不代做跨线程投递，也不保护 headers / 私有 HTTP message / serializer 等对象状态。
    class HTTPLIB_API response
    {
      public:
        /// \brief 销毁响应对象。
        ~response();

        response(response const&) = delete;
        response& operator=(response const&) = delete;

        /// \brief 全部响应头。非 const 重载返回可写借用视图（写入直接落到本响应）；
        ///        const 重载返回 \ref httplib::headers_view 只读视图。
        /// 遍历用 \c fields()，按名字查用 \c operator[] / \c at / \c count / \c values。
        httplib::headers base();
        httplib::headers_view base() const;

        /// \brief 按名字查找响应头。
        /// \param name 头名字。
        /// \returns 头值；不存在时返回空视图。
        std::string_view operator[](httplib::http::field name) const;
        std::string_view operator[](std::string_view name) const;

        /// \brief 按名字查找响应头；不存在时抛出异常。
        /// \param name 头名字。
        /// \returns 头值。
        /// \throws std::out_of_range 头不存在时。
        std::string_view at(httplib::http::field name) const;
        std::string_view at(std::string_view name) const;

        /// \brief 设置响应头；同名头会被覆盖为单个值。
        /// \param name 头名字。
        /// \param value 头值。
        void set(httplib::http::field name, std::string_view value);
        void set(std::string_view name, std::string_view value);

        /// \brief 追加一个同名响应头，保留已有值。
        /// \param name 头名字。
        /// \param value 头值。
        void insert(httplib::http::field name, std::string_view value);
        void insert(std::string_view name, std::string_view value);

        /// \brief 是否存在指定响应头。
        /// \param name 头名字。
        /// \returns 存在时返回 \c true。
        bool has(httplib::http::field name) const;
        bool has(std::string_view name) const;

        /// \brief 删除指定响应头（连同全部同名项）。
        /// \param name 头名字。
        void erase(httplib::http::field name);
        void erase(std::string_view name);

        /// \brief 指定响应头出现的次数（1 = 无重复头）。
        /// \param name 头名字。
        std::size_t count(httplib::http::field name) const;
        std::size_t count(std::string_view name) const;

        /// \brief 当前响应状态码。
        httplib::http::status result() const;
        /// \brief 设置状态码；header 已发送后无效。content setter 的 status 参数仍是便捷写法。
        void result(httplib::http::status status);

        /// \brief 当前响应状态码的整数值。
        unsigned result_int() const;

        /// \brief 当前响应是否会在本次请求结束后保持连接（默认继承请求的协商结果）。
        bool keep_alive() const;

        /// \brief 设置本次请求结束后是否保持连接。
        /// \param value \c true 保持连接；\c false 在本次响应写完后关闭连接。
        ///
        /// 框架据此决定是否关闭连接，并同步写入/移除 \c Connection 头：HTTP/1.1 关闭
        /// 连接时写 \c close，HTTP/1.0 保持连接时写 \c keep-alive。
        ///
        /// \note 应在写响应头之前调用；连接是否真的复用还会受请求体是否读完等因素
        /// 影响（框架会强制关闭未读完的请求）。
        void keep_alive(bool value);

        /// \brief 设置为空响应体，并写入 \c Content-Length: 0。
        /// \param status 状态码。
        void set_empty_content(httplib::http::status status);

        /// \brief 设置内置 HTML 错误页作为响应体。
        /// \param status 状态码。
        void set_error_content(httplib::http::status status);

        /// \brief 设置字符串响应体与 \c Content-Type。
        /// \param data 响应体。
        /// \param content_type MIME 类型，例如 \c "text/plain"。
        /// \param status 状态码，默认 \c 200。
        void
        set_string_content(std::string_view data,
                           std::string_view content_type,
                           httplib::http::status status = httplib::http::status::ok)
        {
            set_string_content(std::string(data), content_type, status);
        }
        void set_string_content(std::string&& data,
                                std::string_view content_type,
                                httplib::http::status status = httplib::http::status::ok);

        /// \brief 设置 JSON 响应体，\c Content-Type 为 \c application/json。
        /// \param data JSON 值。
        /// \param status 状态码，默认 \c 200。
        void set_json_content(boost::json::value const& data, httplib::http::status status = httplib::http::status::ok);
        void set_json_content(boost::json::value&& data, httplib::http::status status = httplib::http::status::ok);

        /// \brief 按 \ref httplib::json::value_from 把 DTO 序列化为 JSON 响应体。
        /// \details 字段名遵循 \ref HTTPLIB_DTO_ALIAS 别名，\c httplib::json::skip_write
        ///          成员写出时省略，类型须先用 \ref HTTPLIB_DTO 登记。
        ///          只对可映射类型启用，不会抢占 \c boost::json::value 或标量的既有重载。
        template <typename T>
            requires httplib::json::detail::is_mappable_v<T>
        void
        set_json_content(T const& data, httplib::http::status status = httplib::http::status::ok)
        {
            set_json_content(httplib::json::value_from(data), status);
        }

        /// \brief 声明响应体已按 \c Content-Encoding 编码完成。
        /// \details 默认情况下框架把 \c Content-Encoding 当作压缩指令，写 body 时调用
        ///          压缩器；置为 \c true 后 body 原样发送、不再压缩，同时不改写响应头。
        ///          适用于已保存或已压缩好的字节（例如预压缩静态文件）。
        void set_preencoded(bool value);

        /// \brief 以文件内容作为响应体，自动处理 \c Range、\c ETag 与 \c Last-Modified。
        /// \param path 文件路径。
        /// \param req_header 用于条件请求与 Range 的请求头，通常传 \c req.base()。
        void set_file_content(fs::path const& path, httplib::headers const& req_header = {});

        /// \brief 设置 multipart/form-data 响应体。
        /// \param data 表单字段；\c file_path 指向的文件不会被删除。
        void set_form_data_content(std::vector<httplib::form_data::field>&& data);

        /// \brief 设置重定向响应：写入 \c Location 头并清空响应体。
        /// \param url 目标 URL。
        /// \param status 状态码，默认 \c 301。
        void set_redirect(std::string_view url,
                          httplib::http::status status = httplib::http::status::moved_permanently);

        /// \brief 创建 SSE 写端，用于 \c text/event-stream 流式推送。
        /// \returns 独占所有权的 writer，只能在 response 存活期内使用。
        std::unique_ptr<server::sse_writer> create_sse_writer();

        /// \brief 创建 NDJSON 写端，逐行输出 JSON 对象。
        /// \returns 独占所有权的 writer，只能在 response 存活期内使用。
        std::unique_ptr<server::ndjson_writer> create_ndjson_writer();

        /// \brief 低层流式写响应：write_header 后逐段 write_body（可配合 Content-Encoding 压缩）。
        /// \returns 共享所有权的 writer；只弱持有本 response。
        /// \note writer 只弱持有本 response：response 销毁后（handler 已
        /// 返回、或把 writer 留给后台任务时），writer 上所有写操作返回
        /// \c net::error::operation_aborted。写操作必须在 response 存活期内完成。
        std::shared_ptr<server::stream_writer> create_stream_writer();

        class impl;

      protected:
        response(std::shared_ptr<impl> _impl);

      private:
        friend impl& get_impl(response& self);
        friend impl const& get_impl(response const& self);
        std::shared_ptr<impl> impl_;
    };

} // namespace httplib::server
