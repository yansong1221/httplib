#pragma once
#include "beast_alias.hpp"
#include "body/body_reader.hpp"
#include "body/sink.hpp"
#include "httplib/http/form_data.hpp"
#include "httplib/server/request.hpp"
#include "httplib/url/url.hpp"
#include "httplib/util/misc.hpp"
#include "httplib/util/string_hash.hpp"
#include "path_segments.hpp"
#include "request_parser.hpp"
#include "session.hpp"
#include "trusted_proxies.hpp"
#include "util/pmr_string_map.hpp"
#include <algorithm>
#include <boost/asio/ip/tcp.hpp>
#include <boost/beast/http/empty_body.hpp>
#include <boost/beast/http/parser.hpp>
#include <boost/system/result.hpp>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <functional>
#include <memory_resource>
#include <optional>

namespace httplib::server
{

    class request::impl : public httplib::detail::body_reader<true, session, server_request_parser>
    {
      public:
        using body_reader_t = httplib::detail::body_reader<true, session, server_request_parser>;
        using param_map = httplib::detail::pmr_string_map<std::pmr::string>;

        impl(tcp::endpoint const& local_endpoint,
             tcp::endpoint const& remote_endpoint,
             server_request_parser&& header_parser,
             std::shared_ptr<session> conn,
             bool is_ssl,
             std::pmr::memory_resource* arena,
             httplib::form_data::param const* form_data_params)
            : body_reader_t(
                  conn->executor(), conn.get(), std::move(header_parser), conn->body_limit(), {}, arena, conn)
            , conn_(std::move(conn))
            , local_endpoint_(local_endpoint)
            , remote_endpoint_(remote_endpoint)
            , is_ssl_(is_ssl)
            , arena_(arena)
            , path_params_(httplib::detail::make_pmr_string_map<std::pmr::string>(arena))
        {
            auto const target = get().target();
            auto const pos = target.find('?');

            raw_path_ = target.substr(0, pos);

            if (pos != std::string_view::npos)
            {
                query_view_ = target.substr(pos + 1);
            }
            set_form_data_params(form_data_params);
        }

        // server_request_parser 的移动构造会重绑定 llhttp 回调的 this 指针；
        // impl 自身只在 make_unique 后整体移入 request，不移动。
        impl(impl&& other) noexcept = delete;
        impl& operator=(impl&& other) noexcept = delete;

        std::string_view
        path() const
        {
            return raw_path_;
        }

        std::string
        decoded_path() const
        {
            return url::url_decode(raw_path_);
        }

        std::span<std::string const>
        decoded_segments() const
        {
            // 按需解码：路由内部用零分配的 path_segment_view，未调用公共接口时
            // 不必为每段路径构造 std::string。
            if (!decoded_segments_)
            {
                decoded_segments_.emplace(std::pmr::polymorphic_allocator<std::string> { arena_ });
                *decoded_segments_ = detail::decode_path_segments(raw_path_, arena_);
            }
            return *decoded_segments_;
        }
        std::pmr::memory_resource*
        arena_resource() const noexcept
        {
            return arena_;
        }
        httplib::query::params const&
        query_params() const
        {
            // 按需解码：未使用 query_params() 的请求不解析查询参数。
            if (!query_params_)
            {
                query_params_.emplace();
                query_params_->decode(query_view_);
            }
            return *query_params_;
        }

        net::ip::address
        get_client_ip() const
        {
            auto const peer = remote_endpoint_.address();
            auto const* trusted = conn_->get_trusted_proxies();

            // 直连对端不在可信集合里：X-Forwarded-For 完全由客户端填写，
            // 采信它等于让任何人自己声明 IP（限流、日志、审计全部可伪造）。
            if (!trusted || !trusted->contains(peer))
            {
                return peer;
            }

            auto iter = get().find("X-Forwarded-For");
            if (iter == get().end())
            {
                return peer;
            }

            // X-Forwarded-For 由每一跳代理追加（见 reverse_proxy_impl.cpp），因此
            // 最右侧是离本机最近的一跳。从右往左跳过可信代理本身，取第一个非可信
            // 地址——它才是真正的客户端。取最左端（最常见的错误写法）会被客户端
            // 预置伪造值直接骗过。
            // 从右往左跳过可信代理等价于取「最右侧的合法非可信地址」：
            // 左到右扫描时不断覆盖候选，最后留下的就是最右侧命中项。
            net::ip::address candidate = peer;
            bool found = false;
            util::split_visit(iter->value(),
                              ",",
                              [&](std::string_view token)
                              {
                                  boost::system::error_code ec;
                                  auto const addr = net::ip::make_address(token, ec);
                                  if (ec)
                                  {
                                      // 无法解析的项直接跳过；全都不合法则退回对端地址。
                                      return true;
                                  }
                                  if (!trusted->contains(addr))
                                  {
                                      candidate = addr;
                                      found = true;
                                  }
                                  return true;
                              });
            return found ? candidate : peer;
        }
        tcp::endpoint const&
        local_endpoint() const
        {
            return this->local_endpoint_;
        }
        tcp::endpoint const&
        remote_endpoint() const
        {
            return this->remote_endpoint_;
        }
        bool
        is_ssl() const
        {
            return is_ssl_;
        }

        request_data&
        data()
        {
            return data_;
        }
        request_data const&
        data() const
        {
            return data_;
        }

        std::string_view
        path_param(std::string const& key) const
        {
            auto it = path_params_.find(key);
            if (it != path_params_.end())
            {
                return std::string_view(it->second);
            }
            return {};
        }
        void
        set_path_param(std::string const& key, std::string const& val)
        {
            auto it = path_params_.find(key);
            if (it == path_params_.end())
            {
                path_params_.emplace(httplib::detail::make_pmr_string(key, arena_),
                                     httplib::detail::make_pmr_string(val, arena_));
            }
            else
            {
                it->second.assign(val.data(), val.size());
            }
        }
        void
        set_path_param(param_map&& params)
        {
            path_params_ = std::move(params);
        }

        // 常规请求：header_parser 归入 lazy 读取栈，随时可流式读取或全量物化
        // （session 提供连接读取接口，作用同 client 的 parent_）。
        static request
        make_request(std::shared_ptr<session> conn,
                     tcp::endpoint const& local_endpoint,
                     tcp::endpoint const& remote_endpoint,
                     server_request_parser&& header_parser,
                     bool is_ssl,
                     std::pmr::memory_resource* arena,
                     httplib::form_data::param const* form_data_params)
        {
            auto _impl = std::make_unique<request::impl>(local_endpoint,
                                                         remote_endpoint,
                                                         std::move(header_parser),
                                                         std::move(conn),
                                                         is_ssl,
                                                         arena,
                                                         form_data_params);
            return request(std::move(_impl));
        }

      private:
        // 连接所有者（session），作用同 client 的 parent_（http_client::impl）。
        // 共享所有权：请求对其所依赖的连接读取栈保持强引用，避免裸指针悬空。
        // 必须声明在最前面：成员按声明逆序析构，这样在 request 可能是 session
        // 最后一个持有者时，decoded_segments_ / path_params_ 等依赖 session arena
        // 的成员会先析构，再释放 conn_ 触发 session 析构（arena 随之销毁）。
        // body_reader 基类在其后析构，但不访问 source_。
        std::shared_ptr<session> conn_;

        /// 按字面 '/' 分段后逐段解码的结果；段边界不会因 %2F 丢失。
        /// decoded_path() 不缓存：它只用于展示，按需解码即可。
        std::string_view raw_path_;
        std::string_view query_view_;
        mutable std::optional<std::pmr::vector<std::string>> decoded_segments_;
        mutable std::optional<httplib::query::params> query_params_;

        tcp::endpoint local_endpoint_;
        tcp::endpoint remote_endpoint_;
        bool is_ssl_ = false;

        /// 请求级 arena：仅本请求生命周期内有效，由 session 持有。
        std::pmr::memory_resource* arena_ = nullptr;

        param_map path_params_;
        request_data data_;
    };
} // namespace httplib::server
