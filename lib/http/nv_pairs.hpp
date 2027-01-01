#pragma once
#include "http/hop_by_hop.hpp"
#include "http/message.h"
#include "httplib/util/string_util.hpp"
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace httplib::http::detail
{
    /**
     * @brief HTTP/2 与 HTTP/3 共用的线协议 name/value 数组构造。
     *
     * nghttp2_nv 与 nghttp3_nv 的字段布局与过滤规则一致（四个请求伪头在前、
     * :status 在前，过滤 Host 与逐跳头），差异只在具体 nv 类型与 flag 常量。
     * 两个桥接器各自提供 `make_nv(name, value)`，本模板负责展开与过滤；
     * 返回的数组与 method_text / status_text 只在提交帧的调用期间存活。
     */
    template <typename Nv>
    using make_nv_fn = Nv (*)(std::string_view, std::string_view) noexcept;

    /** @brief 把 request_message 转成伪头 + 普通头数组（过滤逐跳头与 Host）。 */
    template <typename Nv>
    std::vector<Nv>
    build_request_nva(request_message const& msg,
                      std::string_view scheme,
                      std::string_view authority,
                      std::string& method_text,
                      make_nv_fn<Nv> make_nv)
    {
        std::vector<Nv> nva;
        nva.reserve(msg.size() + 4);

        std::string_view method = msg.method_string();
        if (method.empty())
        {
            method = http::method_name(msg.method());
        }
        method_text.assign(method);
        nva.push_back(make_nv(":method", method_text));
        nva.push_back(make_nv(":scheme", scheme));

        auto host = msg[http::field::host];
        if (host.empty())
        {
            host = authority;
        }
        nva.push_back(make_nv(":authority", host));

        std::string_view target = msg.target();
        if (target.empty())
        {
            target = "/";
        }
        nva.push_back(make_nv(":path", target));

        auto const connection_tokens = msg[http::field::connection];
        for (auto it = msg.begin(); it != msg.end(); ++it)
        {
            auto const name = it->name_string();
            if (name.empty() || name.front() == ':')
            {
                continue;
            }
            if (util::iequals(name, "host"))
            {
                continue;
            }
            if (http::is_hop_by_hop(name, connection_tokens))
            {
                continue;
            }
            nva.push_back(make_nv(name, it->value()));
        }
        return nva;
    }

    /** @brief 把 response_message 转成 :status + 普通头数组（过滤逐跳头）。 */
    template <typename Nv>
    std::vector<Nv>
    build_response_nva(response_message const& msg, std::string& status_text, make_nv_fn<Nv> make_nv)
    {
        std::vector<Nv> nva;
        nva.reserve(msg.size() + 1);
        status_text = std::to_string(msg.result_int());
        nva.push_back(make_nv(":status", status_text));
        auto const connection_tokens = msg[http::field::connection];
        for (auto it = msg.begin(); it != msg.end(); ++it)
        {
            auto const name = it->name_string();
            if (name.empty() || name.front() == ':')
            {
                continue;
            }
            if (http::is_hop_by_hop(name, connection_tokens))
            {
                continue;
            }
            nva.push_back(make_nv(name, it->value()));
        }
        return nva;
    }
} // namespace httplib::http::detail
