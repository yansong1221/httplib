#include "server_context.hpp"
#include "httplib/util/string_util.hpp"
#include "server/router_impl.h"
#include "server/core/trusted_proxies.hpp"
#include "util/logging.hpp"
#include <utility>

namespace httplib::server
{
    namespace
    {
        bool
        default_compress_content_type(std::string_view content_type)
        {
            return httplib::util::istarts_with(content_type, "text/")
                   || httplib::util::istarts_with(content_type, "application/json")
                   || httplib::util::istarts_with(content_type, "application/javascript")
                   || httplib::util::istarts_with(content_type, "application/xml")
                   || httplib::util::istarts_with(content_type, "application/xhtml+xml")
                   || httplib::util::istarts_with(content_type, "image/svg+xml")
                   || httplib::util::istarts_with(content_type, "application/ld+json");
        }
    } // namespace

    server_context::server_context(std::shared_ptr<router_impl> router_backend)
        : router_backend_(std::move(router_backend))
        , default_logger_(httplib::detail::make_console_logger("httplib.server"))
        , logger_(default_logger_)
        , compress_(http_server::compress_predicate(&default_compress_content_type))
        , form_data_(httplib::form_data::param { .max_file_size = 10 * 1024 * 1024, .remove_uploaded_files = true })
    {
    }

    server_context::~server_context() = default;

    router_impl&
    server_context::router_backend() noexcept
    {
        return *router_backend_;
    }

    router_impl const&
    server_context::router_backend() const noexcept
    {
        return *router_backend_;
    }

    std::shared_ptr<router_impl> const&
    server_context::router_backend_ptr() const noexcept
    {
        return router_backend_;
    }

    std::shared_ptr<spdlog::logger>
    server_context::shared_logger() const
    {
        return *logger_.load();
    }

    spdlog::logger*
    server_context::get_logger() const noexcept
    {
        return logger_.load()->get();
    }

    void
    server_context::set_logger(std::shared_ptr<spdlog::logger> logger)
    {
        if (!logger)
        {
            logger = default_logger_;
        }
        logger_.update([&](std::shared_ptr<spdlog::logger>& cur) { cur = std::move(logger); });
    }

    http_server::compress_predicate const&
    server_context::get_compress_predicate() const noexcept
    {
        return *compress_.load();
    }

    void
    server_context::set_compress_content_types(http_server::compress_predicate predicate)
    {
        if (!predicate)
        {
            predicate = &default_compress_content_type;
        }
        compress_.update([&](http_server::compress_predicate& cur) { cur = std::move(predicate); });
    }

    httplib::form_data::param const*
    server_context::get_form_data_params() const noexcept
    {
        return form_data_.load();
    }

    void
    server_context::set_form_data_params(httplib::form_data::param const& params)
    {
        form_data_.update([&](httplib::form_data::param& cur) { cur = params; });
    }

    std::uint32_t
    server_context::header_limit() const noexcept
    {
        return header_limit_.load();
    }

    void
    server_context::set_header_limit(std::uint32_t limit)
    {
        header_limit_.store(limit);
    }

    std::uint64_t
    server_context::body_limit() const noexcept
    {
        return body_limit_.load();
    }

    void
    server_context::set_body_limit(std::uint64_t limit)
    {
        body_limit_.store(limit);
    }

    std::chrono::steady_clock::duration
    server_context::read_timeout() const noexcept
    {
        return read_timeout_.load(std::memory_order_relaxed);
    }

    void
    server_context::set_read_timeout(std::chrono::steady_clock::duration dur)
    {
        read_timeout_.store(dur);
    }

    std::chrono::steady_clock::duration
    server_context::write_timeout() const noexcept
    {
        return write_timeout_.load(std::memory_order_relaxed);
    }

    void
    server_context::set_write_timeout(std::chrono::steady_clock::duration dur)
    {
        write_timeout_.store(dur);
    }

    std::chrono::steady_clock::duration
    server_context::websocket_idle_timeout() const
    {
        return websocket_idle_timeout_.load();
    }

    void
    server_context::set_websocket_idle_timeout(std::chrono::steady_clock::duration dur)
    {
        websocket_idle_timeout_.store(dur);
    }

    void
    server_context::set_trusted_proxies(std::vector<std::string> const& cidrs)
    {
        if (cidrs.empty())
        {
            trusted_proxies_.reset();
            return;
        }
        trusted_proxies_ = std::make_shared<trusted_proxies>(cidrs);
    }

    trusted_proxies const*
    server_context::get_trusted_proxies() const noexcept
    {
        return trusted_proxies_.get();
    }
} // namespace httplib::server
