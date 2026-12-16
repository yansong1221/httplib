#include "httplib/query/params.hpp"
#include "httplib/url/url.hpp"
#include "httplib/util/string_util.hpp"
#include <boost/algorithm/string/join.hpp>
#include <stdexcept>
#include <string_view>
#include <utility>

namespace httplib::query
{
    std::string_view
    params::at_raw(std::string const& key) const
    {
        auto iter = params_.find(key);
        if (iter == params_.end())
        {
            throw std::runtime_error("Key not found: " + key);
        }
        return iter->second;
    }

    std::vector<std::string_view>
    params::all_raw(std::string const& key) const
    {
        std::vector<std::string_view> values;
        auto range = params_.equal_range(key);
        for (auto it = range.first; it != range.second; ++it)
        {
            values.push_back(it->second);
        }
        return values;
    }

    bool
    params::has(std::string const& key) const
    {
        return params_.find(key) != params_.end();
    }

    bool
    params::decode(std::string_view content)
    {
        params_.clear();
        if (content.empty())
        {
            return true;
        }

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
                                  params_.emplace(std::move(key), std::string {});
                              }
                              else if (parts == 2)
                              {
                                  auto key = url::form_urldecode(key_part);
                                  auto val = url::form_urldecode(val_part);
                                  params_.emplace(std::move(key), std::move(val));
                              }
                              return true;
                          });
        return true;
    }

    std::string
    params::encoded() const
    {
        std::vector<std::string> tokens;
        for (auto const& item : params_)
        {
            auto token = url::form_urlencode(item.first);
            token += "=";
            token += url::form_urlencode(item.second);

            tokens.push_back(token);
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
    params::add_raw(std::string const& key, std::string const& val)
    {
        params_.emplace(key, val);
    }

} // namespace httplib::query
