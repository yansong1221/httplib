#pragma once
#include <map>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace httplib::http
{
    class encoding_content
    {
      public:
        struct header_element
        {
            std::string value;
            std::map<std::string, std::string> params;
        };

        bool parse(std::string_view header_value);

        /// 直接扫描 Accept-Encoding（含 q 参数）：零容器分配，按 q 值与声明顺序选择；
        /// 语义与 parse + server_apply_encoding 一致。
        static std::string select_encoding(std::string_view header_value);

        /// 在客户端可接受的编码中，按 q 值优先级选出 @p available 中首选的一个；
        /// 无匹配时返回空串。q 值相同时保留客户端声明顺序。
        static std::string select_encoding(std::string_view header_value, std::span<std::string_view const> available);

        std::string server_apply_encoding() const;

        std::vector<header_element> elements_;

      private:
        static header_element parse_element(std::string_view element_str);
    };

} // namespace httplib::http