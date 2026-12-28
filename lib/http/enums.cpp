// 公共头不能包含 Boost，所以 method / status / field 的枚举名字符串转换实现放在这里。
// 方法名按 HTTPLIB_METHOD_TABLE 的线上字面值精确匹配（与原先 Beast 的大小写敏感
// verb 表一致），字段名按 HTTP 的大小写不敏感规则匹配；查表均由编译期生成的哈希表
// 完成，认不出时返回对应的 unknown。

#include "httplib/http/enums.hpp"
#include "util/constexpr_lookup.hpp"

#include <array>
#include <string_view>

namespace httplib::http
{
    namespace
    {
        inline constexpr std::size_t kMethodBuckets = 64;
        inline constexpr std::size_t kFieldBuckets = 512;

        inline constexpr auto kMethodRows = []
        {
#define HTTPLIB_METHOD_ROW(N, V, S) ::httplib::util::lookup_slot<method> { S, method::N },
            return std::to_array<::httplib::util::lookup_slot<method>>({ HTTPLIB_METHOD_TABLE(HTTPLIB_METHOD_ROW) });
#undef HTTPLIB_METHOD_ROW
        }();

        inline constexpr auto kFieldRows = []
        {
#define HTTPLIB_FIELD_ROW(N, V, S) ::httplib::util::lookup_slot<field> { S, field::N },
            return std::to_array<::httplib::util::lookup_slot<field>>({ HTTPLIB_FIELD_TABLE(HTTPLIB_FIELD_ROW) });
#undef HTTPLIB_FIELD_ROW
        }();

        inline constexpr auto kMethodTable = ::httplib::util::make_lookup_table<kMethodBuckets, false>(kMethodRows);
        inline constexpr auto kFieldTable = ::httplib::util::make_lookup_table<kFieldBuckets, true>(kFieldRows);
    } // namespace

    method
    method_from_name(std::string_view s) noexcept
    {
        return ::httplib::util::lookup_table<false>(kMethodTable, s, method::unknown);
    }

    std::string_view
    method_name(method m) noexcept
    {
        switch (m)
        {
#define HTTPLIB_METHOD_CASE(N, V, S) \
    case method::N:                  \
        return S;
            HTTPLIB_METHOD_TABLE(HTTPLIB_METHOD_CASE)
#undef HTTPLIB_METHOD_CASE
        }
        return {};
    }

    field
    field_from_name(std::string_view name) noexcept
    {
        return ::httplib::util::lookup_table<true>(kFieldTable, name, field::unknown);
    }

    std::string_view
    field_name(field v) noexcept
    {
        switch (v)
        {
#define HTTPLIB_FIELD_CASE(N, V, S) \
    case field::N:                  \
        return S;
            HTTPLIB_FIELD_TABLE(HTTPLIB_FIELD_CASE)
#undef HTTPLIB_FIELD_CASE
        }
        return {};
    }

    std::string_view
    status_reason(status s) noexcept
    {
        if (s == status::unknown)
        {
            return "<unknown-status>";
        }
        switch (s)
        {
#define HTTPLIB_STATUS_CASE(N, V, S) \
    case status::N:                  \
        return S;
            HTTPLIB_STATUS_TABLE(HTTPLIB_STATUS_CASE)
#undef HTTPLIB_STATUS_CASE
        }
        return "<unknown-status>";
    }

} // namespace httplib::http
