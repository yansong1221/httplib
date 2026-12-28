#include "accept_content.hpp"
#include "compress/compressor.hpp"
#include "httplib/util/misc.hpp"
#include "httplib/util/string_util.hpp"
#include <boost/algorithm/string/trim.hpp>
#include <charconv>

namespace httplib::detail
{

    bool
    basic_accept_content ::parse(std::string_view header_value)
    {
        elements_.clear();

        util::split_visit(header_value,
                          ",",
                          [&](std::string_view token)
                          {
                              token = boost::trim_copy(token);
                              if (!token.empty())
                              {
                                  elements_.push_back(parse_element(token));
                              }
                              return true;
                          });
        return true;
    }

    basic_accept_content::header_element
    basic_accept_content ::parse_element(std::string_view element_str)
    {
        header_element elem;
        bool first = true;
        util::split_visit(element_str,
                          ";",
                          [&](std::string_view param)
                          {
                              if (first)
                              {
                                  elem.value = boost::trim_copy(param);
                                  first = false;
                                  return true;
                              }

                              param = boost::trim_copy(param);
                              if (!param.empty())
                              {
                                  auto eqPos = param.find('=');
                                  if (eqPos != std::string::npos)
                                  {
                                      std::string_view key = boost::trim_copy(param.substr(0, eqPos));
                                      std::string_view value = boost::trim_copy(param.substr(eqPos + 1));
                                      if (!value.empty() && value.front() == '"' && value.back() == '"')
                                      {
                                          value = value.substr(1, value.size() - 2);
                                      }
                                      elem.params[std::string(key)] = value;
                                  }
                              }
                              return true;
                          });
        return elem;
    }

    std::string
    accept_encoding_content::select_encoding(std::string_view header_value)
    {
        if (header_value.find(';') != std::string_view::npos)
        {
            accept_encoding_content content;
            content.parse(header_value);
            return content.server_apply_encoding();
        }

        // 无 q 参数时全部权重为 1，按声明顺序取首个支持的编码。
        auto& factory = httplib::compress::compressor_factory::instance();
        std::string selected;
        util::split_visit(header_value,
                          ",",
                          [&](std::string_view token)
                          {
                              token = boost::trim_copy(token);
                              if (factory.is_supported_encoding(token))
                              {
                                  selected.assign(token);
                                  return false;
                              }
                              return true;
                          },
                          false);
        return selected;
    }

    std::string
    accept_encoding_content::server_apply_encoding() const
    {
        auto& factory = httplib::compress::compressor_factory::instance();

        std::string best;
        double best_q = -1.0;
        for (auto const& elem : elements_)
        {
            if (!factory.is_supported_encoding(elem.value))
            {
                continue;
            }

            double q = 1.0;
            if (auto it = elem.params.find("q"); it != elem.params.end())
            {
                auto const& text = it->second;
                auto const* begin = text.data();
                auto const* end = begin + text.size();
                auto const result = std::from_chars(begin, end, q);
                if (result.ec != std::errc {} || result.ptr != end)
                {
                    q = 0.0;
                }
            }
            if (q <= 0.0)
            {
                continue;
            }

            // 按客户端 q 值选择；q 相同则保留客户端声明顺序。
            if (q > best_q)
            {
                best = elem.value;
                best_q = q;
            }
        }
        return best;
    }

} // namespace httplib::detail
