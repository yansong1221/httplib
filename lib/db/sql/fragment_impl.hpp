#pragma once

/// \file
/// \brief `fragment` 的内部布局（库内不透明实现）。
/// \details
/// 公共头 \c httplib/db/sql/fragment.hpp 只持有 `std::unique_ptr<impl>`；
/// 容器字段定义在这里，仅允许 \c lib/ 内部包含；库内通过 `fragment` 的友元 `get_impl`
/// 访问这里的 `impl` 结构。

#include "httplib/db/sql/fragment.hpp"
#include <string>
#include <vector>

namespace httplib::db
{

    struct fragment::impl
    {
        std::string text;
        std::vector<param_arg> binds;
        std::vector<identifier_arg> idents;
    };

} // namespace httplib::db
