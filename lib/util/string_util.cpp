#include "httplib/util/string_util.hpp"

namespace httplib::util
{

    std::vector<std::string_view>
    split(std::string_view str, std::string_view delimiter, bool compress)
    {
        std::vector<std::string_view> parts;
        split_visit(
            str,
            delimiter,
            [&](std::string_view part)
            {
                parts.push_back(part);
                return true;
            },
            compress);
        return parts;
    }

} // namespace httplib::util
