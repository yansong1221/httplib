#pragma once
#include <boost/system/error_code.hpp>
#include <boost/system/system_error.hpp>

namespace httplib::util
{
    /// \brief 若 \p ec 非零则抛 \c boost::system::system_error，否则什么也不做。
    /// \details 供公共头的「抛异常重载」复用：先调 ec 重载，再用本函数统一收口错误。
    inline void
    throw_if_error(boost::system::error_code const& ec)
    {
        if (ec)
        {
            throw boost::system::system_error(ec);
        }
    }
} // namespace httplib::util
