#include "body/multipart_parser.hpp"
#include "http/error.h"
#include "httplib/util/misc.hpp"
#include <algorithm>
#include <cctype>
#include <cstddef>
#include <random>
#include <utility>

namespace httplib::detail
{
    using namespace std::string_view_literals;

    namespace
    {
        // 落盘文件名的唯一前缀。客户端给的 filename 只保证请求内唯一：两个并发
        // 请求、乃至同一请求的两个 part 都可能同名，直接按原名落盘会互相覆盖，
        // 还会被先完成的那次请求的清理删掉，于是后一个 handler 读到半个或空文件。
        std::string
        unique_prefix()
        {
            static thread_local std::mt19937_64 gen(std::random_device {}());
            static constexpr std::string_view digits = "0123456789abcdef";
            std::uniform_int_distribution<std::size_t> dist(0, digits.size() - 1);

            std::string prefix(16, '0');
            for (auto& c : prefix)
            {
                c = digits[dist(gen)];
            }
            return prefix;
        }

        // 把 Asio const_buffer 当作借用视图（不拷贝、不持有）。
        std::string_view
        buffer_to_string_view(net::const_buffer const& buffer) noexcept
        {
            return std::string_view(static_cast<char const*>(buffer.data()), buffer.size());
        }

        // 返回 sv 的最长后缀，且该后缀是 a 或 b 的前缀。用于把可能被切开的
        // multipart boundary 分隔符保留在 pending 中，而不是当成正文提交。
        std::size_t
        longest_suffix_prefix(std::string_view sv, std::string_view a, std::string_view b)
        {
            auto const max_len = (std::max)(a.size(), b.size());
            auto const m = (std::min)(sv.size(), max_len);
            for (std::size_t k = m; k >= 1; --k)
            {
                auto const tail = sv.substr(sv.size() - k);
                if (a.size() >= k && a.substr(0, k) == tail)
                {
                    return k;
                }
                if (b.size() >= k && b.substr(0, k) == tail)
                {
                    return k;
                }
            }
            return 0;
        }

        template <typename Fn>
        void
        for_each_content_disposition(std::string_view header, Fn&& fn)
        {
            size_t pos = 0;
            while (pos < header.size())
            {
                size_t eq = header.find('=', pos);
                if (eq == std::string_view::npos)
                {
                    break;
                }

                std::string_view key = header.substr(pos, eq - pos);
                key = util::detail::trim_ascii_space(key);
                pos = eq + 1;

                std::string_view value;
                if (pos < header.size() && header[pos] == '"')
                {
                    pos++;
                    size_t end = pos;
                    bool escape = false;
                    while (end < header.size())
                    {
                        if (header[end] == '\\' && !escape)
                        {
                            escape = true;
                        }
                        else if (header[end] == '"' && !escape)
                        {
                            break;
                        }
                        else
                        {
                            escape = false;
                        }
                        end++;
                    }
                    value = header.substr(pos, end - pos);
                    pos = (end < header.size()) ? end + 1 : end;
                }
                else
                {
                    size_t end = header.find(';', pos);
                    if (end == std::string_view::npos)
                    {
                        end = header.size();
                    }
                    value = header.substr(pos, end - pos);
                    value = util::detail::trim_ascii_space(value);
                    pos = end;
                }

                fn(key, value);

                if (pos < header.size() && header[pos] == ';')
                {
                    pos++;
                }
                while (pos < header.size() && std::isspace(static_cast<unsigned char>(header[pos])))
                {
                    pos++;
                }
            }
        }

        template <typename Fn>
        bool
        for_each_header_field(std::string_view header, boost::system::error_code& ec, Fn&& fn)
        {
            return util::split_visit(header,
                                     "\r\n"sv,
                                     [&](std::string_view line)
                                     {
                                         if (line.empty())
                                         {
                                             return true;
                                         }

                                         auto pos = line.find(":");
                                         if (pos == std::string_view::npos)
                                         {
                                             ec = httplib::http::error::unexpected_body;
                                             return false;
                                         }

                                         auto key = util::detail::trim_ascii_space(line.substr(0, pos));
                                         auto value = util::detail::trim_ascii_space(line.substr(pos + 1));
                                         return fn(key, value);
                                     });
        }
    } // namespace

    multipart_parser::multipart_parser(std::string content_type, httplib::form_data::param params)
        : content_type_(std::move(content_type))
    {
        body_.params = std::move(params);
    }

    void
    multipart_parser::reset(boost::system::error_code& ec)
    {
        ec = {};

        util::split_visit(content_type_,
                          ";"sv,
                          [&](std::string_view part)
                          {
                              auto trimmed_part = util::detail::trim_ascii_space(part);
                              if (!util::istarts_with(trimmed_part, "boundary"))
                              {
                                  return true;
                              }

                              std::string_view boundary_value;
                              int part_count = 0;
                              bool too_many = false;
                              util::split_visit(trimmed_part,
                                                "="sv,
                                                [&](std::string_view boundary_part)
                                                {
                                                    if (part_count == 1)
                                                    {
                                                        boundary_value = boundary_part;
                                                    }
                                                    ++part_count;
                                                    if (part_count > 2)
                                                    {
                                                        too_many = true;
                                                        return false;
                                                    }
                                                    return true;
                                                });
                              if (part_count != 2 || too_many)
                              {
                                  return true;
                              }

                              boundary_ = util::detail::trim_ascii_space(boundary_value);
                              return true;
                          });
        if (boundary_.empty())
        {
            ec = httplib::http::error::bad_field;
        }
        else
        {
            body_.boundary = boundary_;
            boundary_line_ = "--" + boundary_ + "\r\n";
            boundary_line_last_ = "--" + boundary_ + "--\r\n";
            delim_field_ = "\r\n--" + boundary_ + "\r\n";
            delim_final_ = "\r\n--" + boundary_ + "--\r\n";
            pending_.clear();
            combined_.clear();
            field_bytes_ = 0;
            if (file_stream_.is_open())
            {
                file_stream_.close();
            }
        }
    }

    void
    multipart_parser::put(net::const_buffer const& buffers, boost::system::error_code& ec)
    {
        ec = {};
        auto incoming = buffer_to_string_view(buffers);

        std::string_view sv;
        if (pending_.empty())
        {
            sv = incoming;
        }
        else
        {
            combined_.clear();
            combined_.reserve(pending_.size() + incoming.size());
            combined_.append(pending_);
            combined_.append(incoming.data(), incoming.size());
            pending_.clear();
            sv = combined_;
        }

        bool need_more_data = false;

        if (step_ == step::eof)
        {
            if (!sv.empty())
            {
                ec = httplib::http::error::unexpected_body;
            }
            return;
        }

        for (;;)
        {
            if (sv.empty())
            {
                break;
            }
            switch (step_)
            {
                case step::boundary_line:
                {
                    if (sv.size() >= boundary_line_.size() && sv.substr(0, boundary_line_.size()) == boundary_line_)
                    {
                        sv.remove_prefix(boundary_line_.size());
                        step_ = step::boundary_header;
                        continue;
                    }
                    if (sv.size() >= boundary_line_last_.size()
                        && sv.substr(0, boundary_line_last_.size()) == boundary_line_last_)
                    {
                        sv.remove_prefix(boundary_line_last_.size());
                        step_ = step::eof;
                        continue;
                    }
                    if (boundary_line_.starts_with(sv) || boundary_line_last_.starts_with(sv))
                    {
                        need_more_data = true;
                        break;
                    }
                    ec = httplib::http::error::unexpected_body;
                }
                break;
                case step::boundary_header:
                {
                    auto pos = sv.find("\r\n\r\n");
                    if (pos == std::string_view::npos)
                    {
                        need_more_data = true;
                        break;
                    }
                    auto header = sv.substr(0, pos + 4);
                    httplib::form_data::field field_data;
                    bool const fields_ok = for_each_header_field(
                        header,
                        ec,
                        [&](std::string_view name, std::string_view item)
                        {
                            if (util::iequals(name, "Content-Disposition"))
                            {
                                auto value = item;

                                auto semi = value.find(";");
                                if (semi == std::string_view::npos)
                                {
                                    ec = httplib::http::error::unexpected_body;
                                    return false;
                                }
                                if (!util::iequals(util::detail::trim_ascii_space(value.substr(0, semi)), "form-data"))
                                {
                                    ec = httplib::http::error::unexpected_body;
                                    return false;
                                }
                                value.remove_prefix(semi + 1);

                                for_each_content_disposition(value,
                                                             [&](std::string_view key, std::string_view val)
                                                             {
                                                                 if (util::iequals(key, "name"))
                                                                 {
                                                                     field_data.name = val;
                                                                 }
                                                                 else if (util::iequals(key, "filename"))
                                                                 {
                                                                     field_data.filename = val;
                                                                 }
                                                             });
                            }
                            else if (util::iequals(name, "Content-Type"))
                            {
                                field_data.content_type = item;
                            }
                            return true;
                        });
                    if (!fields_ok || ec)
                    {
                        break;
                    }

                    field_data_ = std::move(field_data);
                    field_bytes_ = 0;
                    sv.remove_prefix(pos + 4);
                    step_ = step::boundary_content;
                    continue;
                }
                break;
                case step::boundary_content:
                {
                    auto pos_field = sv.find(delim_field_);
                    auto pos_final = sv.find(delim_final_);
                    std::size_t pos = std::string_view::npos;
                    bool is_final = false;
                    if (pos_field != std::string_view::npos)
                    {
                        if (pos_final == std::string_view::npos || pos_field <= pos_final)
                        {
                            pos = pos_field;
                        }
                        else
                        {
                            pos = pos_final;
                            is_final = true;
                        }
                    }
                    else if (pos_final != std::string_view::npos)
                    {
                        pos = pos_final;
                        is_final = true;
                    }

                    bool save_to_file = !field_data_.filename.empty() && !body_.params.save_dir.empty();
                    auto commit_content = [&](std::string_view data)
                    {
                        // 单个 part 内容上限对文件与普通字段一视同仁：文件可能落盘、
                        // 也可能（save_dir 为空时）缓冲在内存，普通字段总是缓冲在内存。
                        // 若不在这里统一约束，默认配置就能绕过 max_file_size 把整个上传读进内存。
                        field_bytes_ += data.size();
                        if (body_.params.max_file_size && field_bytes_ > body_.params.max_file_size)
                        {
                            abort_file();
                            ec = httplib::http::error::body_limit;
                            return;
                        }
                        if (save_to_file)
                        {
                            write_content(data, ec);
                            return;
                        }
                        field_data_.content.append(data.data(), data.size());
                    };

                    if (pos != std::string_view::npos)
                    {
                        if (pos > 0)
                        {
                            commit_content(sv.substr(0, pos));
                            if (ec)
                            {
                                break;
                            }
                        }
                        if (save_to_file && file_stream_.is_open())
                        {
                            file_stream_.close();
                            field_data_.file_path = current_file_path_;
                        }
                        auto const delim_size = is_final ? delim_final_.size() : delim_field_.size();
                        sv.remove_prefix(pos + delim_size);
                        if (body_.params.max_fields != 0 && body_.fields.size() >= body_.params.max_fields)
                        {
                            ec = httplib::http::error::body_limit;
                            break;
                        }
                        body_.fields.push_back(std::move(field_data_));
                        step_ = is_final ? step::eof : step::boundary_header;
                        continue;
                    }

                    auto keep = longest_suffix_prefix(sv, delim_field_, delim_final_);
                    auto emit_size = sv.size() - keep;
                    if (emit_size > 0)
                    {
                        commit_content(sv.substr(0, emit_size));
                        if (ec)
                        {
                            break;
                        }
                    }
                    sv.remove_prefix(emit_size);
                    if (keep > 0)
                    {
                        need_more_data = true;
                    }
                }
                break;
                default:
                    break;
            }
            break;
        }

        if (step_ == step::eof && !sv.empty())
        {
            ec = httplib::http::error::unexpected_body;
        }
        if (ec)
        {
            return;
        }
        if (need_more_data)
        {
            pending_.assign(sv);
        }
    }

    void
    multipart_parser::finish(boost::system::error_code& ec)
    {
        ec.clear();
        if (file_stream_.is_open())
        {
            file_stream_.close();
        }
        if (step_ != step::eof)
        {
            ec = httplib::http::error::partial_message;
        }
    }

    void
    multipart_parser::write_content(std::string_view data, boost::system::error_code& ec)
    {
        if (!file_stream_.is_open())
        {
            auto safe_name = field_data_.filename.empty()
                                 ? "upload"
                                 : std::string(fs::path(field_data_.filename).filename().string());
            if (safe_name.empty() || safe_name == "." || safe_name == "..")
            {
                safe_name = "upload";
            }
            auto candidate = body_.params.save_dir / (unique_prefix() + "_" + safe_name);
            auto canonical_dir = fs::weakly_canonical(body_.params.save_dir);
            auto canonical_file = fs::weakly_canonical(candidate);
            if (canonical_file.string().rfind(canonical_dir.string(), 0) != 0)
            {
                ec = httplib::http::error::body_limit;
                return;
            }
            current_file_path_ = candidate;
            file_stream_.open(current_file_path_, std::ios::out | std::ios::binary | std::ios::trunc);
        }
        file_stream_.write(data.data(), static_cast<std::streamsize>(data.size()));
    }

    void
    multipart_parser::abort_file()
    {
        if (file_stream_.is_open())
        {
            file_stream_.close();
            std::error_code rm_ec;
            fs::remove(current_file_path_, rm_ec);
        }
    }

} // namespace httplib::detail