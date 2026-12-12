#pragma once
/// \file
/// \brief `fs` 命名空间别名（\c std::filesystem 的短名）。
/// \details 本头是唯一引入 `<filesystem>` 的公共底座。三个底座头按「要什么取什么」拆开：
///          - 只要 \c HTTPLIB_API：\c httplib/export.hpp；
///          - 只要 \c net / \c ssl / \c tcp 别名或第三方前向声明：\c httplib/forward.hpp；
///          - 要用 \c fs::path 之类：才包含本头。
///          把本头当成「万能配置头」只会把 `<filesystem>` 带进每一个使用者，故其名只描述
///          它真正提供的东西。

#include "httplib/forward.hpp"

#include <filesystem>

namespace httplib
{
    namespace fs = std::filesystem;

} // namespace httplib
