#pragma once
#include "beast_alias.hpp"
#include "http/field_names.hpp"
#include "http/fields.h"
#include <boost/beast/http/buffer_body.hpp>
#include <boost/beast/http/empty_body.hpp>
#include <boost/beast/http/fields.hpp>
#include <boost/beast/http/message.hpp>
#include <boost/beast/http/parser.hpp>
#include <boost/beast/http/serializer.hpp>
#include <string_view>
#include <type_traits>

namespace httplib::detail
{
    /// 过渡期仍由 Beast parser/serializer 驱动的消息类型（客户端与响应写出）。
    using beast_fields = http::basic_fields<fields_allocator<char>>;

    template <bool IsRequest, class Body>
    using beast_message = http::message<IsRequest, Body, beast_fields>;

    template <bool IsRequest, class Body>
    using beast_message_parser = http::parser<IsRequest, Body, fields_allocator<char>>;

    template <bool IsRequest, class Body>
    using beast_message_serializer = http::serializer<IsRequest, Body, beast_fields>;

    template <class Body>
    using beast_request = beast_message<true, Body>;

    template <class Body>
    using beast_response = beast_message<false, Body>;

    template <class Body>
    using beast_request_parser = beast_message_parser<true, Body>;

    template <class Body>
    using beast_response_parser = beast_message_parser<false, Body>;

    template <class Body>
    using beast_request_serializer = beast_message_serializer<true, Body>;

    template <class Body>
    using beast_response_serializer = beast_message_serializer<false, Body>;

    /// 同时兼容自有 message 与 Beast message 的头字段读取（返回 string_view）。
    template <class Message>
    std::string_view
    message_header(Message const& msg, std::string_view name)
    {
        if constexpr (requires { msg[name]; })
        {
            auto const v = msg[name];
            return std::string_view(v.data(), v.size());
        }
        else
        {
            auto const v = msg[beast::string_view(name.data(), name.size())];
            return std::string_view(v.data(), v.size());
        }
    }

    /// 按 httplib::field 读写头字段：Beast message 与自有 response_message 共用。
    template <class Message>
    void
    message_set(Message& msg, httplib::field f, std::string_view value)
    {
        auto const name = field_name(f);
        if constexpr (std::is_base_of_v<beast_fields, Message>)
        {
            msg.set(beast::string_view(name.data(), name.size()), beast::string_view(value.data(), value.size()));
        }
        else
        {
            msg.set(name, value);
        }
    }

    template <class Message>
    void
    message_erase(Message& msg, httplib::field f)
    {
        auto const name = field_name(f);
        if constexpr (std::is_base_of_v<beast_fields, Message>)
        {
            msg.erase(beast::string_view(name.data(), name.size()));
        }
        else
        {
            msg.erase(name);
        }
    }

    template <class Message>
    std::string_view
    message_get(Message const& msg, httplib::field f)
    {
        auto const name = field_name(f);
        if constexpr (std::is_base_of_v<beast_fields, Message>)
        {
            auto const v = msg[beast::string_view(name.data(), name.size())];
            return std::string_view(v.data(), v.size());
        }
        else
        {
            return msg[name];
        }
    }
} // namespace httplib::detail
