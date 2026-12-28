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

    namespace
    {
        /// 无转义字符（'%' / '+'）时直接拷贝，避免为每个键值走 boost::urls 解码路径。
        inline void
        assign_decoded(std::string& out, std::string_view in)
        {
            bool escaped = false;
            for (char c : in)
            {
                if (c == '%' || c == '+')
                {
                    escaped = true;
                    break;
                }
            }
            if (!escaped)
            {
                out.assign(in.data(), in.size());
            }
            else
            {
                out = url::form_urldecode(in);
            }
        }

        /// 罕见/畸形片段（前导 '='、多于两个 '=' 等）沿用原有逐段语义，保证边界一致。
        inline void
        parse_item_slow(httplib::query::params::container_type& out, std::string_view item)
        {
            std::string_view key_part;
            std::string_view val_part;
            int parts = 0;
            std::string_view::size_type pos = 0;
            while (pos != std::string_view::npos)
            {
                auto const pos_found = item.find('=', pos);
                if (pos_found == 0)
                {
                    pos += 1;
                    continue;
                }
                auto s
                    = item.substr(pos, pos_found == std::string_view::npos ? std::string_view::npos : pos_found - pos);
                s = util::detail::trim_ascii_space(s);
                if (parts == 0)
                {
                    key_part = s;
                }
                else if (parts == 1)
                {
                    val_part = s;
                }
                ++parts;
                if (parts > 2)
                {
                    return;
                }
                if (pos_found + 1 >= item.size())
                {
                    break;
                }
                if (pos_found == std::string_view::npos)
                {
                    break;
                }
                pos = pos_found + 1;
            }

            if (parts == 1)
            {
                auto& kv = out.emplace_back();
                assign_decoded(kv.first, key_part);
            }
            else if (parts == 2)
            {
                auto& kv = out.emplace_back();
                assign_decoded(kv.first, key_part);
                assign_decoded(kv.second, val_part);
            }
        }

        /// 单个「key=value」片段快路径：常见形态（至多一个 '='、不以 '=' 开头）
        /// 一次扫描直接切分，省去两层 find/substr/trim 循环；畸形片段退回慢路径。
        inline void
        parse_decoded_item(httplib::query::params::container_type& out, std::string_view item)
        {
            item = util::detail::trim_ascii_space(item);
            if (item.empty())
            {
                return;
            }
            if (item.front() == '=')
            {
                parse_item_slow(out, item);
                return;
            }

            auto const eq = item.find('=');
            if (eq == std::string_view::npos)
            {
                auto& kv = out.emplace_back();
                assign_decoded(kv.first, item);
                return;
            }

            auto const eq2 = item.find('=', eq + 1);
            if (eq2 != std::string_view::npos && eq2 + 1 < item.size())
            {
                // 第三个分段出现后原语义丢弃整条参数。
                return;
            }

            auto const key_end = eq;
            auto const val_end = eq2 == std::string_view::npos ? item.size() : eq2;
            auto const key = util::detail::trim_ascii_space(item.substr(0, key_end));
            auto const val = util::detail::trim_ascii_space(item.substr(eq + 1, val_end - (eq + 1)));
            auto& kv = out.emplace_back();
            assign_decoded(kv.first, key);
            assign_decoded(kv.second, val);
        }
    } // namespace

    bool
    params::decode(std::string_view content)
    {
        params_.clear();
        if (content.empty())
        {
            return true;
        }
        if (params_.capacity() == 0)
        {
            params_.reserve(1 + static_cast<std::size_t>(std::count(content.begin(), content.end(), '&')));
        }

        // 外层按 '&' 切分，复刻原 util::split_visit(content, "&", ...) 的边界处理：
        // 绝对位置 0 处的分隔符跳过；空段（含 trim 后为空）由 parse_decoded_item 忽略。
        std::string_view::size_type pos = 0;
        while (pos != std::string_view::npos)
        {
            auto const pos_found = content.find('&', pos);
            if (pos_found == 0)
            {
                pos += 1;
                continue;
            }
            auto const item
                = content.substr(pos, pos_found == std::string_view::npos ? std::string_view::npos : pos_found - pos);
            parse_decoded_item(params_, item);
            if (pos_found + 1 >= content.size())
            {
                break;
            }
            if (pos_found == std::string_view::npos)
            {
                break;
            }
            pos = pos_found + 1;
        }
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
