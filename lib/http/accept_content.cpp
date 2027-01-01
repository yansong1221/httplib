#include "accept_content.hpp"
#include "compress/compressor.hpp"
#include "httplib/util/misc.hpp"
#include "httplib/util/string_util.hpp"
#include <charconv>

namespace httplib::http
{
    namespace
    {
        double
        parse_q_value(std::string_view value)
        {
            value = util::detail::trim_ascii_space(value);
            if (value.size() >= 2 && value.front() == '"' && value.back() == '"')
            {
                value = value.substr(1, value.size() - 2);
            }
            if (value.empty())
            {
                return 0.0;
            }
            double q = 0.0;
            auto const* begin = value.data();
            auto const* end = begin + value.size();
            auto const result = std::from_chars(begin, end, q);
            if (result.ec != std::errc {} || result.ptr != end)
            {
                return 0.0;
            }
            return q;
        }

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
                    q = parse_q_value(text);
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
            // 直接逐段扫描逗号/分号分隔的列表，不构造容器与中间字符串；
            // 语义与 encoding_content::parse + select_best 一致。
            std::string best;
            double best_q = -1.0;
            std::size_t pos = 0;
            while (pos < header_value.size())
            {
                auto const comma = header_value.find(',', pos);
                auto const token_end = comma == std::string_view::npos ? header_value.size() : comma;
                auto token = util::detail::trim_ascii_space(header_value.substr(pos, token_end - pos));
                pos = comma == std::string_view::npos ? header_value.size() : comma + 1;
                if (token.empty())
                {
                    continue;
                }

                auto const semi = token.find(';');
                auto const name = util::detail::trim_ascii_space(
                    token.substr(0, semi == std::string_view::npos ? token.size() : semi));
                if (name.empty() || !available(name))
                {
                    continue;
                }

                double q = 1.0;
                if (semi != std::string_view::npos)
                {
                    std::size_t param_pos = semi + 1;
                    while (param_pos < token.size())
                    {
                        auto const next_semi = token.find(';', param_pos);
                        auto const param_end = next_semi == std::string_view::npos ? token.size() : next_semi;
                        auto param = util::detail::trim_ascii_space(token.substr(param_pos, param_end - param_pos));
                        param_pos = next_semi == std::string_view::npos ? token.size() : next_semi + 1;
                        if (param.empty())
                        {
                            continue;
                        }
                        auto const eq = param.find('=');
                        if (eq == std::string_view::npos)
                        {
                            continue;
                        }
                        auto const key = util::detail::trim_ascii_space(param.substr(0, eq));
                        if (util::iequals(key, "q"))
                        {
                            q = parse_q_value(param.substr(eq + 1));
                        }
                    }
                }
                if (q <= 0.0)
                {
                    continue;
                }

                // 按客户端 q 值选择；q 相同则保留客户端声明顺序。
                if (q > best_q)
                {
                    best.assign(name);
                    best_q = q;
                }
            }
            return best;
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
