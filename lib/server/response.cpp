#include "httplib/server/response.hpp"
#include "headers_impl.hpp"
#include "httplib/http/enums.hpp"
#include "ndjson_writer_impl.hpp"
#include "response_impl.hpp"
#include "sse_writer_impl.hpp"
#include "stream_writer_impl.hpp"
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
    response::set(httplib::http::field name, std::string_view value)
    {
        impl_->base().set(httplib::http::field_name(name), value);
    }

    void
    response::set_preencoded(bool value)
    {
        impl_->set_preencoded(value);
    }

    void
    response::set(std::string_view name, std::string_view value)
    {
        impl_->base().set(name, value);
    }

    void
    response::insert(httplib::http::field name, std::string_view value)
    {
        impl_->base().insert(httplib::http::field_name(name), value);
    }

    void
    response::insert(std::string_view name, std::string_view value)
    {
        impl_->base().insert(name, value);
    }

    std::string_view
    response::operator[](httplib::http::field name) const
    {
        return impl_->base()[httplib::http::field_name(name)];
    }

    std::string_view
    response::operator[](std::string_view name) const
    {
        return impl_->base()[name];
    }

    std::string_view
    response::at(httplib::http::field name) const
    {
        return impl_->base().at(httplib::http::field_name(name));
    }

    std::string_view
    response::at(std::string_view name) const
    {
        return impl_->base().at(name);
    }

    bool
    response::has(httplib::http::field name) const
    {
        return impl_->base().find(httplib::http::field_name(name)) != impl_->base().end();
    }

    bool
    response::has(std::string_view name) const
    {
        return impl_->base().find(name) != impl_->base().end();
    }

    void
    response::erase(httplib::http::field name)
    {
        impl_->base().erase(httplib::http::field_name(name));
    }

    void
    response::erase(std::string_view name)
    {
        impl_->base().erase(name);
    }

    std::size_t
    response::count(httplib::http::field name) const
    {
        return impl_->base().count(httplib::http::field_name(name));
    }

    std::size_t
    response::count(std::string_view name) const
    {
        return impl_->base().count(name);
    }

    httplib::http::status
    response::result() const
    {
        return impl_->base().result();
    }

    void
    response::result(httplib::http::status status)
    {
        impl_->set_result(status);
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
    response::set_empty_content(httplib::http::status status)
    {
        impl_->set_empty_content(status);
    }

    void
    response::set_error_content(httplib::http::status status)
    {
        impl_->set_error_content(status);
    }

    void
    response::set_string_content(std::string&& data, std::string_view content_type, httplib::http::status status)
    {
        impl_->set_string_content(std::move(data), content_type, status);
    }

    void
    response::set_json_content(boost::json::value const& data, httplib::http::status status)
    {
        set_json_content(boost::json::value(data), status);
    }

    void
    response::set_json_content(boost::json::value&& data, httplib::http::status status)
    {
        impl_->set_json_content(std::move(data), status);
    }

    void
    response::set_file_content(fs::path const& path, httplib::headers const& req_header)
    {
        impl_->set_file_content(path, req_header);
    }

    void
    response::set_form_data_content(std::vector<httplib::form_data::field>&& data)
    {
        impl_->set_form_data_content(std::move(data));
    }

    void
    response::set_redirect(std::string_view url, httplib::http::status status)
    {
        impl_->set_redirect(url, status);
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
