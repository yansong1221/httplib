#include "httplib/server/request.hpp"
#include "headers_impl.hpp"
#include "httplib/http/enums.hpp"
#include "httplib/util/misc.hpp"
#include "request_impl.hpp"
#include "util/simd.hpp"

namespace httplib::server
{

    request::impl&
    get_impl(request& self)
    {
        return *self.impl_;
    }

    request::impl const&
    get_impl(request const& self)
    {
        return *self.impl_;
    }

    request::request(std::unique_ptr<impl>&& _impl) : impl_(std::move(_impl)) {}

    request::request(request&& other) noexcept { impl_ = std::move(other.impl_); }

    request&
    request::operator=(request&& other) noexcept
    {
        impl_ = std::move(other.impl_);
        return *this;
    }
    request::~request() {}

    httplib::http::method
    request::method() const
    {
        return impl_->get().method();
    }

    std::string_view
    request::method_string() const
    {
        return impl_->get().method_string();
    }

    std::string_view
    request::target() const
    {
        return impl_->get().target();
    }

    httplib::headers
    request::base()
    {
        return httplib::headers::impl::borrow(impl_->get());
    }

    httplib::headers_view
    request::base() const
    {
        // const 重载只暴露只读视图；底层仍借用消息的字段集合，不复制。
        return httplib::headers_view(httplib::headers::impl::borrow(impl_->get()));
    }

    std::string_view
    request::operator[](httplib::http::field name) const
    {
        return impl_->get()[httplib::http::field_name(name)];
    }

    std::string_view
    request::operator[](std::string_view name) const
    {
        return impl_->get()[name];
    }

    std::string_view
    request::at(httplib::http::field name) const
    {
        return impl_->get().at(httplib::http::field_name(name));
    }

    std::string_view
    request::at(std::string_view name) const
    {
        return impl_->get().at(name);
    }

    bool
    request::has(httplib::http::field name) const
    {
        return impl_->get().find(httplib::http::field_name(name)) != impl_->get().end();
    }

    bool
    request::has(std::string_view name) const
    {
        return impl_->get().find(name) != impl_->get().end();
    }

    std::size_t
    request::count(httplib::http::field name) const
    {
        return impl_->get().count(httplib::http::field_name(name));
    }

    std::size_t
    request::count(std::string_view name) const
    {
        return impl_->get().count(name);
    }

    std::string_view
    request::path() const
    {
        return impl_->path();
    }

    std::string
    request::decoded_path() const
    {
        return impl_->decoded_path();
    }

    std::span<std::string const>
    request::decoded_segments() const
    {
        return impl_->decoded_segments();
    }

    httplib::net::ip::address
    request::get_client_ip() const
    {
        return impl_->get_client_ip();
    }

    httplib::tcp::endpoint const&
    request::local_endpoint() const
    {
        return impl_->local_endpoint();
    }

    httplib::tcp::endpoint const&
    request::remote_endpoint() const
    {
        return impl_->remote_endpoint();
    }

    bool
    request::is_ssl() const
    {
        return impl_->is_ssl();
    }

    std::string_view
    request::path_param_raw(std::string const& key) const
    {
        return impl_->path_param(key);
    }

    request_data&
    request::data()
    {
        return impl_->data();
    }
    request_data const&
    request::data() const
    {
        return impl_->data();
    }

    httplib::query::params const&
    request::query_params() const
    {
        return impl_->query_params();
    }

    std::optional<std::string_view>
    request::query_param(std::string_view key) const
    {
        auto const target = impl_->get().target();
        auto const qpos = target.find('?');
        if (qpos == std::string_view::npos)
        {
            return std::nullopt;
        }
        auto query = target.substr(qpos + 1);
        // 快路径：无转义/空白/多等号时直接返回 target 内的视图，不构造整张参数表。
        // 其余形态一律回落到 query_params()，与其解码与畸形片段语义完全一致。
        while (!query.empty())
        {
            auto const amp = query.find('&');
            auto const item = query.substr(0, amp);
            if (httplib::detail::simd::find_any(item, "%+ \t\r\n\v\f") != std::string_view::npos)
            {
                break;
            }
            auto const eq = item.find('=');
            if (eq != std::string_view::npos)
            {
                auto const eq2 = item.find('=', eq + 1);
                if (eq2 != std::string_view::npos && eq2 + 1 < item.size())
                {
                    break;
                }
            }
            if (!item.empty() && item.front() != '='
                && (eq == std::string_view::npos ? item : item.substr(0, eq)) == key)
            {
                return eq == std::string_view::npos ? std::string_view {} : item.substr(eq + 1);
            }
            if (amp == std::string_view::npos)
            {
                return std::nullopt;
            }
            query.remove_prefix(amp + 1);
        }
        for (auto const& [k, v] : impl_->query_params().entries())
        {
            if (k == key)
            {
                return std::string_view(v);
            }
        }
        return std::nullopt;
    }

    std::string const&
    request::as_string() const
    {
        return impl_->state().as<std::string>();
    }

    boost::json::value const&
    request::as_json() const
    {
        return impl_->state().as<boost::json::value>();
    }

    httplib::form_data const&
    request::as_form_data() const
    {
        return impl_->state().as<httplib::form_data>();
    }

    httplib::query::params const&
    request::as_form_urlencoded() const
    {
        return impl_->state().as<httplib::query::params>();
    }

    body_type
    request::type() const
    {
        return impl_->state().type();
    }

    net::awaitable<std::string>
    request::read_string(boost::system::error_code& ec)
    {
        auto r = co_await impl_->read_string();
        if (!r)
        {
            ec = r.error();
            co_return std::string {};
        }
        ec.clear();
        co_return std::move(*r);
    }

    net::awaitable<boost::json::value>
    request::read_json(boost::system::error_code& ec)
    {
        auto r = co_await impl_->read_json();
        if (!r)
        {
            ec = r.error();
            co_return boost::json::value {};
        }
        ec.clear();
        co_return std::move(*r);
    }

    net::awaitable<httplib::form_data>
    request::read_form_data(boost::system::error_code& ec)
    {
        auto r = co_await impl_->read_form_data();
        if (!r)
        {
            ec = r.error();
            co_return httplib::form_data {};
        }
        ec.clear();
        co_return std::move(*r);
    }

    net::awaitable<httplib::query::params>
    request::read_form_urlencoded(boost::system::error_code& ec)
    {
        auto r = co_await impl_->read_form_urlencoded();
        if (!r)
        {
            ec = r.error();
            co_return httplib::query::params {};
        }
        ec.clear();
        co_return std::move(*r);
    }

    net::awaitable<void>
    request::read_body(boost::system::error_code& ec)
    {
        ec = co_await impl_->read_body();
    }

    net::awaitable<std::size_t>
    request::read_some_body(net::mutable_buffer const& buffer, boost::system::error_code& ec)
    {
        co_return co_await impl_->read_some_decoded(buffer, ec);
    }

    bool
    request::is_body_done() const
    {
        return impl_->is_body_done();
    }

} // namespace httplib::server
