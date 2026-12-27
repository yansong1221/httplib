// 公共头不能包含 Boost，所以 string_to_method() 的实现放在这里。
// 方法名按 HTTPLIB_METHOD_TABLE 的线上字面值精确匹配（与原先 Beast 的大小写敏感
// verb 表一致），未知返回 method::unknown。

#include "httplib/http/enums.hpp"

#include <string_view>

namespace httplib
{

    method
    string_to_method(std::string_view s) noexcept
    {
#define HTTPLIB_METHOD_MATCH(N, V, S) \
    if (s == S)                       \
    {                                 \
        return method::N;             \
    }
        HTTPLIB_METHOD_TABLE(HTTPLIB_METHOD_MATCH)
#undef HTTPLIB_METHOD_MATCH
        return method::unknown;
    }

} // namespace httplib
