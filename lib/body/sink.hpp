#pragma once
#include "body/body_state.hpp"
#include "body/multipart_parser.hpp"
#include "http/error.h"
#include "httplib/fs.hpp"
#include "httplib/util/string_util.hpp"
#include <algorithm>
#include <boost/asio/buffer.hpp>
#include <boost/json/error.hpp>
#include <boost/json/monotonic_resource.hpp>
#include <boost/json/parse_options.hpp>
#include <boost/json/stream_parser.hpp>
#include <boost/json/value.hpp>
#include <cstdint>
#include <fstream>
#include <memory>
#include <memory_resource>
#include <new>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>

namespace httplib::detail
{
    namespace json = boost::json;

    /// 原样累积为字符串。
    class string_sink
    {
      public:
        static constexpr std::uint64_t max_direct_size = 16 * 1024 * 1024;

        void
        init(std::optional<std::uint64_t> const& content_length, boost::system::error_code& ec)
        {
            if (content_length)
            {
                // 已知长度时一次预留，避免多次 append 触发倍增扩容与拷贝；上限防止恶意 CL。
                auto const reserve_size = (std::min)(*content_length, max_direct_size);
                buf_.reserve(static_cast<std::size_t>(reserve_size));
            }
            ec = {};
        }

        net::mutable_buffer
        direct_buffer(std::optional<std::uint64_t> const& content_length)
        {
            auto const size = content_length.value_or(0);
            if (size == 0 || size > max_direct_size)
            {
                return {};
            }
            buf_.resize(static_cast<std::size_t>(size));
            return net::buffer(buf_.data(), buf_.size());
        }

        void
        commit_direct(std::size_t bytes)
        {
            buf_.resize(bytes);
        }

        void
        put(net::const_buffer const& chunk, boost::system::error_code& ec)
        {
            ec = {};
            buf_.append(static_cast<char const*>(chunk.data()), chunk.size());
        }

        void
        finish(boost::system::error_code& ec)
        {
            ec = {};
        }

        void
        commit(body_state& out)
        {
            out.set<std::string>(std::move(buf_));
        }

      private:
        std::string buf_;
    };

    /// 丢弃全部字节（空 body / 无需结果时）。
    class discard_sink
    {
      public:
        void
        init(std::optional<std::uint64_t> const&, boost::system::error_code& ec)
        {
            ec = {};
        }

        void
        put(net::const_buffer const&, boost::system::error_code& ec)
        {
            ec = {};
        }

        void
        finish(boost::system::error_code& ec)
        {
            ec = {};
        }

        void
        commit(body_state&)
        {
        }
    };

    /// 递增解析 JSON（`boost::json::stream_parser`）。
    class json_sink
    {
      public:
        json_sink() : parser_(json::storage_ptr {}, make_parse_options()) {}

        void
        init(std::optional<std::uint64_t> const& content_length, boost::system::error_code& ec)
        {
            if (content_length)
            {
                static constexpr std::uint64_t max_json_size = 10 * 1024 * 1024;
                auto alloc_size = (std::min)(*content_length, max_json_size);
                parser_.reset(json::make_shared_resource<json::monotonic_resource>(alloc_size));
            }
            ec = {};
        }

        void
        put(net::const_buffer const& chunk, boost::system::error_code& ec)
        {
            ec = {};
            parser_.write(static_cast<char const*>(chunk.data()), chunk.size(), ec);
        }

        void
        finish(boost::system::error_code& ec)
        {
            ec = {};
            if (!parser_.done())
            {
                parser_.finish(ec);
            }
            if (ec)
            {
                return;
            }
            if (parser_.done())
            {
                value_ = parser_.release();
            }
            else
            {
                ec = boost::json::error::incomplete;
            }
        }

        void
        commit(body_state& out)
        {
            out.set<boost::json::value>(std::move(value_));
        }

      private:
        static json::parse_options
        make_parse_options()
        {
            json::parse_options options;
            options.numbers = json::number_precision::precise;
            return options;
        }

        json::stream_parser parser_;
        boost::json::value value_;
    };

    /// 累积原始字节，收尾时按 x-www-form-urlencoded 解码。
    class form_urlencoded_sink
    {
      public:
        void
        init(std::optional<std::uint64_t> const& content_length, boost::system::error_code& ec)
        {
            if (content_length)
            {
                buf_.reserve(static_cast<std::size_t>(*content_length));
            }
            ec = {};
        }

        void
        put(net::const_buffer const& chunk, boost::system::error_code& ec)
        {
            ec = {};
            buf_.append(static_cast<char const*>(chunk.data()), chunk.size());
        }

        void
        finish(boost::system::error_code& ec)
        {
            ec = {};
            if (!params_.decode(buf_))
            {
                ec = httplib::http::error::unexpected_body;
            }
        }

        void
        commit(body_state& out)
        {
            out.set<httplib::query::params>(std::move(params_));
        }

      private:
        std::string buf_;
        httplib::query::params params_;
    };

    /// 增量解析 multipart/form-data。
    class form_data_sink
    {
      public:
        form_data_sink(std::string content_type, httplib::form_data::param params = {})
            : parser_(std::move(content_type), std::move(params))
        {
        }

        void
        init(std::optional<std::uint64_t> const&, boost::system::error_code& ec)
        {
            parser_.reset(ec);
        }

        void
        put(net::const_buffer const& chunk, boost::system::error_code& ec)
        {
            parser_.put(chunk, ec);
        }

        void
        finish(boost::system::error_code& ec)
        {
            parser_.finish(ec);
        }

        void
        commit(body_state& out)
        {
            out.set<httplib::form_data>(parser_.take());
        }

      private:
        multipart_parser parser_;
    };

    /// 把 body 字节写入文件（读方向的 file_body 替代）。
    class file_sink
    {
      public:
        explicit file_sink(fs::path path) : path_(std::move(path)) {}

        void
        init(std::optional<std::uint64_t> const&, boost::system::error_code& ec)
        {
            ec = {};
            file_.open(path_, std::ios::out | std::ios::binary | std::ios::trunc);
            if (!file_.is_open())
            {
                ec = boost::system::errc::make_error_code(boost::system::errc::permission_denied);
            }
        }

        void
        put(net::const_buffer const& chunk, boost::system::error_code& ec)
        {
            ec = {};
            file_.write(static_cast<char const*>(chunk.data()), static_cast<std::streamsize>(chunk.size()));
            if (!file_)
            {
                ec = boost::system::errc::make_error_code(boost::system::errc::io_error);
            }
        }

        void
        finish(boost::system::error_code& ec)
        {
            ec = {};
            if (file_.is_open())
            {
                file_.close();
            }
        }

        void
        commit(body_state&)
        {
        }

      private:
        fs::path path_;
        std::ofstream file_;
    };

    /// 不可移动或状态较大的 sink 从请求 arena 分配（与 source.hpp 的 pmr_source_ptr 对称）。
    template <typename T>
    struct pmr_sink_deleter
    {
        std::pmr::memory_resource* arena = nullptr;
        void
        operator()(T* p) const noexcept
        {
            if (!p)
            {
                return;
            }
            std::pmr::polymorphic_allocator<T> alloc { arena ? arena : std::pmr::get_default_resource() };
            std::destroy_at(p);
            alloc.deallocate(p, 1);
        }
    };

    template <typename T>
    using pmr_sink_ptr = std::unique_ptr<T, pmr_sink_deleter<T>>;

    template <typename T>
    struct is_pmr_sink_ptr : std::false_type
    {
    };
    template <typename T>
    struct is_pmr_sink_ptr<pmr_sink_ptr<T>> : std::true_type
    {
    };

    /// 读方向的标签联合：与写方向的 source_variant 对称，静态分派取代虚接口。
    /// 小 sink 内联；json_sink（stream_parser 不可移动）、form_data_sink、file_sink 经 arena 指针持有。
    class sink_variant
    {
      public:
        using variant_type = std::variant<std::monostate,
                                          string_sink,
                                          discard_sink,
                                          form_urlencoded_sink,
                                          pmr_sink_ptr<json_sink>,
                                          pmr_sink_ptr<form_data_sink>,
                                          pmr_sink_ptr<file_sink>>;

        bool
        has_value() const noexcept
        {
            return !std::holds_alternative<std::monostate>(value_);
        }
        explicit
        operator bool() const noexcept
        {
            return has_value();
        }
        void
        reset() noexcept
        {
            value_.emplace<std::monostate>();
        }

        template <typename T, typename... Args>
        void
        emplace(std::pmr::memory_resource* arena, Args&&... args)
        {
            if constexpr (std::is_same_v<T, json_sink> || std::is_same_v<T, form_data_sink>
                          || std::is_same_v<T, file_sink>)
            {
                std::pmr::polymorphic_allocator<T> alloc { arena ? arena : std::pmr::get_default_resource() };
                auto* p = alloc.allocate(1);
                try
                {
                    std::construct_at(p, std::forward<Args>(args)...);
                }
                catch (...)
                {
                    alloc.deallocate(p, 1);
                    throw;
                }
                value_.template emplace<pmr_sink_ptr<T>>(p, pmr_sink_deleter<T> { arena });
            }
            else
            {
                value_.template emplace<T>(std::forward<Args>(args)...);
            }
        }

        void
        init(std::optional<std::uint64_t> const& content_length, boost::system::error_code& ec)
        {
            with([&](auto& s) { s.init(content_length, ec); });
        }

        void
        put(net::const_buffer const& chunk, boost::system::error_code& ec)
        {
            with([&](auto& s) { s.put(chunk, ec); });
        }

        void
        finish(boost::system::error_code& ec)
        {
            with([&](auto& s) { s.finish(ec); });
        }

        void
        commit(body_state& out)
        {
            with([&](auto& s) { s.commit(out); });
        }

        /// 只有 string_sink 支持直读，其余返回空缓冲。
        net::mutable_buffer
        direct_buffer(std::optional<std::uint64_t> const& content_length)
        {
            return std::visit(
                [&](auto& s) -> net::mutable_buffer
                {
                    using T = std::decay_t<decltype(s)>;
                    if constexpr (std::is_same_v<T, string_sink>)
                    {
                        return s.direct_buffer(content_length);
                    }
                    else
                    {
                        return {};
                    }
                },
                value_);
        }

        void
        commit_direct(std::size_t bytes)
        {
            with(
                [&](auto& s)
                {
                    using T = std::decay_t<decltype(s)>;
                    if constexpr (std::is_same_v<T, string_sink>)
                    {
                        s.commit_direct(bytes);
                    }
                });
        }

      private:
        template <typename Fn>
        void
        with(Fn&& fn)
        {
            std::visit(
                [&](auto& s)
                {
                    using T = std::decay_t<decltype(s)>;
                    if constexpr (is_pmr_sink_ptr<T>::value)
                    {
                        fn(*s);
                    }
                    else if constexpr (!std::is_same_v<T, std::monostate>)
                    {
                        fn(s);
                    }
                },
                value_);
        }

        variant_type value_;
    };

    template <typename T, typename... Args>
    sink_variant
    make_sink(std::pmr::memory_resource* arena, Args&&... args)
    {
        sink_variant result;
        result.emplace<T>(arena, std::forward<Args>(args)...);
        return result;
    }

    /// 按 Content-Type 选择默认 sink（读方向的类型分发）。
    inline sink_variant
    make_sink_for(std::string_view content_type,
                  httplib::form_data::param const* params = nullptr,
                  std::pmr::memory_resource* arena = nullptr)
    {
        if (httplib::util::istarts_with(content_type, "multipart/form-data"))
        {
            return make_sink<form_data_sink>(arena,
                                             std::string(content_type),
                                             params ? *params : httplib::form_data::param {});
        }
        if (httplib::util::istarts_with(content_type, "application/json"))
        {
            return make_sink<json_sink>(arena);
        }
        if (httplib::util::istarts_with(content_type, "application/x-www-form-urlencoded"))
        {
            return make_sink<form_urlencoded_sink>(arena);
        }
        return make_sink<string_sink>(arena);
    }

} // namespace httplib::detail
