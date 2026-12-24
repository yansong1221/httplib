// 公共头不能包含 Boost，所以 string_to_method() 的实现放在这里。

#include "httplib/http/enums.hpp"

#include <boost/beast/http/verb.hpp>

#include "beast_alias.hpp"
#include "enum_conv.hpp"

namespace httplib
{

    method
    string_to_method(std::string_view s) noexcept
    {
        return httplib::detail::to_method(http::string_to_verb(s));
    }

} // namespace httplib
