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
    class request_message : public message_base<request_message>
    {
      public:
        using header_type = request_message;
        using allocator_type = message_base<request_message>::allocator_type;

        explicit request_message(allocator_type alloc = {});
        request_message(request_message const&) = delete;
        request_message& operator=(request_message const&) = delete;
        request_message(request_message&&) noexcept;
        request_message& operator=(request_message&&);
        ~request_message();

        /// 清空字段条目与起始行状态（解析器复用当前消息前调用）。
        void clear() noexcept;

        httplib::http::method method() const noexcept;
        void method(httplib::http::method m) noexcept;
        std::string_view method_string() const noexcept;
        void method_string(std::string_view s);

        /// 解析快路径：方法/目标直接以视图指向消息自有头部块，不复制字符串。
        /// raw_method 仅在未知方法时保留；标准方法由静态枚举名字提供。
        void assign_parsed_line(httplib::http::method m,
                                std::string_view raw_method,
                                std::string_view target_view) noexcept;

        std::string_view target() const noexcept;
        void target(std::string_view s);
        void target(std::pmr::string&& s) noexcept;

      private:
        httplib::http::method method_ = httplib::http::method::unknown;
        std::pmr::string method_string_;
        std::pmr::string target_;
        // 只读块模式下的起始行视图；块由基类 fields 持有且 move 时地址不变。
        std::string_view method_view_;
        std::string_view target_view_;
        bool method_is_view_ = false;
        bool target_is_view_ = false;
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

        status result() const noexcept;
        void result(status s) noexcept;
        unsigned result_int() const noexcept;

        std::string_view reason() const noexcept;
        void reason(std::string_view s);

        /// 无 body 的状态码（1xx/204/304）调用会抛 std::invalid_argument。
        void prepare_payload();

      private:
        status status_ = status::ok;
        std::pmr::string reason_;
    };

    /// 与 Beast websocket::is_upgrade 相同的判定：HTTP/1.1 + GET +
    /// Connection 含 upgrade + Upgrade 含 websocket。
    bool is_websocket_upgrade(request_message const& req) noexcept;
} // namespace httplib::http
