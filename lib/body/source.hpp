#pragma once
#include "body/file_io.hpp"
#include "http/ranges.hpp"
#include "httplib/forward.hpp"
#include "httplib/http/form_data.hpp"
#include "httplib/query/params.hpp"
#include "util/pooled_block_resource.hpp"
#include <array>
#include <boost/asio/awaitable.hpp>
#include <boost/asio/buffer.hpp>
#include <boost/json/serializer.hpp>
#include <boost/json/value.hpp>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <memory_resource>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace httplib::detail
{
    namespace json = boost::json;

    /// 增量字节生产者产出的一个块：`data` 为本段字节，`more == true` 表示后面还有块，
    /// `keep_alive` 持有该段底层存储的租约（可空表示借用、由调用方同步消费）。
    /// 各具体 source 非虚，由 @ref source_variant 标签联合分派；压缩与传输由 body_writer 负责。
    struct source_chunk
    {
        net::const_buffer data;
        bool more = false;
        std::shared_ptr<void> keep_alive;
    };

    using source_chunk_t = std::optional<source_chunk>;

    /// 单块字符串，一次产出。
    class string_source
    {
      public:
        explicit string_source(std::string data) : data_(std::move(data)) {}

        /// 连接级复用：原地覆盖内容并保留缓冲容量，长连接的同尺寸响应零分配。
        void
        assign(std::string_view data)
        {
            data_.assign(data.data(), data.size());
            done_ = false;
        }

        source_chunk_t
        next(boost::system::error_code& ec)
        {
            ec = {};
            if (done_)
            {
                return std::nullopt;
            }
            done_ = true;
            // 单块数据由 source 自身持有且在整消息写完成前一直存活，无需租约。
            return source_chunk { net::buffer(data_), false, {} };
        }

        std::optional<std::uint64_t>
        content_length() const
        {
            return data_.size();
        }

      private:
        std::string data_;
        bool done_ = false;
    };

    /// JSON 增量序列化的单块缓冲；用户提供空构造函数以避免 32 KiB 值初始化清零。
    struct json_serializer_buffer
    {
        static constexpr std::size_t capacity = 32768;
        char data[capacity];
        json_serializer_buffer() noexcept {}
    };

    static_assert(sizeof(json_serializer_buffer) + 256 <= pooled_block_resource::medium_block_size);

    /// 复用 pooled_block_resource 的大块档：缓冲与 shared_ptr 控制块一次分配、按线程复用。
    inline std::shared_ptr<json_serializer_buffer>
    acquire_json_buffer()
    {
        return std::allocate_shared<json_serializer_buffer>(
            std::pmr::polymorphic_allocator<json_serializer_buffer>(&pooled_block_resource::instance()));
    }

    /// 递增序列化 JSON（`boost::json::serializer`）。
    class json_source
    {
      public:
        explicit json_source(boost::json::value value) : value_(std::move(value)) { serializer_.reset(&value_); }

        source_chunk_t
        next(boost::system::error_code& ec)
        {
            ec = {};
            // 预序列化回退时已提前读出的首块优先吐出，保证序列化器状态不回退。
            if (pending_)
            {
                auto chunk = std::move(*pending_);
                pending_.reset();
                return chunk;
            }
            // serializer::read 的前置条件是 done() == false，不能再对它调用。
            if (done_)
            {
                return std::nullopt;
            }
            // 上一段仍被写队列持有时另取一块，避免覆盖在途字节。
            if (!buffer_ || buffer_.use_count() > 1)
            {
                buffer_ = acquire_json_buffer();
            }
            auto len = serializer_.read(buffer_->data, json_serializer_buffer::capacity);
            done_ = serializer_.done();
            if (len.size() == 0)
            {
                return std::nullopt;
            }
            return source_chunk { net::const_buffer(len.data(), len.size()), !done_, buffer_ };
        }

        std::optional<std::uint64_t>
        content_length() const
        {
            return std::nullopt;
        }

        /// 把预读但未采用的首块放回，下一次 next() 先返回它。
        void
        prepend(source_chunk chunk)
        {
            pending_ = std::move(chunk);
        }

      private:
        boost::json::value value_;
        json::serializer serializer_;
        std::shared_ptr<json_serializer_buffer> buffer_;
        source_chunk_t pending_;
        bool done_ = false;
    };

    /// 单块 urlencoded 字符串，一次产出（内部持有编码结果）。
    class query_params_source
    {
      public:
        explicit query_params_source(httplib::query::params value) : buffer_(value.encoded()) {}

        source_chunk_t
        next(boost::system::error_code& ec)
        {
            ec = {};
            if (done_)
            {
                return std::nullopt;
            }
            done_ = true;
            // 单块数据由 source 自身持有且在整消息写完成前一直存活，无需租约。
            return source_chunk { net::buffer(buffer_), false, {} };
        }

        std::optional<std::uint64_t>
        content_length() const
        {
            return buffer_.size();
        }

      private:
        std::string buffer_;
        bool done_ = false;
    };

    /// 无内容。
    class empty_source
    {
      public:
        source_chunk_t
        next(boost::system::error_code& ec)
        {
            ec = {};
            return std::nullopt;
        }

        std::optional<std::uint64_t>
        content_length() const
        {
            return 0;
        }
    };

    /// 递增构建 multipart/form-data（字段 + 文件），自持 form_data。
    class form_data_source
    {
      public:
        explicit form_data_source(httplib::form_data body);

        source_chunk_t next(boost::system::error_code& ec);

        /// 异步取下一块：文件字段经 @ref file_reader 读取，其余字段直接复用 @ref next。
        net::awaitable<source_chunk_t> async_next(boost::system::error_code& ec);

        /// @return 是否含有需要读文件（无法走同步快路径）的字段。
        bool
        has_file_fields() const noexcept
        {
            return has_file_fields_;
        }

        std::optional<std::uint64_t>
        content_length() const
        {
            return std::nullopt;
        }

      private:
        net::awaitable<source_chunk_t> next_file_chunk(boost::system::error_code& ec);

        std::shared_ptr<httplib::form_data> body_;
        std::size_t field_index_ = 0;
        std::shared_ptr<std::string> buffer_;

        std::unique_ptr<file_reader> reader_;
        std::uintmax_t file_offset_ = 0;
        std::uintmax_t file_remaining_ = 0;
        static constexpr std::size_t file_buf_size_ = 8192;
        std::shared_ptr<std::array<char, file_buf_size_>> file_buf_;
        bool has_file_fields_ = false;

        enum class step
        {
            header,
            content,
            content_end,
            eof
        };
        step step_ = step::header;
    };

    /// file_source 单次读取块大小；小文件可一次 next() 产出全部内容，该值略小于
    /// write_batch 的单批字节上限。
    inline constexpr std::size_t file_source_chunk_size = 65535;

    /// 从文件（单区间 / 多区间 multipart/byteranges）流式产出字节。
    class file_source
    {
      public:
        /// @param reader  已打开的文件读取器，所有权转入本对象。
        /// @param file_size 调用方已知的文件大小时传入；未知时取 @ref file_reader::size。
        file_source(file_reader reader,
                    httplib::http::ranges ranges,
                    std::string content_type,
                    std::string boundary,
                    std::optional<std::uint64_t> file_size = std::nullopt);

        std::optional<std::uint64_t>
        content_length() const
        {
            if (!reader_.is_open())
            {
                return std::nullopt;
            }
            if (ranges_.empty())
            {
                return static_cast<std::uint64_t>(file_size_);
            }
            if (ranges_.size() == 1)
            {
                auto const& range = ranges_.front();
                return static_cast<std::uint64_t>(range.second - range.first + 1);
            }
            // multipart/byteranges：帧开销未计入，交由 chunked。
            return std::nullopt;
        }

        /// 异步取下一块：按绝对偏移读取文件，状态机单一路径。
        net::awaitable<source_chunk_t> async_next(boost::system::error_code& ec);

        /// 读完或出错后立即释放底层文件句柄（Windows 下别让复用槽位继续锁住文件）。
        void
        close() noexcept
        {
            reader_.close();
        }

      private:
        void ensure_buffer();

        file_reader reader_;
        std::size_t file_size_ = 0;
        httplib::http::ranges ranges_;
        std::string content_type_;
        std::string boundary_;

        std::optional<int> range_index_;
        std::optional<std::uint64_t> pos_;

        enum class step
        {
            header,
            content,
            content_end,
            eof
        };
        step step_ = step::header;

        // 读缓冲按实际响应长度从 pooled_block_resource 精确分配（上限
        // file_source_chunk_size），不零初始化；不放入 512 请求才复位的 request arena。
        // 以 shared_ptr 持有：上一段仍被协议写队列持有时，下一段换新缓冲而不是覆盖它。
        std::shared_ptr<char[]> buf_;
        std::size_t buf_size_ = 0;
    };

    /// body_writer 持有的内容 source（标签联合代替 shared_ptr<source> 虚多态）。
    ///
    /// 热路径的 monostate / empty_source / string_source / query_params_source 直接内联在
    /// 联合中，无虚表、无单独分配；json_source（32KiB 缓冲）、form_data_source 与
    /// file_source（64KiB 缓冲）用 unique_ptr 持有，避免撑大每个 response 对象。
    template <typename T>
    struct pmr_source_deleter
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
    using pmr_source_ptr = std::unique_ptr<T, pmr_source_deleter<T>>;

    template <typename T>
    struct is_pmr_source_ptr : std::false_type
    {
    };
    template <typename T>
    struct is_pmr_source_ptr<pmr_source_ptr<T>> : std::true_type
    {
    };

    class source_variant
    {
      public:
        using variant_type = std::variant<std::monostate,
                                          empty_source,
                                          string_source,
                                          query_params_source,
                                          pmr_source_ptr<json_source>,
                                          pmr_source_ptr<form_data_source>,
                                          pmr_source_ptr<file_source>>;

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
        bool
        requires_async_io() const noexcept
        {
            if (std::holds_alternative<pmr_source_ptr<file_source>>(value_))
            {
                return true;
            }
            if (auto const* p = std::get_if<pmr_source_ptr<form_data_source>>(&value_))
            {
                return *p && (*p)->has_file_fields();
            }
            return false;
        }
        void
        reset() noexcept
        {
            value_.emplace<std::monostate>();
        }

        /// 若当前持有 string_source，返回可变指针供连接级原地复用。
        string_source*
        get_if_string() noexcept
        {
            return std::get_if<string_source>(&value_);
        }

        /// 是否支持先同步预取首块（长度未知但纯内存，目前仅 json_source）。
        bool
        can_prefetch_single_chunk() const noexcept
        {
            auto const* p = std::get_if<pmr_source_ptr<json_source>>(&value_);
            return p && *p;
        }

        /// 把预取但未采用的首块放回 source。
        void
        prepend_chunk(source_chunk chunk)
        {
            if (auto* p = std::get_if<pmr_source_ptr<json_source>>(&value_))
            {
                if (*p)
                {
                    (*p)->prepend(std::move(chunk));
                }
            }
        }

        template <typename T, typename... Args>
        void
        emplace(std::pmr::memory_resource* arena, Args&&... args)
        {
            if constexpr (std::is_same_v<T, json_source> || std::is_same_v<T, form_data_source>
                          || std::is_same_v<T, file_source>)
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
                value_.template emplace<pmr_source_ptr<T>>(p, pmr_source_deleter<T> { arena });
            }
            else
            {
                value_.template emplace<T>(std::forward<Args>(args)...);
            }
        }

        /// 同步取下一块：只用于纯内存 source。文件读取（file_source、带文件字段的
        /// form_data_source）必须走 @ref async_next。
        source_chunk_t
        next(boost::system::error_code& ec)
        {
            return std::visit(
                [&](auto& s) -> source_chunk_t
                {
                    using T = std::decay_t<decltype(s)>;
                    if constexpr (std::is_same_v<T, std::monostate>)
                    {
                        ec = {};
                        return std::nullopt;
                    }
                    else if constexpr (std::is_same_v<T, pmr_source_ptr<file_source>>)
                    {
                        ec = boost::system::errc::make_error_code(boost::system::errc::operation_not_supported);
                        return std::nullopt;
                    }
                    else if constexpr (is_pmr_source_ptr<T>::value)
                    {
                        if (!s)
                        {
                            ec = {};
                            return std::nullopt;
                        }
                        return s->next(ec);
                    }
                    else
                    {
                        return s.next(ec);
                    }
                },
                value_);
        }

        /// 异步取下一块：文件 source 走原生异步读，其余 source 走同步路径。
        /// 调用期间本对象须保持存活（由 body_writer 的写协程保证）。
        net::awaitable<source_chunk_t>
        async_next(boost::system::error_code& ec)
        {
            if (auto* p = std::get_if<pmr_source_ptr<file_source>>(&value_))
            {
                if (!*p)
                {
                    ec = {};
                    co_return std::nullopt;
                }
                co_return co_await (*p)->async_next(ec);
            }
            if (auto* p = std::get_if<pmr_source_ptr<form_data_source>>(&value_))
            {
                if (!*p)
                {
                    ec = {};
                    co_return std::nullopt;
                }
                co_return co_await (*p)->async_next(ec);
            }
            co_return next(ec);
        }

        std::optional<std::uint64_t>
        content_length() const
        {
            return std::visit(
                [](auto const& s) -> std::optional<std::uint64_t>
                {
                    using T = std::decay_t<decltype(s)>;
                    if constexpr (std::is_same_v<T, std::monostate>)
                    {
                        return std::nullopt;
                    }
                    else if constexpr (is_pmr_source_ptr<T>::value)
                    {
                        return s ? s->content_length() : std::nullopt;
                    }
                    else
                    {
                        return s.content_length();
                    }
                },
                value_);
        }

      private:
        variant_type value_;
    };

} // namespace httplib::detail
