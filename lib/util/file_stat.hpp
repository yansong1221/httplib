#pragma once
#include "httplib/fs.hpp"
#include <cstdint>
#include <ctime>
#include <system_error>

namespace httplib::detail
{
    /// 一次系统调用取得的路径元数据（跟随符号链接）。
    struct file_stat
    {
        fs::file_type type = fs::file_type::not_found;
        std::uint64_t size = 0;
        /// 最后修改时间，UTC 秒（用于 Last-Modified / ETag）。
        std::time_t last_write_time = 0;
    };

    /// 读取 @p path 的类型、字节数与最后修改时间，合并为一次 stat。
    /// @param path 目标路径
    /// @param out 成功时写入元数据
    /// @param ec 失败时写入系统错误码
    /// @return 成功返回 @c true；失败返回 @c false（且 @p ec 非零）
    bool stat_file(fs::path const& path, file_stat& out, std::error_code& ec);
} // namespace httplib::detail
