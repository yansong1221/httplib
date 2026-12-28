#pragma once
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace httplib::detail
{
    class basic_accept_content
    {
      public:
        virtual ~basic_accept_content() = default;

        struct header_element
        {
            std::string value;
            std::map<std::string, std::string> params;
        };

      public:
        bool parse(std::string_view header_value);

      private:
        static header_element parse_element(std::string_view element_str);

      protected:
        std::vector<header_element> elements_;
    };

    class accept_encoding_content : public basic_accept_content
    {
      public:
        /// 无 q 参数的常见 Accept-Encoding 快路径：零容器分配，按声明顺序取首个支持的编码。
        /// 含 ';' 时回退到完整解析（保留 q 值优先级语义）。
        static std::string select_encoding(std::string_view header_value);

        std::string server_apply_encoding() const;
    };

} // namespace httplib::detail