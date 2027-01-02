#pragma once
#include "util/file_stat.hpp"
#include <cerrno>
#include <sys/stat.h>

namespace httplib::detail
{
    /// POSIX 实现：单次 stat(2) 取齐类型、大小与 mtime。
    bool
    stat_file(fs::path const& path, file_stat& out, std::error_code& ec)
    {
        ec.clear();
        struct ::stat st {};
        if (::stat(path.c_str(), &st) != 0)
        {
            ec.assign(errno, std::generic_category());
            return false;
        }
        if (S_ISREG(st.st_mode))
        {
            out.type = fs::file_type::regular;
        }
        else if (S_ISDIR(st.st_mode))
        {
            out.type = fs::file_type::directory;
        }
        else if (S_ISCHR(st.st_mode))
        {
            out.type = fs::file_type::character;
        }
        else if (S_ISBLK(st.st_mode))
        {
            out.type = fs::file_type::block;
        }
        else if (S_ISFIFO(st.st_mode))
        {
            out.type = fs::file_type::fifo;
        }
        else if (S_ISSOCK(st.st_mode))
        {
            out.type = fs::file_type::socket;
        }
        else
        {
            out.type = fs::file_type::unknown;
        }
        out.size = st.st_size > 0 ? static_cast<std::uint64_t>(st.st_size) : 0;
        out.last_write_time = st.st_mtime;
        return true;
    }
} // namespace httplib::detail
