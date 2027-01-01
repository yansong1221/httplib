#include "body/source.hpp"
#include "http/error.h"
#include "util/pooled_block_resource.hpp"
#include <algorithm>
#include <boost/asio/buffer.hpp>
#include <boost/system/error_code.hpp>
#include <cstdint>
#include <cstring>
#include <fmt/format.h>
#include <limits>
#include <memory>
#include <utility>

namespace httplib::detail
{
    namespace
    {
        /// 64 位非负长度钳到 size_t 可表示范围（原 Beast clamp 的语义）。
        std::size_t
        clamp_to_size(std::int64_t x) noexcept
        {
            if (x <= 0)
            {
                return 0;
            }
            auto const u = static_cast<std::uint64_t>(x);
            return u >= static_cast<std::uint64_t>((std::numeric_limits<std::size_t>::max)())
                       ? (std::numeric_limits<std::size_t>::max)()
                       : static_cast<std::size_t>(u);
        }

        /// 从 pooled_block_resource 取一块精确大小的读缓冲；shared_ptr 控制块走 2 KiB 档，
        /// 缓冲本体按大小落在 2 KiB / 32 KiB / 64 KiB 档，稳态无全局分配。
        std::shared_ptr<char[]>
        make_pooled_buffer(std::size_t n)
        {
            auto& pool = pooled_block_resource::instance();
            constexpr auto align = pooled_block_resource::block_alignment;
            auto* p = static_cast<char*>(pool.allocate(n, align));
            return std::shared_ptr<char[]>(
                p,
                [&pool, n](char* q) noexcept { pool.deallocate(q, n, align); },
                std::pmr::polymorphic_allocator<char>(&pool));
        }
    } // namespace

    // ---- form_data_source ----

    form_data_source::form_data_source(httplib::form_data body)
        : body_(std::make_shared<httplib::form_data>(std::move(body)))
    {
        has_file_fields_ = std::any_of(body_->fields.begin(),
                                       body_->fields.end(),
                                       [](auto const& f) { return f.file_path.has_value(); });
    }

    source_chunk_t
    form_data_source::next(boost::system::error_code& ec)
    {
        ec = {};
        if (field_index_ >= body_->fields.size())
        {
            return std::nullopt;
        }
        if (!buffer_ || buffer_.use_count() > 1)
        {
            buffer_ = std::make_shared<std::string>();
        }
        buffer_->clear();

        auto& field_data = body_->fields[field_index_];
        switch (step_)
        {
            case step::header:
            {
                std::string header = fmt::format("--{}\r\n", body_->boundary);
                header += fmt::format(R"(Content-Disposition: form-data; name="{}")", field_data.name);
                if (!field_data.filename.empty())
                {
                    header += fmt::format(R"(; filename="{}")", field_data.filename);
                }
                header += "\r\n";
                if (!field_data.content_type.empty())
                {
                    header += fmt::format("Content-Type: {}\r\n", field_data.content_type);
                }
                header += "\r\n";
                *buffer_ = std::move(header);

                step_ = step::content;
                return source_chunk { net::const_buffer(buffer_->data(), buffer_->size()), true, buffer_ };
            }
            case step::content:
            {
                if (field_data.file_path)
                {
                    // 文件字段只能经 async_next 读取，避免在事件循环线程上阻塞。
                    ec = boost::system::errc::make_error_code(boost::system::errc::operation_not_supported);
                    return std::nullopt;
                }
                step_ = step::content_end;
                return source_chunk { net::const_buffer(field_data.content.data(), field_data.content.size()),
                                      true,
                                      body_ };
            }
            case step::content_end:
            {
                bool is_eof = field_index_ == body_->fields.size() - 1;
                std::string end("\r\n");
                if (is_eof)
                {
                    end += fmt::format("--{}--\r\n", body_->boundary);
                    step_ = step::eof;
                }
                else
                {
                    step_ = step::header;
                    field_index_++;
                }
                *buffer_ = std::move(end);
                return source_chunk { net::const_buffer(buffer_->data(), buffer_->size()), !is_eof, buffer_ };
            }
            default:
                break;
        }
        return std::nullopt;
    }

    net::awaitable<source_chunk_t>
    form_data_source::async_next(boost::system::error_code& ec)
    {
        ec.clear();
        if (field_index_ >= body_->fields.size())
        {
            co_return std::nullopt;
        }
        if (step_ == step::content && body_->fields[field_index_].file_path)
        {
            co_return co_await next_file_chunk(ec);
        }
        co_return next(ec);
    }

    net::awaitable<source_chunk_t>
    form_data_source::next_file_chunk(boost::system::error_code& ec)
    {
        ec.clear();
        auto& field_data = body_->fields[field_index_];
        if (!reader_)
        {
            reader_ = std::make_unique<file_reader>(*field_data.file_path);
            boost::system::error_code open_ec;
            if (!reader_->open(open_ec))
            {
                reader_.reset();
                ec = boost::system::errc::make_error_code(boost::system::errc::no_such_file_or_directory);
                co_return std::nullopt;
            }
            file_offset_ = 0;
            file_remaining_ = reader_->size();
        }
        if (file_remaining_ == 0)
        {
            reader_.reset();
            step_ = step::content_end;
            co_return next(ec);
        }
        if (!file_buf_ || file_buf_.use_count() > 1)
        {
            file_buf_ = std::make_shared<std::array<char, file_buf_size_>>();
        }
        auto const n
            = static_cast<std::size_t>((std::min)(static_cast<std::uintmax_t>(file_buf_size_), file_remaining_));
        auto const read = co_await reader_->async_read_at(file_offset_, file_buf_->data(), n, ec);
        if (ec)
        {
            reader_.reset();
            co_return std::nullopt;
        }
        if (read == 0)
        {
            reader_.reset();
            ec = httplib::http::error::short_read;
            co_return std::nullopt;
        }
        file_offset_ += read;
        file_remaining_ -= read;
        if (file_remaining_ == 0)
        {
            reader_.reset();
            step_ = step::content_end;
        }
        co_return source_chunk { net::const_buffer(file_buf_->data(), read), true, file_buf_ };
    }

    // ---- file_source ----

    file_source::file_source(file_reader reader,
                             httplib::http::ranges ranges,
                             std::string content_type,
                             std::string boundary,
                             std::optional<std::uint64_t> file_size)
        : reader_(std::move(reader))
        , ranges_(std::move(ranges))
        , content_type_(std::move(content_type))
        , boundary_(std::move(boundary))
    {
        auto const max_size = (std::numeric_limits<std::size_t>::max)();
        auto const raw_size = file_size ? *file_size : reader_.size();
        file_size_ = raw_size > max_size ? max_size : static_cast<std::size_t>(raw_size);

        std::size_t chunk_size = file_size_;
        if (ranges_.size() == 1)
        {
            auto const& range = ranges_.entries().front();
            chunk_size = clamp_to_size(range.second - range.first + 1);
        }
        chunk_size = (std::min)(chunk_size, file_source_chunk_size);
        // 多区间响应把 multipart 头尾也复用同一块缓冲，至少留出一次头部的空间。
        std::size_t const header_reserve = ranges_.size() > 1 ? boundary_.size() + content_type_.size() + 160 : 0;
        buf_size_ = (std::max)(chunk_size, header_reserve);
        if (buf_size_ != 0)
        {
            // 不做零填充；读入多少字节由 read 的返回值决定。
            buf_ = make_pooled_buffer(buf_size_);
        }
    }

    void
    file_source::ensure_buffer()
    {
        if (buf_size_ != 0 && (!buf_ || buf_.use_count() > 1))
        {
            buf_ = make_pooled_buffer(buf_size_);
        }
    }

    net::awaitable<source_chunk_t>
    file_source::async_next(boost::system::error_code& ec)
    {
        ec = {};
        for (;;)
        {
            if (ranges_.size() <= 1)
            {
                httplib::http::ranges::range_type range;
                if (ranges_.empty())
                {
                    range = { 0, static_cast<std::int64_t>(file_size_) };
                }
                else
                {
                    range = ranges_.entries().front();
                    range.second = range.second + 1;
                }

                if (!pos_)
                {
                    pos_ = static_cast<std::uint64_t>(range.first);
                }
                std::size_t const n
                    = (std::min)(buf_size_, clamp_to_size(range.second - static_cast<std::int64_t>(*pos_)));
                if (n == 0)
                {
                    close();
                    co_return std::nullopt;
                }
                ensure_buffer();
                auto const nread = co_await reader_.async_read_at(*pos_, buf_.get(), n, ec);
                if (ec)
                {
                    close();
                    co_return std::nullopt;
                }
                if (nread == 0)
                {
                    ec = httplib::http::error::short_read;
                    close();
                    co_return std::nullopt;
                }
                *pos_ += nread;
                bool const more = *pos_ < static_cast<std::uint64_t>(range.second);
                if (!more)
                {
                    close();
                }
                co_return source_chunk { net::const_buffer(buf_.get(), nread), more, buf_ };
            }

            if (!range_index_)
            {
                range_index_ = 0;
                step_ = step::header;
            }
            if (*range_index_ >= static_cast<int>(ranges_.size()))
            {
                close();
                co_return std::nullopt;
            }
            auto const& range = ranges_.at(static_cast<std::size_t>(*range_index_));
            switch (step_)
            {
                case step::header:
                {
                    std::string header = fmt::format("--{}\r\n", boundary_);
                    header += fmt::format("Content-Type: {}\r\n", content_type_);
                    header += fmt::format("Content-Range: bytes {}-{}/{}\r\n", range.first, range.second, file_size_);
                    header += "\r\n";
                    ensure_buffer();
                    net::buffer_copy(net::buffer(buf_.get(), buf_size_), net::buffer(header));
                    step_ = step::content;
                    pos_ = std::nullopt;
                    co_return source_chunk { net::const_buffer(buf_.get(), header.size()), true, buf_ };
                }
                case step::content:
                {
                    if (!pos_)
                    {
                        pos_ = static_cast<std::uint64_t>(range.first);
                    }
                    std::size_t const n
                        = (std::min)(buf_size_, clamp_to_size(range.second + 1 - static_cast<std::int64_t>(*pos_)));
                    if (n == 0)
                    {
                        step_ = step::content_end;
                        continue;
                    }
                    ensure_buffer();
                    auto const nread = co_await reader_.async_read_at(*pos_, buf_.get(), n, ec);
                    if (ec)
                    {
                        close();
                        co_return std::nullopt;
                    }
                    if (nread == 0)
                    {
                        ec = httplib::http::error::short_read;
                        close();
                        co_return std::nullopt;
                    }
                    *pos_ += nread;
                    co_return source_chunk { net::const_buffer(buf_.get(), nread), true, buf_ };
                }
                case step::content_end:
                {
                    bool is_eof = (*range_index_) == static_cast<int>(ranges_.size()) - 1;
                    std::string end("\r\n");
                    if (is_eof)
                    {
                        end += fmt::format("--{}--\r\n", boundary_);
                        step_ = step::eof;
                        close();
                    }
                    else
                    {
                        step_ = step::header;
                        (*range_index_)++;
                    }
                    ensure_buffer();
                    net::buffer_copy(net::buffer(buf_.get(), buf_size_), net::buffer(end));
                    co_return source_chunk { net::const_buffer(buf_.get(), end.size()), !is_eof, buf_ };
                }
                default:
                    break;
            }
            close();
            co_return std::nullopt;
        }
    }
} // namespace httplib::detail
