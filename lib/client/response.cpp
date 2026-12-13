#include "httplib/client/error.hpp"
#include "httplib/client/response.hpp"
#include "beast_alias.hpp"
#include "enum_conv.hpp"
#include "headers_impl.hpp"
#include "ndjson_reader_impl.hpp"
#include "response_impl.h"
#include "sse_reader_impl.hpp"
#include <array>
#include <boost/beast/http/error.hpp>
#include <boost/system/system_error.hpp>
#include <fstream>
#include <stdexcept>
#include <utility>
#include <variant>

namespace httplib::client
{

    namespace
    {
        /// \brief 空响应（默认构造或已移出）上的「需要真实响应」入口统一收口。
        [[noreturn]] void
        throw_not_initialized()
        {
            throw boost::system::system_error(make_error_code(error::not_initialized));
        }
    } // namespace

    response::impl&
    get_impl(response& self)
    {
        return *self.impl_;
    }

    response::impl const&
    get_impl(response const& self)
    {
        return *self.impl_;
    }

    response::response() = default;

    response::response(response&&) noexcept = default;
    response& response::operator=(response&&) noexcept = default;
    response::~response() = default;

    response::response(std::shared_ptr<impl> impl) : impl_(std::move(impl)) {}

    httplib::status
    response::result() const
    {
        return impl_ ? httplib::detail::to_status(impl_->get().result()) : httplib::status::unknown;
    }

    unsigned
    response::result_int() const
    {
        return impl_ ? impl_->get().result_int() : 0u;
    }

    std::string_view
    response::operator[](httplib::field name) const
    {
        return impl_ ? std::string_view(impl_->get()[httplib::detail::field_name(name)]) : std::string_view {};
    }

    std::string_view
    response::operator[](std::string_view name) const
    {
        return impl_ ? std::string_view(impl_->get()[name]) : std::string_view {};
    }

    std::string_view
    response::at(httplib::field name) const
    {
        if (!impl_)
        {
            throw std::out_of_range("response::at: empty response");
        }
        return impl_->get().at(httplib::detail::field_name(name));
    }

    std::string_view
    response::at(std::string_view name) const
    {
        if (!impl_)
        {
            throw std::out_of_range("response::at: empty response");
        }
        return impl_->get().at(name);
    }

    bool
    response::has(httplib::field name) const
    {
        return impl_ && impl_->get().find(httplib::detail::field_name(name)) != impl_->get().end();
    }

    bool
    response::has(std::string_view name) const
    {
        return impl_ && impl_->get().find(name) != impl_->get().end();
    }

    std::size_t
    response::count(httplib::field name) const
    {
        return impl_ ? impl_->get().count(httplib::detail::field_name(name)) : 0;
    }

    std::size_t
    response::count(std::string_view name) const
    {
        return impl_ ? impl_->get().count(name) : 0;
    }

    httplib::headers_view
    response::headers() const
    {
        // 空响应没有可借用的集合，返回空视图。
        return impl_ ? httplib::headers_view(httplib::headers::impl::borrow(impl_->get())) : httplib::headers_view {};
    }

    httplib::headers
    response::headers()
    {
        return impl_ ? httplib::headers::impl::borrow(impl_->get()) : httplib::headers {};
    }

    httplib::headers_view
    response::base() const
    {
        return headers();
    }

    httplib::headers
    response::base()
    {
        return headers();
    }

    std::optional<std::uint64_t>
    response::content_length() const
    {
        if (!impl_)
        {
            return std::nullopt;
        }
        auto len = impl_->content_length();
        if (!len)
        {
            return std::nullopt;
        }
        return len.value();
    }

    std::string const&
    response::as_string() const
    {
        if (!impl_)
        {
            throw_not_initialized();
        }
        return impl_->state().as<std::string>();
    }

    boost::json::value const&
    response::as_json() const
    {
        if (!impl_)
        {
            throw_not_initialized();
        }
        return impl_->state().as<boost::json::value>();
    }

    httplib::form_data const&
    response::as_form_data() const
    {
        if (!impl_)
        {
            throw_not_initialized();
        }
        return impl_->state().as<httplib::form_data>();
    }

    httplib::query::params const&
    response::as_form_urlencoded() const
    {
        if (!impl_)
        {
            throw_not_initialized();
        }
        return impl_->state().as<httplib::query::params>();
    }

    body_type
    response::type() const
    {
        return impl_ ? impl_->state().type() : body_type::none;
    }

    std::unique_ptr<sse_reader>
    response::create_sse_reader()
    {
        if (!impl_)
        {
            throw_not_initialized();
        }
        return std::make_unique<sse_reader_impl>(impl_);
    }

    std::unique_ptr<ndjson_reader>
    response::create_ndjson_reader()
    {
        if (!impl_)
        {
            throw_not_initialized();
        }
        return std::make_unique<ndjson_reader_impl>(impl_);
    }

    net::awaitable<std::string>
    response::read_string(boost::system::error_code& ec)
    {
        if (!impl_)
        {
            ec = make_error_code(error::not_initialized);
            co_return std::string {};
        }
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
    response::read_json(boost::system::error_code& ec)
    {
        if (!impl_)
        {
            ec = make_error_code(error::not_initialized);
            co_return boost::json::value {};
        }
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
    response::read_form_data(boost::system::error_code& ec)
    {
        if (!impl_)
        {
            ec = make_error_code(error::not_initialized);
            co_return httplib::form_data {};
        }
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
    response::read_form_urlencoded(boost::system::error_code& ec)
    {
        if (!impl_)
        {
            ec = make_error_code(error::not_initialized);
            co_return httplib::query::params {};
        }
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
    response::read_body(boost::system::error_code& ec)
    {
        if (!impl_)
        {
            ec = make_error_code(error::not_initialized);
            co_return;
        }
        ec = co_await impl_->read_body();
    }

    net::awaitable<void>
    response::drain(boost::system::error_code& ec)
    {
        if (!impl_)
        {
            ec = make_error_code(error::not_initialized);
            co_return;
        }

        // 固定小块缓冲，边读边丢；不经过 sink/body_state，避免把 3xx body
        // 整体物化到内存。读线上原始字节，不做 content-encoding 解码。
        std::array<char, 8192> buf;
        for (;;)
        {
            auto const n = co_await impl_->read_some_raw(net::buffer(buf), ec);
            if (ec || n == 0)
            {
                co_return;
            }
        }
    }

    net::awaitable<void>
    response::read_to_file(fs::path const& save_path, boost::system::error_code& ec)
    {
        if (!impl_)
        {
            ec = make_error_code(error::not_initialized);
            co_return;
        }
        ec = co_await impl_->read_to_file(save_path);
    }

    net::awaitable<std::size_t>
    response::read_some_body(net::mutable_buffer const& buffer, boost::system::error_code& ec)
    {
        if (!impl_)
        {
            ec = make_error_code(error::not_initialized);
            co_return 0;
        }
        co_return co_await impl_->read_some_decoded(buffer, ec);
    }

    bool
    response::is_body_done() const
    {
        // 空响应没有待读内容，视为已结束。
        return !impl_ || impl_->is_body_done();
    }

} // namespace httplib::client
