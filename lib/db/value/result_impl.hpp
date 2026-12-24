#pragma once

/// \file
/// \brief `result` 的内部结果集布局与构造入口（库内不透明实现）。
/// \details
/// 公共头 \c httplib/db/value/result.hpp 只持有 `std::unique_ptr<impl>`；
/// 单结果集结构定义在这里，仅允许 \c lib/ 内部包含（测试作为白盒测试使用）。

#include "httplib/db/value/result.hpp"
#include "httplib/db/value/field.hpp"
#include <cstdint>
#include <string>
#include <vector>

namespace httplib::db
{

    namespace detail
    {
        /// 单个结果集的数据（后端填充用）。
        struct resultset
        {
            std::vector<std::vector<field>> rows;
            std::vector<std::string> names;
            std::vector<db::column_type> types;
            uint64_t affected = 0;
            uint64_t last_insert_id = 0;
        };

        /// 由后端/测试填充的结果集构造 `result`。
        result make_result(std::vector<resultset> sets);
    } // namespace detail

    struct result::impl
    {
        std::vector<detail::resultset> sets;
        size_t idx = 0;

        detail::resultset const&
        current() const
        {
            static detail::resultset const empty {};
            return sets.empty() ? empty : sets.at(idx);
        }
    };

} // namespace httplib::db
