#pragma once
#include "http/accept_content.hpp"
#include "httplib/server/request.hpp"
#include "httplib/server/response.hpp"
#include "httplib/server/server.hpp"

namespace httplib::server::detail
{
    /// Range 响应不得压缩：206 的 body 就是原始文件的字节区间，Content-Range 描述的
    /// 正是这些原始字节；压缩会改写传输字节，使二者不再对应（Express/nginx/Apache
    /// 同此处理）。判据取状态码 206，再补一条 Content-Range 头存在性，以覆盖状态被写成
    /// 200 却仍带区间的脏响应。
    inline bool
    is_range_response(response const& resp)
    {
        return resp.result() == httplib::http::status::partial_content
               || !resp[httplib::http::field::content_range].empty();
    }

#ifdef HTTPLIB_ENABLED_COMPRESS
    /// 内容协商：命中可压缩类型时设置 Content-Encoding，body_writer 写 body 时自动压缩。
    /// Range 响应必须跳过，否则传输字节与 Content-Range 不再对应。
    inline void
    apply_content_negotiation(request const& req, response& resp, http_server::compress_predicate const& compress)
    {
        if (is_range_response(resp))
        {
            return;
        }
        // 已带 Content-Encoding 的响应体由调用方自行负责（例如预压缩静态文件），
        // 不再按请求重新协商并覆盖响应头。
        if (!resp[httplib::http::field::content_encoding].empty())
        {
            return;
        }
        if (auto accept_encoding = req[httplib::http::field::accept_encoding]; !accept_encoding.empty())
        {
            if (auto encoding = httplib::http::encoding_content::select_encoding(accept_encoding); !encoding.empty())
            {
                if (auto content_type = resp[httplib::http::field::content_type]; compress(content_type))
                {
                    resp.set(httplib::http::field::content_encoding, encoding);
                }
            }
        }
    }
#endif
} // namespace httplib::server::detail
