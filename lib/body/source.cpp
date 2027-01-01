#include "body/source.hpp"
#include "http/error.h"
#include <algorithm>
#include <fmt/format.h>
#include <limits>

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
    } // namespace

    // ---- form_data_source ----

    form_data_source::form_data_source(httplib::form_data body)
        : body_(std::make_shared<httplib::form_data>(std::move(body)))
    {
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
                    if (!file_stream_.is_open())
                    {
                        file_stream_.open(*field_data.file_path, std::ios::in | std::ios::binary);
                        if (!file_stream_.is_open())
                        {
                            ec = boost::system::errc::make_error_code(boost::system::errc::no_such_file_or_directory);
                            return std::nullopt;
                        }
                        std::error_code fs_ec;
                        file_remaining_ = fs::file_size(*field_data.file_path, fs_ec);
                        if (fs_ec)
                        {
                            file_stream_.close();
                            ec = fs_ec;
                            return std::nullopt;
                        }
                    }
                    if (file_remaining_ == 0)
                    {
                        file_stream_.close();
                        step_ = step::content_end;
                        return next(ec);
                    }
                    if (!file_buf_ || file_buf_.use_count() > 1)
                    {
                        file_buf_ = std::make_shared<std::array<char, file_buf_size_>>();
                    }
                    auto n = (std::min)(static_cast<std::uintmax_t>(file_buf_size_), file_remaining_);
                    file_stream_.read(file_buf_->data(), static_cast<std::streamsize>(n));
                    auto read = static_cast<std::uintmax_t>(file_stream_.gcount());
                    file_remaining_ -= read;
                    if (file_remaining_ == 0)
                    {
                        file_stream_.close();
                        step_ = step::content_end;
                    }
                    return source_chunk { net::const_buffer(file_buf_->data(), read), true, file_buf_ };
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

    // ---- file_source ----

    file_source::file_source(std::ifstream file,
                             httplib::http::ranges ranges,
                             std::string content_type,
                             std::string boundary,
                             std::optional<std::uint64_t> file_size)
        : file_(std::move(file))
        , ranges_(std::move(ranges))
        , content_type_(std::move(content_type))
        , boundary_(std::move(boundary))
    {
        if (file_size)
        {
            auto const max_size = (std::numeric_limits<std::size_t>::max)();
            file_size_ = *file_size > max_size ? max_size : static_cast<std::size_t>(*file_size);
        }
        else
        {
            file_.seekg(0, std::ios::end);
            auto const end = file_.tellg();
            file_size_ = end > 0 ? static_cast<std::size_t>(end) : 0;
            file_.seekg(0, std::ios::beg);
        }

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
            // new char[n] 默认初始化，不做零填充；读入多少字节由 read() 的返回值决定。
            buf_ = std::shared_ptr<char[]>(new char[buf_size_]);
        }
    }

    void
    file_source::ensure_buffer()
    {
        if (buf_size_ != 0 && (!buf_ || buf_.use_count() > 1))
        {
            buf_ = std::shared_ptr<char[]>(new char[buf_size_]);
        }
    }

    std::size_t
    file_source::read(char* dest, std::size_t n)
    {
        file_.read(dest, static_cast<std::streamsize>(n));
        return static_cast<std::size_t>(file_.gcount());
    }

    source_chunk_t
    file_source::next(boost::system::error_code& ec)
    {
        ec = {};

        if (ranges_.size() == 1 || ranges_.empty())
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
                file_.seekg(range.first);
            }
            std::size_t const n = (std::min)(buf_size_, clamp_to_size(range.second - static_cast<std::int64_t>(*pos_)));
            if (n == 0)
            {
                ec = {};
                close();
                return std::nullopt;
            }
            ensure_buffer();
            auto const nread = read(buf_.get(), n);
            if (nread == 0)
            {
                ec = httplib::http::error::short_read;
                close();
                return std::nullopt;
            }
            *pos_ += nread;
            bool const more = *pos_ < static_cast<std::uint64_t>(range.second);
            if (!more)
            {
                close();
            }
            return source_chunk { net::const_buffer(buf_.get(), nread), more, buf_ };
        }

        if (!range_index_)
        {
            range_index_ = 0;
            step_ = step::header;
        }

        if (*range_index_ >= static_cast<int>(ranges_.size()))
        {
            ec = {};
            close();
            return std::nullopt;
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
                return source_chunk { net::const_buffer(buf_.get(), header.size()), true, buf_ };
            }
            case step::content:
            {
                if (!pos_)
                {
                    pos_ = static_cast<std::uint64_t>(range.first);
                    file_.seekg(range.first);
                }
                std::size_t const n
                    = (std::min)(buf_size_, clamp_to_size(range.second - static_cast<std::int64_t>(*pos_)));
                if (n == 0)
                {
                    step_ = step::content_end;
                    return next(ec);
                }
                ensure_buffer();
                auto const nread = read(buf_.get(), n);
                if (nread == 0)
                {
                    ec = httplib::http::error::short_read;
                    close();
                    return std::nullopt;
                }
                *pos_ += nread;
                return source_chunk { net::const_buffer(buf_.get(), nread), true, buf_ };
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
                return source_chunk { net::const_buffer(buf_.get(), end.size()), !is_eof, buf_ };
            }
            default:
                break;
        }
        close();
        return std::nullopt;
    }

} // namespace httplib::detail
