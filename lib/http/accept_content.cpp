#include "accept_content.hpp"
#include "compress/compressor.hpp"
#include "httplib/util/misc.hpp"
#include "httplib/util/string_util.hpp"
#include <charconv>

namespace httplib::http
{
    namespace
    {
        template <typename Available>
        std::string
        select_best(std::vector<encoding_content::header_element> const& elements, Available&& available)
        {
            std::string best;
            double best_q = -1.0;
            for (auto const& elem : elements)
            {
                if (!available(elem.value))
                {
                    continue;
                }

                double q = 1.0;
                for (auto const& [key, text] : elem.params)
                {
                    if (!util::iequals(key, "q"))
                    {
                        continue;
                    }
                    auto const* begin = text.data();
                    auto const* end = begin + text.size();
                    auto const result = std::from_chars(begin, end, q);
                    if (result.ec != std::errc {} || result.ptr != end)
                    {
                        q = 0.0;
                    }
                    break;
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

        template <typename Available>
        std::string
        select_encoding_impl(std::string_view header_value, Available&& available)
        {
            if (header_value.find(';') != std::string_view::npos)
            {
                encoding_content content;
                content.parse(header_value);
                return select_best(content.elements_, available);
            }

            // 无 q 参数时全部权重为 1，按声明顺序取首个可用的编码。
            std::string selected;
            util::split_visit(
                header_value,
                ",",
                [&](std::string_view token)
                {
                    token = util::detail::trim_ascii_space(token);
                    if (available(token))
                    {
                        selected.assign(token);
                        return false;
                    }
                    return true;
                },
                false);
            return selected;
        }
    } // namespace

    bool
    encoding_content::parse(std::string_view header_value)
    {
        elements_.clear();

        util::split_visit(header_value,
                          ",",
                          [&](std::string_view token)
                          {
                              token = util::detail::trim_ascii_space(token);
                              if (!token.empty())
                              {
                                  elements_.push_back(parse_element(token));
                              }
                              return true;
                          });
        return true;
    }

    encoding_content::header_element
    encoding_content::parse_element(std::string_view element_str)
    {
        header_element elem;
        bool first = true;
        util::split_visit(element_str,
                          ";",
                          [&](std::string_view param)
                          {
                              if (first)
                              {
                                  elem.value = util::detail::trim_ascii_space(param);
                                  first = false;
                                  return true;
                              }

                              param = util::detail::trim_ascii_space(param);
                              if (!param.empty())
                              {
                                  auto eqPos = param.find('=');
                                  if (eqPos != std::string::npos)
                                  {
                                      std::string_view key = util::detail::trim_ascii_space(param.substr(0, eqPos));
                                      std::string_view value = util::detail::trim_ascii_space(param.substr(eqPos + 1));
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
    encoding_content::select_encoding(std::string_view header_value)
    {
        auto& factory = httplib::compress::compressor_factory::instance();
        return select_encoding_impl(header_value,
                                    [&](std::string_view encoding) { return factory.is_supported_encoding(encoding); });
    }

    std::string
    encoding_content::select_encoding(std::string_view header_value, std::span<std::string_view const> available)
    {
        return select_encoding_impl(header_value,
                                    [&](std::string_view encoding)
                                    {
                                        for (auto candidate : available)
                                        {
                                            if (util::iequals(encoding, candidate))
                                            {
                                                return true;
                                            }
                                        }
                                        return false;
                                    });
    }

    std::string
    encoding_content::server_apply_encoding() const
    {
        auto& factory = httplib::compress::compressor_factory::instance();
        return select_best(elements_,
                           [&](std::string_view encoding) { return factory.is_supported_encoding(encoding); });
    }

} // namespace httplib::http
