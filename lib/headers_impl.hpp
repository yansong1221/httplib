#pragma once
#include "http/fields.h"
#include "httplib/http/enums.hpp"
#include "httplib/http/headers.hpp"
#include <cstddef>
#include <iterator>
#include <memory>
#include <stdexcept>
#include <string_view>

namespace httplib
{

    // header 只借用字段节点视图，实现见 lib/headers.cpp；这里不再需要 header::impl。
    // 私有嵌套类没法写成类型别名，故用派生类充当 headers::impl，向上转型零开销。
    class headers::impl : public httplib::http::fields
    {
      public:
        /// \brief 取出底层字段集合；自有与借用两种形态都指向 \c httplib::http::fields 。
        static httplib::http::fields&
        fields_of(headers& h) noexcept
        {
            return *static_cast<httplib::http::fields*>(h.p_);
        }

        static httplib::http::fields const&
        fields_of(headers const& h) noexcept
        {
            return *static_cast<httplib::http::fields const*>(h.p_);
        }

        /// \brief 库内造「借用」视图的唯一入口。\c impl 是 \c headers 的嵌套类，能
        /// 访问它私有的 \c borrow() ，故无需另开 friend。
        static headers
        borrow(httplib::http::fields& f) noexcept
        {
            return headers::borrow(static_cast<void*>(std::addressof(f)));
        }
    };

} // namespace httplib
