#include "httplib/server/request.hpp"
#include "beast_alias.hpp"
#include "enum_conv.hpp"
#include "headers_impl.hpp"
#include "httplib/util/misc.hpp"
#include "request_impl.hpp"

namespace httplib::server
{

    request::request(std::unique_ptr<impl>&& _impl) : impl_(std::move(_impl)) {}

    request::request(request&& other) noexcept { impl_ = std::move(other.impl_); }

    request&
    request::operator=(request&& other) noexcept
    {
        impl_ = std::move(other.impl_);
        return *this;
    }
    request::~request() {}

    httplib::method
    request::method() const
    {
        return enum_conv::to_method(impl_->get().method());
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

    httplib::headers
    request::base() const
    {
        // unique_ptr 的 const 不传递到被指对象，impl_ 可变，视图直接借用消息的字段集合。
        return httplib::headers::impl::borrow(impl_->get());
    }

    std::string_view
    request::operator[](httplib::field name) const
    {
        return impl_->get()[enum_conv::field_name(name)];
    }

    std::string_view
    request::operator[](std::string_view name) const
    {
        return impl_->get()[name];
    }

    std::string_view
    request::at(httplib::field name) const
    {
        return impl_->get().at(enum_conv::field_name(name));
    }

    std::string_view
    request::at(std::string_view name) const
    {
        return impl_->get().at(name);
    }

    bool
    request::has(httplib::field name) const
    {
        return impl_->get().find(enum_conv::field_name(name)) != impl_->get().end();
    }

    bool
    request::has(std::string_view name) const
    {
        return impl_->get().find(name) != impl_->get().end();
    }

    std::size_t
    request::count(httplib::field name) const
    {
        return impl_->get().count(enum_conv::field_name(name));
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

    httplib::query_params const&
    request::query_params() const
    {
        return impl_->query_params();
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

    httplib::query_params const&
    request::as_form_urlencoded() const
    {
        return impl_->state().as<httplib::query_params>();
    }

    body_type
    request::type() const
    {
        return impl_->state().type();
    }

    net::awaitable<std::string>
    request::read_string()
    {
        auto result = co_await impl_->read_string();
        if (!result)
        {
            throw boost::system::system_error(result.error());
        }
        co_return std::move(*result);
    }

    net::awaitable<boost::json::value>
    request::read_json()
    {
        auto result = co_await impl_->read_json();
        if (!result)
        {
            throw boost::system::system_error(result.error());
        }
        co_return std::move(*result);
    }

    net::awaitable<httplib::form_data>
    request::read_form_data()
    {
        auto result = co_await impl_->read_form_data();
        if (!result)
        {
            throw boost::system::system_error(result.error());
        }
        co_return std::move(*result);
    }

    net::awaitable<httplib::query_params>
    request::read_form_urlencoded()
    {
        auto result = co_await impl_->read_form_urlencoded();
        if (!result)
        {
            throw boost::system::system_error(result.error());
        }
        co_return std::move(*result);
    }

    net::awaitable<boost::system::error_code>
    request::read_body()
    {
        co_return co_await impl_->read_body();
    }

    net::awaitable<std::size_t>
    request::read_some_raw(net::mutable_buffer const& buffer, boost::system::error_code& ec)
    {
        co_return co_await impl_->read_some_raw(buffer, ec);
    }
    httplib::net::awaitable<std::size_t>
    request::read_some_raw(net::mutable_buffer const& buffer)
    {
        boost::system::error_code ec;
        auto bytes = co_await read_some_raw(buffer, ec);
        if (ec)
        {
            throw boost::system::system_error(ec);
        }
        co_return bytes;
    }

    net::awaitable<std::size_t>
    request::read_some_decoded(net::mutable_buffer const& buffer, boost::system::error_code& ec)
    {
        co_return co_await impl_->read_some_decoded(buffer, ec);
    }
    net::awaitable<std::size_t>
    request::read_some_decoded(net::mutable_buffer const& buffer)
    {
        boost::system::error_code ec;
        auto bytes = co_await read_some_decoded(buffer, ec);
        if (ec)
        {
            throw boost::system::system_error(ec);
        }
        co_return bytes;
    }

    bool
    request::is_body_done() const
    {
        return impl_->is_body_done();
    }

} // namespace httplib::server
