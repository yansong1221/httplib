#include "httplib/query/params.hpp"
#include "httplib/url/url.hpp"
#include "httplib/util/misc.hpp"
#include <boost/algorithm/string/join.hpp>
#include <stdexcept>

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

        for (auto const& item : util::split(content, "&"))
        {
            auto key_val = util::split(item, "=");

            if (key_val.size() == 1)
            {
                auto key = url::form_urldecode(key_val[0]);
                params_.emplace(key, std::string {});
            }
            else if (key_val.size() == 2)
            {
                auto key = url::form_urldecode(key_val[0]);
                auto val = url::form_urldecode(key_val[1]);
                params_.emplace(key, val);
            }
        }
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
