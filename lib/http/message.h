#pragma once
#include "http/fields.h"
#include "httplib/http/enums.hpp"
#include <cstddef>
#include <cstdint>
#include <memory_resource>
#include <string>
#include <string_view>
#include <utility>

namespace httplib::detail
{
    /// 私有 buffer_body：body 数据区由调用方按次挂接（与 Beast buffer_body 相同的
    /// data/size 约定，读完后 size 递减为剩余容量）。
    struct buffer_body
    {
        struct value_type
        {
            void* data = nullptr;
            std::size_t size = 0;
            bool more = false;
        };
    };

    /// 请求/响应消息共有的字段、版本与 body 状态。实现见 message.cpp，
    /// 复用其中的内部辅助函数，避免两份同构实现。
    template <class Derived>
    class message_base : public fields
    {
      public:
        using header_type = Derived;
        using allocator_type = fields::allocator_type;
        using body_value_type = buffer_body::value_type;

        explicit message_base(allocator_type alloc = {});
        message_base(message_base const&) = default;
        message_base& operator=(message_base const&) = default;
        message_base(message_base&&) noexcept = default;
        message_base& operator=(message_base&&) = default;
        ~message_base() = default;

        header_type&
        base() noexcept
        {
            return static_cast<Derived&>(*this);
        }
        header_type const&
        base() const noexcept
        {
            return static_cast<Derived const&>(*this);
        }

        using fields::at;
        using fields::count;
        using fields::erase;
        using fields::insert;
        using fields::operator[];
        using fields::set;
        void set(httplib::field f, std::string_view v);
        void insert(httplib::field f, std::string_view v);
        void erase(httplib::field f);
        std::size_t count(httplib::field f) const noexcept;
        std::string_view at(httplib::field f) const;
        std::string_view operator[](httplib::field f) const noexcept;

        unsigned version() const noexcept;
        void version(unsigned v) noexcept;

        /// Transfer-Encoding 的最后一个 token 是否为 chunked。
        bool chunked() const noexcept;
        /// 设置/移除 chunked token（作为 Transfer-Encoding 最后一项），并清掉 Content-Length。
        void chunked(bool value);

        bool has_content_length() const noexcept;
        /// 设置 Content-Length 并从 Transfer-Encoding 尾部移除 chunked。
        void content_length(std::uint64_t value);

        bool keep_alive() const noexcept;
        /// 按版本调整 Connection 头中的 close / keep-alive token。
        void keep_alive(bool value);

        /// buffer_body 无法预知长度：HTTP/1.1 选 chunked，HTTP/1.0 清掉分帧。
        void prepare_payload();

        body_value_type& body() noexcept;
        body_value_type const& body() const noexcept;

      protected:
        static std::pmr::memory_resource* resolve(std::pmr::memory_resource* r) noexcept;

      private:
        unsigned version_ = 11;
        body_value_type body_;
    };

    /// 私有 HTTP 请求消息模型：在 message_base 上补 start-line 状态。
    class message : public message_base<message>
    {
      public:
        using header_type = message;
        using allocator_type = message_base<message>::allocator_type;

        explicit message(allocator_type alloc = {});
        message(message const&) = delete;
        message& operator=(message const&) = delete;
        message(message&&) noexcept;
        message& operator=(message&&);
        ~message();

        httplib::method method() const noexcept;
        void method(httplib::method m) noexcept;
        std::string_view method_string() const noexcept;
        void method_string(std::string_view s);

        std::string_view target() const noexcept;
        void target(std::string_view s);
        void target(std::pmr::string&& s) noexcept;

      private:
        httplib::method method_ = httplib::method::unknown;
        std::pmr::string method_string_;
        std::pmr::string target_;
    };

    /// 私有 HTTP 响应消息模型：在 message_base 上补状态码与原因短语。
    class response_message : public message_base<response_message>
    {
      public:
        using header_type = response_message;
        using allocator_type = message_base<response_message>::allocator_type;

        explicit response_message(allocator_type alloc = {});
        response_message(response_message const& other);
        response_message(response_message&& other) noexcept;
        response_message& operator=(response_message const& other);
        response_message& operator=(response_message&& other) noexcept;
        ~response_message();

        httplib::status result() const noexcept;
        void result(httplib::status s) noexcept;
        unsigned result_int() const noexcept;

        std::string_view reason() const noexcept;
        void reason(std::string_view s);

        /// 无 body 的状态码（1xx/204/304）调用会抛 std::invalid_argument。
        void prepare_payload();

      private:
        httplib::status status_ = httplib::status::ok;
        std::pmr::string reason_;
    };

    /// 方法码 -> 线上方法名（HTTPLIB_METHOD_TABLE 的字面值）；未知返回空串。
    std::string_view method_name_text(httplib::method m) noexcept;

    /// 状态码 -> 标准原因短语（reason-phrase）；未知码返回 "<unknown-status>"。
    std::string_view status_reason(httplib::status s) noexcept;

    /// 与 Beast websocket::is_upgrade 相同的判定：HTTP/1.1 + GET +
    /// Connection 含 upgrade + Upgrade 含 websocket。
    bool is_websocket_upgrade(message const& req) noexcept;
} // namespace httplib::detail
