#include "html.h"
#include "httplib/fs.hpp"
#include "httplib/util/misc.hpp"
#include "util/simd.hpp"
#include "util/time_compat.hpp"
#include <boost/algorithm/string/replace.hpp>
#include <boost/system/error_code.hpp>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <fmt/format.h>

namespace httplib::detail
{

    namespace
    {

        inline constexpr auto head_fmt
            = R"(<html><head><meta charset="UTF-8"><title>Index of {}</title></head><body bgcolor="white"><h1>Index of {}</h1><hr><pre>)";
        inline constexpr auto tail_fmt = "</pre><hr></body></html>";
        inline constexpr auto body_fmt = "<a href=\"{}\">{}</a>{} {}       {}\r\n";

        inline static std::string
        html_escape(std::string_view s)
        {
            static constexpr std::string_view special = "&<>\"'";
            std::string out;
            out.reserve(s.size());
            std::size_t pos = 0;
            while (pos < s.size())
            {
                auto const rest = s.substr(pos);
                auto const hit = ::httplib::detail::simd::find_any(rest, special);
                if (hit == std::string_view::npos)
                {
                    out.append(rest);
                    break;
                }
                out.append(rest.substr(0, hit));
                switch (rest[hit])
                {
                    case '&':
                        out += "&amp;";
                        break;
                    case '<':
                        out += "&lt;";
                        break;
                    case '>':
                        out += "&gt;";
                        break;
                    case '"':
                        out += "&quot;";
                        break;
                    case '\'':
                        out += "&#39;";
                        break;
                    default:
                        break;
                }
                pos += hit + 1;
            }
            return out;
        }

        inline static std::string
        href_encode(std::string_view s)
        {
            static constexpr char const* hex = "0123456789ABCDEF";
            std::string out;
            out.reserve(s.size() * 2);
            for (char c : s)
            {
                unsigned char u = static_cast<unsigned char>(c);
                if (std::isalnum(u) || c == '-' || c == '_' || c == '.' || c == '~' || c == '/')
                {
                    out += c;
                }
                else
                {
                    out += '%';
                    out += hex[u >> 4];
                    out += hex[u & 0xF];
                }
            }
            return out;
        }

        // u8 字符串（目录/文件名）与 char 字符串（请求 target）共用字节级处理
        inline static std::string
        html_escape(std::u8string_view s)
        {
            return html_escape(std::string_view(reinterpret_cast<char const*>(s.data()), s.size()));
        }

        inline static std::string
        href_encode(std::u8string_view s)
        {
            return href_encode(std::string_view(reinterpret_cast<char const*>(s.data()), s.size()));
        }

        static std::string
        to_string(float v, int width, int precision = 3)
        {
            char buf[20] = { 0 };
            std::snprintf(buf, sizeof(buf), "%*.*f", width, precision, v);
            return std::string(buf);
        }

        static std::string
        add_suffix(float val, char const* suffix = nullptr)
        {
            std::string ret;

            char const* prefix[] = { "kB", "MB", "GB", "TB" };
            for (auto& i : prefix)
            {
                val /= 1024.f;
                if (std::fabs(val) < 1024.f)
                {
                    ret = to_string(val, 4);
                    ret += i;
                    if (suffix)
                    {
                        ret += suffix;
                    }
                    return ret;
                }
            }
            ret = to_string(val, 4);
            ret += "PB";
            if (suffix)
            {
                ret += suffix;
            }
            return ret;
        }

        static std::chrono::system_clock::time_point
        cast(fs::file_time_type const& endpoint)
        {
            return std::chrono::time_point_cast<std::chrono::system_clock::duration>(
                endpoint - std::filesystem::file_time_type::clock::now() + std::chrono::system_clock::now());
        }

        inline static std::string
        make_unc_path(fs::path const& path)
        {
            auto ret = path.string();

#ifdef WIN32
            if (ret.size() > MAX_PATH)
            {
                boost::replace_all(ret, "/", "\\");
                return "\\\\?\\" + ret;
            }
#endif

            return ret;
        }
        inline static std::tuple<std::string, fs::path>
        file_last_wirte_time(fs::path const& file)
        {
            boost::system::error_code ec;
            std::string time_string;
            fs::path unc_path;

            auto ftime = fs::last_write_time(file, ec);
            if (ec)
            {
#ifdef WIN32
                if (file.string().size() > MAX_PATH)
                {
                    unc_path = make_unc_path(file);
                    ftime = fs::last_write_time(unc_path, ec);
                }
#endif
            }

            if (!ec)
            {
                auto time = std::chrono::system_clock::to_time_t(cast(ftime));

                struct tm loc_tm;
                localtime_safe(&loc_tm, &time);

                char tmbuf[64] = { 0 };
                std::strftime(tmbuf, sizeof(tmbuf), "%m-%d-%Y %H:%M", &loc_tm);

                time_string = tmbuf;
            }

            return { time_string, unc_path };
        }
        inline static std::vector<std::string>
        format_path_list(fs::path const& path, boost::system::error_code& ec)
        {
            std::vector<std::string> path_list;
            std::vector<std::string> file_list;

            for (auto const& file_entry : fs::directory_iterator(path, ec))
            {
                auto const& item = file_entry.path();

                auto [time_string, unc_path] = file_last_wirte_time(item);

                std::string rpath;

                if (fs::is_directory(unc_path.empty() ? item : unc_path, ec))
                {
                    auto rpath = item.filename().u8string();
                    rpath += u8"/";

                    int width = 50 - static_cast<int>(rpath.size());
                    width = width < 0 ? 0 : width;
                    std::string space(width, ' ');
                    auto show_path = rpath;
                    if (show_path.size() > 50)
                    {
                        show_path = show_path.substr(0, 47);
                        show_path += u8"..&gt;";
                    }
                    auto str = fmt::format((char const*)body_fmt,
                                           href_encode(rpath),
                                           html_escape(show_path),
                                           space,
                                           time_string,
                                           "-");

                    path_list.push_back(str);
                }
                else
                {
                    auto rpath = item.filename().u8string();

                    int width = 50 - (int)rpath.size();
                    width = width < 0 ? 0 : width;
                    std::string space(width, ' ');
                    std::string filesize;
                    if (unc_path.empty())
                    {
                        unc_path = item;
                    }
                    auto sz = static_cast<float>(fs::file_size(unc_path, ec));
                    if (ec)
                    {
                        sz = 0;
                    }
                    filesize = add_suffix(sz);
                    auto show_path = rpath;
                    if (show_path.size() > 50)
                    {
                        show_path = show_path.substr(0, 47);
                        show_path += u8"..&gt;";
                    }
                    auto str = fmt::format((char const*)body_fmt,
                                           href_encode(rpath),
                                           html_escape(show_path),
                                           space,
                                           time_string,
                                           filesize);

                    file_list.push_back(str);
                }
            }

            ec = {};

            std::copy(file_list.begin(), file_list.end(), std::back_inserter(path_list));
            return path_list;
        }
    } // namespace

    std::string
    format_dir_to_html(std::string_view target,
                       fs::path const& path,
                       boost::system::error_code& ec,
                       bool include_parent)
    {
        auto path_list = format_path_list(path, ec);
        if (ec)
        {
            return {};
        }

        auto escaped_target = html_escape(target);
        std::string head = fmt::format((char const*)head_fmt, escaped_target, escaped_target);

        std::string body;
        if (include_parent)
        {
            body = fmt::format((char const*)body_fmt, "../", "../", "", "", "");
        }

        for (auto& s : path_list)
        {
            body += s;
        }
        body = head + body + (char const*)tail_fmt;

        return body;
    }
    boost::json::value
    format_dir_to_json(fs::path const& path, boost::system::error_code& ec)
    {
        boost::json::array path_list;
        for (auto const& file_entry : fs::directory_iterator(path, ec))
        {
            boost::json::object obj;
            obj["last_write_time"] = file_last_write_time(path, ec);
            obj["is_dir"] = file_entry.is_directory(ec);
            obj["filename"] = std::string((char const*)file_entry.path().filename().u8string().c_str());
            obj["filesize"] = fs::file_size(file_entry.path(), ec);
            path_list.push_back(obj);
        }
        return path_list;
    }
    std::time_t
    file_last_write_time(fs::path const& path, std::error_code& ec)
    {
        auto ftime = fs::last_write_time(path, ec);
        if (ec)
        {
            return {};
        }

        auto sctp = cast(ftime);
        return std::chrono::system_clock::to_time_t(sctp);
    }

} // namespace httplib::detail
