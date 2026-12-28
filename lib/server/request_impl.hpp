#pragma once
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

        impl(std::shared_ptr<session> conn,
             tcp::endpoint const& local_endpoint,
             tcp::endpoint const& remote_endpoint,
             bool is_ssl,
             std::pmr::memory_resource* arena,
             std::uint64_t header_limit,
             std::uint64_t body_limit,
             httplib::form_data::param const* form_data_params)
            : body_reader_t(conn->executor(),
                            conn.get(),
                            server_request_parser(arena, header_limit, body_limit),
                            body_limit,
                            {},
                            arena,
                            conn)
            , conn_(std::move(conn))
            , local_endpoint_(local_endpoint)
            , remote_endpoint_(remote_endpoint)
            , is_ssl_(is_ssl)
            , arena_(arena)
            , path_params_(httplib::detail::make_pmr_string_map<std::pmr::string>(arena))
        {
            set_form_data_params(form_data_params);
        }

        // server_request_parser 的移动构造会重绑定 llhttp 回调的 this 指针；
        // impl 自身只在 make_unique 后整体移入 request，不移动。
        // 注意：WS 升级时 request 移交给 websocket_conn_impl，可能比 session 活得更久，
        // 因此 request::impl 自身不能从连接级 arena 分配。
        impl(impl&& other) noexcept = delete;
        impl& operator=(impl&& other) noexcept = delete;

        /// 连接级复用：原地重启解析器与读取状态，保留 header/path_params 的桶容量。
        /// 连接对象（conn_ 与 body_reader 的 arena_owner_）在首次构造时已持有，同连接复用
        /// 无需每请求再 shared_from_this 重新挂接。
        void
        restart(tcp::endpoint const& local_endpoint,
                tcp::endpoint const& remote_endpoint,
                bool is_ssl,
                std::pmr::memory_resource* arena,
                std::uint64_t header_limit,
                std::uint64_t body_limit,
                httplib::form_data::param const* form_data_params)
        {
            local_endpoint_ = local_endpoint;
            remote_endpoint_ = remote_endpoint;
            is_ssl_ = is_ssl;
            arena_ = arena;
            decoded_segments_.reset();
            path_params_.clear();
            query_params_loaded_ = false;
            data_.clear();
            this->restart_parser(arena, header_limit, body_limit);
            this->reset_for_reuse(body_limit, arena, form_data_params);
        }

        server_request_parser&
        parser() noexcept
        {
            return this->raw_parser();
        }

        std::string_view
        path() const
        {
            auto const target = get().target();
            return target.substr(0, target.find('?'));
        }

        std::string
        decoded_path() const
        {
            return url::url_decode(path());
        }

        std::span<std::string const>
        decoded_segments() const
        {
            // 按需解码：路由内部用零分配的 path_segment_view，未调用公共接口时
            // 不必为每段路径构造 std::string。
            if (!decoded_segments_)
            {
                decoded_segments_.emplace(std::pmr::polymorphic_allocator<std::string> { arena_ });
                *decoded_segments_ = detail::decode_path_segments(path(), arena_);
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
            // 按需解码：未使用 query_params() 的请求不解析查询参数；
            // params 随 request::impl 连接级复用，decode() 保留 vector 容量。
            if (!query_params_loaded_)
            {
                auto const target = get().target();
                auto const pos = target.find('?');
                query_params_.decode(pos == std::string_view::npos ? std::string_view {}
                                                                  : target.substr(pos + 1));
                query_params_loaded_ = true;
            }
            return query_params_;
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
        /// 路由匹配直接写入本容器，连接内复用桶容量，避免每请求新建再整体搬移。
        param_map&
        path_params() noexcept
        {
            return path_params_;
        }

        // 常规请求：header_parser 归入 lazy 读取栈，随时可流式读取或全量物化
        // （session 提供连接读取接口，作用同 client 的 parent_）。
        static request
        make_request(std::shared_ptr<session> conn,
                     tcp::endpoint const& local_endpoint,
                     tcp::endpoint const& remote_endpoint,
                     bool is_ssl,
                     std::pmr::memory_resource* arena,
                     std::uint64_t header_limit,
                     std::uint64_t body_limit,
                     httplib::form_data::param const* form_data_params)
        {
            auto _impl = std::make_unique<request::impl>(std::move(conn),
                                                         local_endpoint,
                                                         remote_endpoint,
                                                         is_ssl,
                                                         arena,
                                                         header_limit,
                                                         body_limit,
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
        /// path() 直接从 parser 的 target 切分；decoded_path() 不缓存，按需解码即可。
        mutable std::optional<std::pmr::vector<std::string>> decoded_segments_;
        mutable httplib::query::params query_params_;
        mutable bool query_params_loaded_ = false;

        tcp::endpoint local_endpoint_;
        tcp::endpoint remote_endpoint_;
        bool is_ssl_ = false;

        /// 请求级 arena：仅本请求生命周期内有效，由 session 持有。
        std::pmr::memory_resource* arena_ = nullptr;

        param_map path_params_;
        request_data data_;
    };
} // namespace httplib::server
