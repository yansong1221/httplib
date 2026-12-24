#pragma once
#include "beast_alias.hpp"
#include "body/body_state.hpp"
#include "body/multipart_parser.hpp"
#include "httplib/fs.hpp"
#include <algorithm>
#include <boost/asio/buffer.hpp>
#include <boost/beast/http/error.hpp>
#include <boost/core/ignore_unused.hpp>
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
#include <utility>

namespace httplib::detail
{
    namespace json = boost::json;

    /** 增量字节消费者（读方向的类型层）。

        逐块接收（可能已解压的）body 字节，在 `finish` 时收尾，再由 `commit` 把业务结果写进
        @ref body_state。取代旧 per-type beast reader：不再关心 Content-Encoding 与传输细节。
    */
    class sink
    {
      public:
        virtual ~sink() = default;

        /// 读取开始前配置（如 json 预分配）。content_length 可能为空（chunked）。
        virtual void
        init(std::optional<std::uint64_t> const& content_length, boost::system::error_code& ec)
        {
            boost::ignore_unused(content_length);
            ec = {};
        }

        virtual void put(net::const_buffer const& chunk, boost::system::error_code& ec) = 0;
        virtual void finish(boost::system::error_code& ec) = 0;

        /// 把结果移入 out（file / discard 等无结果时可为空操作）。
        virtual void commit(body_state& out) = 0;

        /// 返回可直接写入的缓冲（明文且已知 Content-Length 时走直读路径，省去 staging
        /// 拷贝）；不支持直读或长度不适用时返回空缓冲。调用方写入后须调用
        /// @ref commit_direct 告知实际写入字节数。
        virtual net::mutable_buffer
        direct_buffer(std::optional<std::uint64_t> const& content_length)
        {
            boost::ignore_unused(content_length);
            return {};
        }

        /// 收尾直读路径，bytes 为实际写入 @ref direct_buffer 的字节数。
        virtual void
        commit_direct(std::size_t bytes)
        {
            boost::ignore_unused(bytes);
        }
    };

    /// sink 的删除器：既支持 make_unique 的普通堆分配，也支持 arena 分配。
    class sink_deleter
    {
      public:
        sink_deleter() = default;

        template <typename T>
        sink_deleter(std::default_delete<T>) noexcept
        {
            destroy_ = [](sink* ptr) { delete static_cast<T*>(ptr); };
        }

        template <typename T>
        static sink_deleter
        from_arena(std::pmr::memory_resource* resource) noexcept
        {
            sink_deleter result;
            result.destroy_and_deallocate_ = [](sink* ptr, std::pmr::memory_resource* res)
            {
                static_cast<T*>(ptr)->~T();
                res->deallocate(ptr, sizeof(T), alignof(T));
            };
            result.resource_ = resource;
            return result;
        }

        void
        operator()(sink* ptr) const noexcept
        {
            if (!ptr)
            {
                return;
            }
            if (destroy_and_deallocate_)
            {
                destroy_and_deallocate_(ptr, resource_);
            }
            else if (destroy_)
            {
                destroy_(ptr);
            }
        }

      private:
        void (*destroy_)(sink*) = nullptr;
        void (*destroy_and_deallocate_)(sink*, std::pmr::memory_resource*) = nullptr;
        std::pmr::memory_resource* resource_ = nullptr;
    };

    using sink_ptr = std::unique_ptr<sink, sink_deleter>;

    /// 原样累积为字符串。
    class string_sink : public sink
    {
      public:
        static constexpr std::uint64_t max_direct_size = 16 * 1024 * 1024;

        void
        init(std::optional<std::uint64_t> const& content_length, boost::system::error_code& ec) override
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
        direct_buffer(std::optional<std::uint64_t> const& content_length) override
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
        commit_direct(std::size_t bytes) override
        {
            buf_.resize(bytes);
        }

        void
        put(net::const_buffer const& chunk, boost::system::error_code& ec) override
        {
            ec = {};
            buf_.append(static_cast<char const*>(chunk.data()), chunk.size());
        }

        void
        finish(boost::system::error_code& ec) override
        {
            ec = {};
        }

        void
        commit(body_state& out) override
        {
            out.set<std::string>(std::move(buf_));
        }

      private:
        std::string buf_;
    };

    /// 丢弃全部字节（空 body / 无需结果时）。
    class discard_sink : public sink
    {
      public:
        void
        put(net::const_buffer const&, boost::system::error_code& ec) override
        {
            ec = {};
        }

        void
        finish(boost::system::error_code& ec) override
        {
            ec = {};
        }

        void
        commit(body_state&) override
        {
        }
    };

    /// 递增解析 JSON（`boost::json::stream_parser`）。
    class json_sink : public sink
    {
      public:
        json_sink()
            : parser_(json::storage_ptr{}, make_parse_options())
        {
        }

        void
        init(std::optional<std::uint64_t> const& content_length, boost::system::error_code& ec) override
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
        put(net::const_buffer const& chunk, boost::system::error_code& ec) override
        {
            ec = {};
            parser_.write(static_cast<char const*>(chunk.data()), chunk.size(), ec);
        }

        void
        finish(boost::system::error_code& ec) override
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
        commit(body_state& out) override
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
    class form_urlencoded_sink : public sink
    {
      public:
        void
        init(std::optional<std::uint64_t> const& content_length, boost::system::error_code& ec) override
        {
            if (content_length)
            {
                buf_.reserve(static_cast<std::size_t>(*content_length));
            }
            ec = {};
        }

        void
        put(net::const_buffer const& chunk, boost::system::error_code& ec) override
        {
            ec = {};
            buf_.append(static_cast<char const*>(chunk.data()), chunk.size());
        }

        void
        finish(boost::system::error_code& ec) override
        {
            ec = {};
            if (!params_.decode(buf_))
            {
                ec = http::error::unexpected_body;
            }
        }

        void
        commit(body_state& out) override
        {
            out.set<httplib::query::params>(std::move(params_));
        }

      private:
        std::string buf_;
        httplib::query::params params_;
    };

    /// 增量解析 multipart/form-data。
    class form_data_sink : public sink
    {
      public:
        form_data_sink(std::string content_type, httplib::form_data::param params = {})
            : parser_(std::move(content_type), std::move(params))
        {
        }

        void
        init(std::optional<std::uint64_t> const&, boost::system::error_code& ec) override
        {
            parser_.reset(ec);
        }

        void
        put(net::const_buffer const& chunk, boost::system::error_code& ec) override
        {
            parser_.put(chunk, ec);
        }

        void
        finish(boost::system::error_code& ec) override
        {
            parser_.finish(ec);
        }

        void
        commit(body_state& out) override
        {
            out.set<httplib::form_data>(parser_.take());
        }

      private:
        multipart_parser parser_;
    };

    /// 把 body 字节写入文件（读方向的 file_body 替代）。
    class file_sink : public sink
    {
      public:
        explicit file_sink(fs::path path) : path_(std::move(path)) {}

        void
        init(std::optional<std::uint64_t> const&, boost::system::error_code& ec) override
        {
            ec = {};
            file_.open(path_, std::ios::out | std::ios::binary | std::ios::trunc);
            if (!file_.is_open())
            {
                ec = boost::system::errc::make_error_code(boost::system::errc::permission_denied);
            }
        }

        void
        put(net::const_buffer const& chunk, boost::system::error_code& ec) override
        {
            ec = {};
            file_.write(static_cast<char const*>(chunk.data()), static_cast<std::streamsize>(chunk.size()));
            if (!file_)
            {
                ec = boost::system::errc::make_error_code(boost::system::errc::io_error);
            }
        }

        void
        finish(boost::system::error_code& ec) override
        {
            ec = {};
            if (file_.is_open())
            {
                file_.close();
            }
        }

        void
        commit(body_state&) override
        {
        }

      private:
        fs::path path_;
        std::ofstream file_;
    };

    /// 从请求 arena 构造 sink；resource 为空时退回普通堆分配。
    template <typename T, typename... Args>
    sink_ptr
    make_sink(std::pmr::memory_resource* resource, Args&&... args)
    {
        if (!resource)
        {
            return std::make_unique<T>(std::forward<Args>(args)...);
        }

        void* storage = resource->allocate(sizeof(T), alignof(T));
        T* object = nullptr;
        try
        {
            object = new (storage) T(std::forward<Args>(args)...);
        }
        catch (...)
        {
            resource->deallocate(storage, sizeof(T), alignof(T));
            throw;
        }

        return sink_ptr(object, sink_deleter::from_arena<T>(resource));
    }

    /// 按 Content-Type 选择默认 sink（读方向的类型分发）。
    inline sink_ptr
    make_sink_for(std::string_view content_type,
                  httplib::form_data::param const* params = nullptr,
                  std::pmr::memory_resource* resource = nullptr)
    {
        if (content_type.starts_with("multipart/form-data"))
        {
            return make_sink<form_data_sink>(
                resource, std::string(content_type), params ? *params : httplib::form_data::param {});
        }
        if (content_type.starts_with("application/json"))
        {
            return make_sink<json_sink>(resource);
        }
        if (content_type.starts_with("application/x-www-form-urlencoded"))
        {
            return make_sink<form_urlencoded_sink>(resource);
        }
        return make_sink<string_sink>(resource);
    }

} // namespace httplib::detail
