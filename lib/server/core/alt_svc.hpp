#pragma once
#include "httplib/server/response.hpp"

namespace httplib::server::detail
{
    /**
     * @brief 为 HTTP/1、HTTP/2 响应注入 Alt-Svc 头，通告同端口的 HTTP/3 端点。
     *
     * @param resp 即将写出的响应。
     * @param header_value 预计算的 Alt-Svc 头值（形如 @c h3=":443"; ma=86400）；
     *        为空表示未监听 HTTP/3，直接跳过。
     * @note 用户已显式设置 Alt-Svc 时不覆盖；HTTP/3 前端不调用本函数。
     */
    inline void
    apply_alt_svc(response& resp, std::string_view header_value)
    {
        if (header_value.empty())
        {
            return;
        }
        if (!resp[httplib::http::field::alt_svc].empty())
        {
            return;
        }
        resp.set(httplib::http::field::alt_svc, header_value);
    }
} // namespace httplib::server::detail
