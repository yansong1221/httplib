#pragma once
#include "http/ranges.hpp"
#include "httplib/forward.hpp"
#include "httplib/http/form_data.hpp"
#include "httplib/query/params.hpp"
#include <array>
#include <boost/asio/buffer.hpp>
#include <boost/json/serializer.hpp>
#include <boost/json/value.hpp>
#include <cstddef>
#include <cstdint>
#include <fstream>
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
        explicit string_source(std::string data) : data_(std::make_shared<std::string>(std::move(data))) {}

        source_chunk_t
        next(boost::system::error_code& ec)
        {
            ec = {};
            if (done_)
            {
                return std::nullopt;
            }
            done_ = true;
            return source_chunk { net::buffer(*data_), false, data_ };
        }

        std::optional<std::uint64_t>
        content_length() const
        {
            return data_->size();
        }

      private:
        std::shared_ptr<std::string> data_;
        bool done_ = false;
    };

    /// 递增序列化 JSON（`boost::json::serializer`）。
    class json_source
    {
      public:
        explicit json_source(boost::json::value value) : value_(std::move(value)) { serializer_.reset(&value_); }

        source_chunk_t
        next(boost::system::error_code& ec)
        {
            ec = {};
            // serializer::read 的前置条件是 done() == false，不能再对它调用。
            if (done_)
            {
                return std::nullopt;
            }
            if (!buffer_ || buffer_.use_count() > 1)
            {
                buffer_ = std::make_shared<std::array<char, 32768>>();
            }
            auto len = serializer_.read(buffer_->data(), buffer_->size());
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

      private:
        boost::json::value value_;
        json::serializer serializer_;
        std::shared_ptr<std::array<char, 32768>> buffer_;
        bool done_ = false;
    };

    /// 单块 urlencoded 字符串，一次产出（内部持有编码结果）。
    class query_params_source
    {
      public:
        explicit query_params_source(httplib::query::params value)
            : buffer_(std::make_shared<std::string>(value.encoded()))
        {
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
            return source_chunk { net::buffer(*buffer_), false, buffer_ };
        }

        std::optional<std::uint64_t>
        content_length() const
        {
            return buffer_->size();
        }

      private:
        std::shared_ptr<std::string> buffer_;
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

    /// 递增构建 multipart/form-data（字段 + 文件流），自持 form_data。
    class form_data_source
    {
      public:
        explicit form_data_source(httplib::form_data body);

        source_chunk_t next(boost::system::error_code& ec);

        std::optional<std::uint64_t>
        content_length() const
        {
            return std::nullopt;
        }

      private:
        std::shared_ptr<httplib::form_data> body_;
        std::size_t field_index_ = 0;
        std::shared_ptr<std::string> buffer_;

        std::ifstream file_stream_;
        std::uintmax_t file_remaining_ = 0;
        static constexpr std::size_t file_buf_size_ = 8192;
        std::shared_ptr<std::array<char, file_buf_size_>> file_buf_;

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
        /// @param file_size 调用方已知的文件大小时传入，跳过构造时的两次 seek；
        ///        未知时留空，由构造函数自行定位到文件末尾测得大小。
        file_source(std::ifstream file,
                    httplib::http::ranges ranges,
                    std::string content_type,
                    std::string boundary,
                    std::optional<std::uint64_t> file_size = std::nullopt);

        std::optional<std::uint64_t>
        content_length() const
        {
            if (!file_.is_open())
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

        source_chunk_t next(boost::system::error_code& ec);

        /// 读完或出错后立即释放底层文件句柄（Windows 下别让复用槽位继续锁住文件）。
        void
        close()
        {
            if (file_.is_open())
            {
                file_.close();
            }
        }

      private:
        std::size_t read(char* dest, std::size_t n);
        void ensure_buffer();

        std::ifstream file_;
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

        // 读缓冲按实际响应长度精确分配（上限 file_source_chunk_size），不零初始化。
        // 由 file_source 自己管理生命周期：若随对象一起从 request arena 分配，
        // 长连接上每次请求都会在单调 arena 里留下一个 64KiB 块，直到 512 次请求才回收。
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
        void
        reset() noexcept
        {
            value_.emplace<std::monostate>();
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
