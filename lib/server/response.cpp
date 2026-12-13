#include "httplib/server/response.hpp"
#include "beast_alias.hpp"
#include "enum_conv.hpp"
#include "headers_impl.hpp"
#include "html/html.h"
#include "ndjson_writer_impl.hpp"
#include "response_impl.hpp"
#include "sse_writer_impl.hpp"
#include "stream_writer_impl.hpp"
#include "util/mime_types.hpp"
#include <boost/beast/version.hpp>
#include <fmt/format.h>

namespace httplib::server
{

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

    response::response(std::shared_ptr<impl> _impl) : impl_(std::move(_impl)) {}

    response::~response() {}

    httplib::headers
    response::base()
    {
        return httplib::headers::impl::borrow(impl_->base());
    }

    httplib::headers_view
    response::base() const
    {
        // shared_ptr 的 const 不传递到被指对象；这里只借用消息字段集合并封成只读视图。
        return httplib::headers_view(httplib::headers::impl::borrow(impl_->base()));
    }

    void
    response::set(httplib::field name, std::string_view value)
    {
        impl_->base().set(httplib::detail::field_name(name), value);
    }

    void
    response::set(std::string_view name, std::string_view value)
    {
        impl_->base().set(name, value);
    }

    void
    response::insert(httplib::field name, std::string_view value)
    {
        impl_->base().insert(httplib::detail::field_name(name), value);
    }

    void
    response::insert(std::string_view name, std::string_view value)
    {
        impl_->base().insert(name, value);
    }

    std::string_view
    response::operator[](httplib::field name) const
    {
        return impl_->base()[httplib::detail::field_name(name)];
    }

    std::string_view
    response::operator[](std::string_view name) const
    {
        return impl_->base()[name];
    }

    std::string_view
    response::at(httplib::field name) const
    {
        return impl_->base().at(httplib::detail::field_name(name));
    }

    std::string_view
    response::at(std::string_view name) const
    {
        return impl_->base().at(name);
    }

    bool
    response::has(httplib::field name) const
    {
        return impl_->base().find(httplib::detail::field_name(name)) != impl_->base().end();
    }

    bool
    response::has(std::string_view name) const
    {
        return impl_->base().find(name) != impl_->base().end();
    }

    void
    response::erase(httplib::field name)
    {
        impl_->base().erase(httplib::detail::field_name(name));
    }

    void
    response::erase(std::string_view name)
    {
        impl_->base().erase(name);
    }

    std::size_t
    response::count(httplib::field name) const
    {
        return impl_->base().count(httplib::detail::field_name(name));
    }

    std::size_t
    response::count(std::string_view name) const
    {
        return impl_->base().count(name);
    }

    httplib::status
    response::result() const
    {
        return httplib::detail::to_status(impl_->base().result());
    }

    void
    response::result(httplib::status status)
    {
        impl_->set_result(httplib::detail::to_status(status));
    }

    unsigned
    response::result_int() const
    {
        return impl_->base().result_int();
    }

    bool
    response::keep_alive() const
    {
        return impl_->keep_alive();
    }

    void
    response::keep_alive(bool value)
    {
        impl_->keep_alive(value);
    }

    void
    response::set_empty_content(httplib::status status)
    {
        impl_->set_empty_content(httplib::detail::to_status(status));
    }

    void
    response::set_error_content(httplib::status status)
    {
        impl_->set_error_content(httplib::detail::to_status(status));
    }

    void
    response::set_string_content(std::string&& data, std::string_view content_type, httplib::status status)
    {
        impl_->set_string_content(std::move(data), content_type, httplib::detail::to_status(status));
    }

    void
    response::set_json_content(boost::json::value const& data, httplib::status status)
    {
        set_json_content(boost::json::value(data), status);
    }

    void
    response::set_json_content(boost::json::value&& data, httplib::status status)
    {
        impl_->set_json_content(std::move(data), httplib::detail::to_status(status));
    }

    void
    response::set_file_content(fs::path const& path, httplib::headers const& req_header)
    {
        impl_->set_file_content(path, get_impl(req_header));
    }

    void
    response::set_form_data_content(std::vector<httplib::form_data::field>&& data)
    {
        impl_->set_form_data_content(std::move(data));
    }

    void
    response::set_redirect(std::string_view url, httplib::status status)
    {
        impl_->set_redirect(url, httplib::detail::to_status(status));
    }

    std::unique_ptr<server::sse_writer>
    response::create_sse_writer()
    {
        return std::make_unique<sse_writer_impl>(create_stream_writer());
    }

    std::unique_ptr<server::ndjson_writer>
    response::create_ndjson_writer()
    {
        return std::make_unique<ndjson_writer_impl>(create_stream_writer());
    }

    std::shared_ptr<stream_writer>
    response::create_stream_writer()
    {
        if (!impl_->stream_writer_)
        {
            impl_->stream_writer_ = std::make_shared<stream_writer_impl>(impl_);
        }
        return impl_->stream_writer_;
    }

} // namespace httplib::server
