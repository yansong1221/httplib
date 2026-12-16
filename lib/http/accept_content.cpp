#include "accept_content.hpp"
#include "compress/compressor.hpp"
#include "httplib/util/misc.hpp"
#include <boost/algorithm/string/trim.hpp>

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
    accept_encoding_content::server_apply_encoding() const
    {
        for (auto const& elem : elements_)
        {
            if (httplib::compress::compressor_factory::instance().is_supported_encoding(elem.value))
            {
                return elem.value;
            }
        }
        return {};
    }

} // namespace httplib::detail
