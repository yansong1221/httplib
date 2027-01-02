#pragma once
#include "util/file_stat.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace httplib::detail
{
    /// Windows 实现：CreateFileW（不带 OPEN_REPARSE_POINT，跟随符号链接）一次拿齐
    /// 属性、大小与 FILETIME，避免 std::filesystem 对同一路径多次 stat。
    bool
    stat_file(fs::path const& path, file_stat& out, std::error_code& ec)
    {
        ec.clear();
        HANDLE h = ::CreateFileW(path.c_str(),
                                 FILE_READ_ATTRIBUTES,
                                 FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                 nullptr,
                                 OPEN_EXISTING,
                                 FILE_FLAG_BACKUP_SEMANTICS,
                                 nullptr);
        if (h == INVALID_HANDLE_VALUE)
        {
            ec.assign(::GetLastError(), std::system_category());
            return false;
        }
        BY_HANDLE_FILE_INFORMATION info {};
        if (!::GetFileInformationByHandle(h, &info))
        {
            ec.assign(::GetLastError(), std::system_category());
            ::CloseHandle(h);
            return false;
        }
        ::CloseHandle(h);

        auto const attrs = info.dwFileAttributes;
        if (attrs & FILE_ATTRIBUTE_DIRECTORY)
        {
            out.type = fs::file_type::directory;
        }
        else if (attrs & FILE_ATTRIBUTE_DEVICE)
        {
            out.type = fs::file_type::character;
        }
        else
        {
            out.type = fs::file_type::regular;
        }
        out.size = (static_cast<std::uint64_t>(info.nFileSizeHigh) << 32) | info.nFileSizeLow;
        // FILETIME 为 1601 纪元起 100ns 计数；换算到 Unix 纪元秒。
        constexpr std::uint64_t epoch_diff = 116444736000000000ULL;
        auto const ticks = (static_cast<std::uint64_t>(info.ftLastWriteTime.dwHighDateTime) << 32)
                           | info.ftLastWriteTime.dwLowDateTime;
        out.last_write_time = ticks > epoch_diff ? static_cast<std::time_t>((ticks - epoch_diff) / 10000000ULL) : 0;
        return true;
    }
} // namespace httplib::detail
