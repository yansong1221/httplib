#pragma once
#include "http/field_names.hpp"
#include <string_view>

// 私有消息（detail::message / response_message）共用的小工具：按字面名或
// httplib::field 读/写/删头字段。两者都派生自 detail::fields，故直接转发其
// string_view 接口；原先面向过渡期 Beast message 的分支已删除。

namespace httplib::detail
{
    template <class Message>
    std::string_view
    message_header(Message const& msg, std::string_view name)
    {
        return msg[name];
    }

    template <class Message>
    void
    message_set(Message& msg, httplib::field f, std::string_view value)
    {
        msg.set(field_name(f), value);
    }

    template <class Message>
    void
    message_erase(Message& msg, httplib::field f)
    {
        msg.erase(field_name(f));
    }

    template <class Message>
    std::string_view
    message_get(Message const& msg, httplib::field f)
    {
        return msg[field_name(f)];
    }
} // namespace httplib::detail
