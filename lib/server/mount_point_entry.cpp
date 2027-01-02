#include "httplib/server/mount_point_entry.hpp"
#include "html/html.h"
#include "http/accept_content.hpp"
#include "httplib/server/request.hpp"
#include "httplib/server/response.hpp"
#include "httplib/util/string_util.hpp"
#include "path_segments.hpp"
#include "request_impl.hpp"
#include "response_impl.hpp"
#include "util/file_stat.hpp"
#include "util/mime_types.hpp"
#include <optional>
#include <span>

namespace httplib::server
{

    struct mount_point_entry::impl
    {
        std::string mount_point;
        fs::path base_dir;
        std::vector<std::string> mount_segments;
        bool enabled_directory = true;
        mount_point_entry::dir_format_type directory_type = mount_point_entry::dir_format_type::json;
        std::vector<std::string> default_document_name = { "index.html", "index.htm" };
        bool precompressed = false;
        /// 挂载根的规范化路径，注册时计算一次；每请求只规范化目标路径再与它比对。
        fs::path::string_type canonical_base;
    };

    namespace detail
    {
        /// mount point 的段按注册 key 的规则归一：只去掉首尾 '/'，段内空格原样保留。
        /// "/" 与空串都表示根，返回空段列表。
        inline std::vector<std::string>
        split_mount_point(std::string_view mount_point)
        {
            while (!mount_point.empty() && mount_point.front() == '/')
            {
                mount_point.remove_prefix(1);
            }
            while (!mount_point.empty() && mount_point.back() == '/')
            {
                mount_point.remove_suffix(1);
            }
            if (mount_point.empty())
            {
                return {};
            }

            auto raw = split_path_segments(mount_point);
            std::vector<std::string> out;
            out.reserve(raw.size());
            for (auto seg : raw)
            {
                out.emplace_back(seg);
            }
            return out;
        }

        /// 目录下是否存在任一默认文档。用于判断补尾斜杠后是否还有内容可服务：
        /// 关闭目录列表且没有默认文档时，301 之后必然 403，应直接返回 403。
        inline bool
        has_default_document(fs::path const& dir, std::vector<std::string> const& names)
        {
            std::error_code ec;
            for (auto const& name : names)
            {
                if (fs::is_regular_file(dir / name, ec))
                {
                    return true;
                }
            }
            return false;
        }

        inline bool
        path_within_base(fs::path::string_type const& resolved, fs::path::string_type const& base)
        {
            if (resolved.size() < base.size())
            {
                return false;
            }
            if (resolved.size() == base.size())
            {
                return resolved == base;
            }
            if (resolved[base.size()] == fs::path::preferred_separator)
            {
                return true;
            }
            // 尾带分隔符的根路径（如驱动器根 `C:\`），其下任意路径均在界内
            return !base.empty() && base.back() == fs::path::preferred_separator && resolved.rfind(base, 0) == 0;
        }

        /// 路径规范化后是否仍在挂载根内。存在路径调 canonical（一次 realpath）走快路径；
        /// 不存在的路径回退 weakly_canonical 以保留原有的存在性与越界判定语义。
        inline bool
        is_within(fs::path const& path, fs::path::string_type const& canonical_base, std::error_code& ec)
        {
            auto canonical_path = fs::canonical(path, ec);
            if (ec)
            {
                ec.clear();
                canonical_path = fs::weakly_canonical(path, ec);
                if (ec)
                {
                    return false;
                }
            }
            return path_within_base(canonical_path.native(), canonical_base);
        }

        /// 在响应上追加 Vary: Accept-Encoding（按逗号 token 大小写不敏感判重）。
        inline void
        append_vary_accept_encoding(response& res)
        {
            auto existing = res[httplib::http::field::vary];
            if (existing.empty())
            {
                res.set(httplib::http::field::vary, "Accept-Encoding");
                return;
            }
            bool present = false;
            httplib::util::split_visit(existing,
                                       ",",
                                       [&](std::string_view token)
                                       {
                                           if (httplib::util::iequals(token, "Accept-Encoding"))
                                           {
                                               present = true;
                                               return false;
                                           }
                                           return true;
                                       });
            if (present)
            {
                return;
            }
            std::string value(existing);
            value.append(", Accept-Encoding");
            res.set(httplib::http::field::vary, value);
        }

        struct precompressed_variant
        {
            fs::path path;
            std::string_view encoding;
        };

        /// 候选变体是否为挂载根内的普通文件。非符号链接直接由 stat 结果判定
        /// （父目录已随原始文件规范化并在挂载根内）；符号链接才解析目标再校验是否越界。
        inline bool
        variant_is_regular_inside(fs::path const& candidate, fs::path::string_type const& canonical_base)
        {
            std::error_code ec;
            auto const st = fs::symlink_status(candidate, ec);
            if (ec)
            {
                return false;
            }
            if (fs::is_regular_file(st))
            {
                return true;
            }
            if (!fs::is_symlink(st))
            {
                return false;
            }
            auto const target = fs::canonical(candidate, ec);
            if (ec)
            {
                return false;
            }
            auto const target_st = fs::status(target, ec);
            if (ec || !fs::is_regular_file(target_st))
            {
                return false;
            }
            return path_within_base(target.native(), canonical_base);
        }

        /// 在原始文件旁的 `.br` / `.gz` 兄弟文件中按 Accept-Encoding 选择一个。
        /// 没有可用变体或客户端不接受任何变体时返回 nullopt；只要存在变体就追加
        /// Vary: Accept-Encoding（原始表示同样需要缓存按编码区分）。
        inline std::optional<precompressed_variant>
        select_precompressed_variant(std::string_view accept_encoding,
                                     fs::path const& original_path,
                                     fs::path::string_type const& canonical_base,
                                     response& res)
        {
            static constexpr std::string_view encodings[] = { "br", "gzip" };
            static constexpr std::string_view suffixes[] = { ".br", ".gz" };

            std::optional<fs::path> candidate_paths[2];
            bool checked[2] = { false, false };
            bool present[2] = { false, false };
            auto ensure = [&](std::size_t i) -> bool
            {
                if (!checked[i])
                {
                    checked[i] = true;
                    fs::path candidate = original_path;
                    candidate += suffixes[i];
                    if (variant_is_regular_inside(candidate, canonical_base))
                    {
                        present[i] = true;
                        candidate_paths[i] = std::move(candidate);
                    }
                }
                return present[i];
            };
            auto make_variant
                = [&](std::size_t i) { return precompressed_variant { std::move(*candidate_paths[i]), encodings[i] }; };

            // 先按请求头挑出首选的编码名（不看磁盘），存在才检查文件；命中时只做一次 stat。
            std::size_t first = 2;
            if (!accept_encoding.empty())
            {
                std::string_view const all[] = { encodings[0], encodings[1] };
                auto const selected
                    = httplib::http::encoding_content::select_encoding(accept_encoding,
                                                                       std::span<std::string_view const>(all));
                if (!selected.empty())
                {
                    first = httplib::util::iequals(selected, encodings[0]) ? 0 : 1;
                }
            }

            if (first != 2)
            {
                if (ensure(first))
                {
                    append_vary_accept_encoding(res);
                    return make_variant(first);
                }
                std::string_view const other[] = { encodings[1 - first] };
                if (!httplib::http::encoding_content::select_encoding(accept_encoding,
                                                                      std::span<std::string_view const>(other))
                         .empty()
                    && ensure(1 - first))
                {
                    append_vary_accept_encoding(res);
                    return make_variant(1 - first);
                }
            }

            // 未命中可发送的变体：仍要按“是否存在任意变体”决定是否附加 Vary。
            if (ensure(0) || ensure(1))
            {
                append_vary_accept_encoding(res);
            }
            return std::nullopt;
        }

    } // namespace detail

    mount_point_entry::mount_point_entry(std::string const& mount_point, fs::path const& base_dir)
        : impl_(std::make_unique<impl>(mount_point, base_dir))
    {
        impl_->mount_segments = detail::split_mount_point(impl_->mount_point);
        std::error_code ec;
        auto canonical = fs::weakly_canonical(impl_->base_dir, ec);
        impl_->canonical_base = (ec ? impl_->base_dir : canonical).native();
    }
    mount_point_entry::mount_point_entry(mount_point_entry const& other) : impl_(std::make_unique<impl>(*other.impl_))
    {
    }
    mount_point_entry::mount_point_entry(mount_point_entry&&) noexcept = default;
    mount_point_entry::~mount_point_entry() = default;
    mount_point_entry&
    mount_point_entry::operator=(mount_point_entry const& other)
    {
        if (this != &other)
        {
            impl_ = std::make_unique<impl>(*other.impl_);
        }
        return *this;
    }
    mount_point_entry& mount_point_entry::operator=(mount_point_entry&&) noexcept = default;

    std::string const&
    mount_point_entry::mount_point() const
    {
        return impl_->mount_point;
    }
    httplib::fs::path const&
    mount_point_entry::base_dir() const
    {
        return impl_->base_dir;
    }
    mount_point_entry
    mount_point_entry::with_mount_point(std::string const& mount_point) const
    {
        mount_point_entry copy(*this);
        copy.impl_->mount_point = mount_point;
        copy.impl_->mount_segments = detail::split_mount_point(mount_point);
        return copy;
    }
    void
    mount_point_entry::operator()(request& req, response& res) const
    {
        auto const segments = req.decoded_segments();
        auto const& mount_segments = impl_->mount_segments;

        if (segments.size() < mount_segments.size())
        {
            res.set_error_content(http::status::not_found);
            return;
        }
        for (size_t i = 0; i < mount_segments.size(); ++i)
        {
            if (segments[i] != mount_segments[i])
            {
                res.set_error_content(http::status::not_found);
                return;
            }
        }

        auto const relative = segments.subspan(mount_segments.size());
        // 尾随字面 '/' 会保留成一个空段。以它作为“这是一个目录请求”的显式信号，
        // 不再依赖 fs::path::has_filename() 的平台细节。裸挂载点（relative 为空）
        // 与普通目录一样先按“无尾斜杠的目录”处理，走下面的 301/403 判定。
        bool const dir_requested = !relative.empty() && relative.back().empty();

        // 直接用段构造 fs::path，避免先把段拼回字符串再解析。
        // level 只用于拒绝越过 mount 根的 ".."；内部 "a/../b" 仍交给
        // weakly_canonical() 解析，保持原有语义。
        size_t level = 0;
        fs::path relative_path;
        for (auto const& seg : relative)
        {
            // 段内出现 '/' 只可能来自 %2F；它是段内容，不能重新变成目录层级。
            if (seg.find('/') != std::string::npos || seg.find('\\') != std::string::npos
                || seg.find('\0') != std::string::npos)
            {
                res.set_error_content(http::status::bad_request);
                return;
            }

            // 空段只表示尾斜杠或重复斜杠；尾斜杠已由 dir_requested 单独记录。
            if (seg.empty() || seg == ".")
            {
                continue;
            }

            if (seg == "..")
            {
                if (level == 0)
                {
                    res.set_error_content(http::status::bad_request);
                    return;
                }
                --level;
            }
            else
            {
                ++level;
            }

            relative_path /= fs::path(std::u8string_view((char8_t const*)seg.data(), seg.size()));
        }

        std::error_code ec;
        auto path = impl_->base_dir / relative_path;
        if (!detail::is_within(path, impl_->canonical_base, ec))
        {
            res.set_error_content(http::status::forbidden);
            return;
        }
        httplib::detail::file_stat st;
        if (!httplib::detail::stat_file(path, st, ec) || st.type == fs::file_type::not_found)
        {
            res.set_error_content(http::status::not_found);
            return;
        }

        auto serve_file = [&](fs::path const& file_path, httplib::detail::file_stat const* meta)
        {
            if (impl_->precompressed)
            {
                auto variant = detail::select_precompressed_variant(req[http::field::accept_encoding],
                                                                    file_path,
                                                                    impl_->canonical_base,
                                                                    res);
                // Range 的字节区间按原始表示的语义返回，不能落到压缩表示上。
                if (variant && req[http::field::range].empty())
                {
                    auto content_type = util::get_mime_type(file_path.extension().string());
                    get_impl(res).set_file_content_variant(variant->path, req.base(), content_type, variant->encoding);
                    return;
                }
            }
            if (meta)
            {
                get_impl(res).set_file_content_with_stat(file_path, req.base(), {}, {}, *meta);
                return;
            }
            res.set_file_content(file_path, req.base());
        };

        if (!dir_requested)
        {
            if (st.type == fs::file_type::regular)
            {
                serve_file(path, &st);
                return;
            }
            if (st.type == fs::file_type::directory)
            {
                // 目录列表已关闭且没有默认文档时，补完斜杠也只会 403。这里不做
                // 无意义的重定向；同时无尾斜杠的 URL 本身不指向可服务的文件，
                // 因此按 not_found 处理，避免用 403 暴露目录存在性。
                if (!impl_->enabled_directory && !detail::has_default_document(path, impl_->default_document_name))
                {
                    res.set_error_content(http::status::not_found);
                    return;
                }

                // 目录存在才补尾斜杠；不存在或普通文件不会走到这里。
                std::string location(req.path());
                location += '/';

                auto const target = req.target();
                if (auto const q = target.find('?'); q != std::string_view::npos)
                {
                    location.append(target.substr(q));
                }

                res.set_redirect(location, http::status::moved_permanently);
                return;
            }
            res.set_error_content(http::status::not_found);
            return;
        }

        if (st.type != fs::file_type::directory)
        {
            // 例如 /file.txt/：尾斜杠明确要求目录，不能回退成文件。
            res.set_error_content(http::status::not_found);
            return;
        }

        for (auto const& doc_name : impl_->default_document_name)
        {
            auto doc_path = path / doc_name;
            httplib::detail::file_stat doc_stat;
            if (httplib::detail::stat_file(doc_path, doc_stat, ec) && doc_stat.type == fs::file_type::regular)
            {
                serve_file(doc_path, &doc_stat);
                return;
            }
        }

        if (!impl_->enabled_directory)
        {
            res.set_error_content(http::status::forbidden);
            return;
        }

        boost::system::error_code html_ec;
        switch (impl_->directory_type)
        {
            case mount_point_entry::dir_format_type::json:
            {
                auto doc = httplib::detail::format_dir_to_json(path, html_ec);
                res.set_json_content(std::move(doc));
            }
            break;
            case mount_point_entry::dir_format_type::html:
            {
                // 挂载根目录没有 mount point 内的父目录：生成 "../" 会让浏览器
                // 跳到宿主 URL 空间（例如 /static/ 的上一级是 /）。
                auto body = httplib::detail::format_dir_to_html(req.path(), path, html_ec, !relative_path.empty());
                res.set_string_content(body, "text/html; charset=utf-8");
            }
            break;
            default:
                break;
        }
        if (html_ec)
        {
            res.set_error_content(http::status::internal_server_error);
        }
    }

    void
    mount_point_entry::set_enabled_directory(bool enabled)
    {
        impl_->enabled_directory = enabled;
    }

    void
    mount_point_entry::set_directory_format(dir_format_type type)
    {
        impl_->directory_type = type;
    }

    void
    mount_point_entry::set_default_document_name(std::vector<std::string> const& default_document_name)
    {
        impl_->default_document_name = default_document_name;
    }

    void
    mount_point_entry::set_precompressed(bool enabled)
    {
        impl_->precompressed = enabled;
    }

} // namespace httplib::server
