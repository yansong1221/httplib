#pragma once
#include "httplib/fs.hpp"
#include <boost/json/value.hpp>
#include <ctime>
#include <string>
#include <string_view>

namespace httplib::detail
{

    std::time_t file_last_write_time(fs::path const& path, std::error_code& ec);

    // include_parent 为 false 时不生成 "../" 父目录行：挂载根目录的上一级是
    // 宿主 URL 空间，点进去会离开 mount point。
    std::string format_dir_to_html(std::string_view target,
                                   fs::path const& path,
                                   boost::system::error_code& ec,
                                   bool include_parent = true);
    boost::json::value format_dir_to_json(fs::path const& path, boost::system::error_code& ec);

} // namespace httplib::detail
