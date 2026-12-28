#include "httplib/query/params.hpp"
#include "httplib/url/url.hpp"
#include "httplib/util/string_util.hpp"
#include <algorithm>
#include <boost/algorithm/string/join.hpp>
#include <stdexcept>
#include <string_view>
#include <utility>

namespace httplib::query
{
    std::optional<std::string_view>
    params::find_raw(std::string_view key) const
    {
        for (auto const& item : params_)
        {
            if (std::string_view(item.first) == key)
            {
                return std::string_view(item.second);
            }
        }
        return std::nullopt;
    }

    std::string_view
    params::at_raw(std::string_view key) const
    {
        auto value = find_raw(key);
        if (!value)
        {
            throw std::runtime_error("Key not found: " + std::string(key));
        }
        return *value;
    }

    std::vector<std::string_view>
    params::all_raw(std::string_view key) const
    {
        std::vector<std::string_view> values;
        for (auto const& item : params_)
        {
            if (std::string_view(item.first) == key)
            {
                values.push_back(item.second);
            }
        }
        return values;
    }

    bool
    params::has(std::string_view key) const
    {
        return find_raw(key).has_value();
    }

    bool
    params::decode(std::string_view content)
    {
        params_.clear();
        if (content.empty())
        {
            return true;
        }
        params_.reserve(1 + static_cast<std::size_t>(std::count(content.begin(), content.end(), '&')));

        util::split_visit(content,
                          "&",
                          [&](std::string_view item)
                          {
                              std::string_view key_part;
                              std::string_view val_part;
                              int parts = 0;
                              util::split_visit(item,
                                                "=",
                                                [&](std::string_view part)
                                                {
                                                    if (parts == 0)
                                                    {
                                                        key_part = part;
                                                    }
                                                    else if (parts == 1)
                                                    {
                                                        val_part = part;
                                                    }
                                                    ++parts;
                                                    // 第三段出现即可判定为多余 '='，无需继续切分。
                                                    return parts <= 2;
                                                });

                              if (parts == 1)
                              {
                                  auto key = url::form_urldecode(key_part);
                                  params_.emplace_back(std::move(key), std::string {});
                              }
                              else if (parts == 2)
                              {
                                  auto key = url::form_urldecode(key_part);
                                  auto val = url::form_urldecode(val_part);
                                  params_.emplace_back(std::move(key), std::move(val));
                              }
                              return true;
                          });
        return true;
    }

    std::string
    params::encoded() const
    {
        std::vector<std::string> tokens;
        tokens.reserve(params_.size());
        for (auto const& item : params_)
        {
            auto token = url::form_urlencode(item.first);
            token += "=";
            token += url::form_urlencode(item.second);

            tokens.push_back(std::move(token));
        }
        return boost::join(tokens, "&");
    }

    bool
    params::empty() const
    {
        return params_.empty();
    }

    params::container_type const&
    params::entries() const
    {
        return params_;
    }

    void
    params::add_raw(std::string_view key, std::string_view val)
    {
        params_.emplace_back(std::string(key), std::string(val));
    }

} // namespace httplib::query
