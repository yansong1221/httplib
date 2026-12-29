#pragma once
#include "http/fields.h"
#include "httplib/http/enums.hpp"
#include <cstddef>
#include <cstdint>
#include <memory_resource>
#include <string>
#include <string_view>
#include <utility>

namespace httplib::http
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
        void set(field f, std::string_view v);
        void insert(field f, std::string_view v);
        void erase(field f);
        std::size_t count(field f) const noexcept;
        std::string_view at(field f) const;
        std::string_view operator[](field f) const noexcept;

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

        httplib::http::method method() const noexcept;
        void method(httplib::http::method m) noexcept;
        std::string_view method_string() const noexcept;
        void method_string(std::string_view s);

        std::string_view target() const noexcept;
        void target(std::string_view s);
        void target(std::pmr::string&& s) noexcept;

      private:
        httplib::http::method method_ = httplib::http::method::unknown;
        std::pmr::string method_string_;
        std::pmr::string target_;
    };

    /// 私有 HTTP 响应消息模型：在 message_base 上补状态码与原因短语。
    class response : public message_base<response>
    {
      public:
        using header_type = response;
        using allocator_type = message_base<response>::allocator_type;

        explicit response(allocator_type alloc = {});
        response(response const& other);
        response(response&& other) noexcept;
        response& operator=(response const& other);
        response& operator=(response&& other) noexcept;
        ~response();

        status result() const noexcept;
        void result(status s) noexcept;
        unsigned result_int() const noexcept;

        std::string_view reason() const noexcept;
        void reason(std::string_view s);

        /// 无 body 的状态码（1xx/204/304）调用会抛 std::invalid_argument。
        void prepare_payload();

        /// 启用预拼的通用响应头前缀（Server/Date，线程本地按秒重建），
        /// 序列化时一次追加，不进入字段集合；任何对这两个字段的覆写都会令前缀失效。
        void set_common_prefix() noexcept;
        std::string_view prefix() const noexcept
        {
            return prefix_;
        }
        bool has_prefix_field(field f) const noexcept
        {
            return common_prefix_ && (f == field::server || f == field::date);
        }

        using message_base<response>::set;
        using message_base<response>::insert;
        using message_base<response>::erase;
        using message_base<response>::clear;
        using message_base<response>::operator[];
        using message_base<response>::at;
        using message_base<response>::count;

        void set(field f, std::string_view v);
        void set(std::string_view name, std::string_view v);
        void insert(field f, std::string_view v);
        void insert(std::string_view name, std::string_view v);
        void erase(field f);
        void erase(std::string_view name);
        void clear() noexcept;

        std::string_view operator[](std::string_view name) const;
        std::string_view operator[](field f) const noexcept;
        std::string_view at(std::string_view name) const;
        std::string_view at(field f) const;
        bool has(std::string_view name) const;
        std::size_t count(std::string_view name) const noexcept;
        std::size_t count(field f) const noexcept;

      private:
        void invalidate_prefix(field f) noexcept;
        void invalidate_prefix(std::string_view name) noexcept;

        status status_ = status::ok;
        std::pmr::string reason_;
        std::string_view prefix_;
        bool common_prefix_ = false;
    };

    /// 与 Beast websocket::is_upgrade 相同的判定：HTTP/1.1 + GET +
    /// Connection 含 upgrade + Upgrade 含 websocket。
    bool is_websocket_upgrade(message const& req) noexcept;
} // namespace httplib::http
