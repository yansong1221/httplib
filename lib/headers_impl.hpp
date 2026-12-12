#pragma once
#include "beast_alias.hpp"
#include "enum_conv.hpp"
#include "httplib/http/headers.hpp"
#include <boost/beast/http/fields.hpp>
#include <cstddef>
#include <stdexcept>
#include <string_view>

namespace httplib
{

    // header 只借用字段节点指针，实现见 lib/headers.cpp；这里不再需要 header::impl。
    // 私有嵌套类没法写成类型别名，故用空派生类充当 headers::impl，向上转型零开销。
    class headers::impl : public http::fields
    {
      public:
        /// \note 不能叫 \c count() ：\c http::fields 已有 \c count(name) 重载，加
        /// 无参 \c count() 会遮蔽掉它们，\c headers::count(field) 就编不过了。
        std::size_t
        field_count() const noexcept
        {
            return static_cast<std::size_t>(std::distance(this->begin(), this->end()));
        }

        /// \brief 库内造「借用」视图的唯一入口。\c impl 是 \c headers 的嵌套类，能
        /// 访问它私有的 \c borrow() ，故无需另开 friend。
        static headers
        borrow(http::fields& f) noexcept
        {
            return headers::borrow(static_cast<headers::impl&>(f));
        }
    };

} // namespace httplib
