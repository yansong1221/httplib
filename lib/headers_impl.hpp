#pragma once
#include "beast_alias.hpp"
#include "enum_conv.hpp"
#include "http/beast_fields.hpp"
#include "http/fields.h"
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
    class headers::impl : public detail::fields
    {
      public:
        /// \note 不能叫 \c count() ：\c detail::fields 已有 \c count(name) 重载，加
        /// 无参 \c count() 会遮蔽掉它们，\c headers::count(field) 就编不过了。
        std::size_t
        field_count() const noexcept
        {
            return static_cast<std::size_t>(std::distance(this->begin(), this->end()));
        }

        /// \brief 取出底层字段集合；自有与借用两种形态都指向 \c detail::fields 。
        static detail::fields&
        fields_of(headers& h) noexcept
        {
            return *static_cast<detail::fields*>(h.p_);
        }

        static detail::fields const&
        fields_of(headers const& h) noexcept
        {
            return *static_cast<detail::fields const*>(h.p_);
        }

        static bool
        is_beast(headers const& h) noexcept
        {
            return h.beast_backed_;
        }

        static detail::beast_fields&
        beast_fields_of(headers& h) noexcept
        {
            return *static_cast<detail::beast_fields*>(h.p_);
        }

        static detail::beast_fields const&
        beast_fields_of(headers const& h) noexcept
        {
            return *static_cast<detail::beast_fields const*>(h.p_);
        }

        /// \brief 库内造「借用」视图的唯一入口。\c impl 是 \c headers 的嵌套类，能
        /// 访问它私有的 \c borrow() ，故无需另开 friend。
        static headers
        borrow(detail::fields& f) noexcept
        {
            return headers::borrow(static_cast<void*>(std::addressof(f)), false);
        }

        static headers
        borrow(detail::beast_fields& f) noexcept
        {
            return headers::borrow(static_cast<void*>(std::addressof(f)), true);
        }
    };

} // namespace httplib
