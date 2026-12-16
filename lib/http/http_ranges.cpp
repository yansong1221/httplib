#include "http/http_ranges.hpp"
#include "httplib/util/misc.hpp"
#include <boost/algorithm/string/trim.hpp>
#include <charconv>

namespace httplib::detail
{
    bool
    http_ranges::parse(std::string_view range_str, size_t file_size)
    {
        ranges_.clear();

        range_str = boost::trim_copy(range_str);
        if (range_str.empty())
        {
            return true;
        }
        if (!range_str.starts_with("bytes="))
        {
            return false;
        }
        range_str.remove_prefix(6);

        if (range_str.find("--") != std::string_view::npos)
        {
            return false;
        }

        if (range_str == "-")
        {
            ranges_.push_back(range_type { 0, static_cast<int64_t>(file_size) - 1 });
            return true;
        }
        bool valid = true;
        util::split_visit(range_str,
                          ",",
                          [&](std::string_view range)
                          {
                              if (ranges_.size() >= max_ranges_)
                              {
                                  ranges_.clear();
                                  valid = false;
                                  return false;
                              }
                              // Handle suffix range: -N
                              if (range.starts_with("-"))
                              {
                                  auto str = range.substr(1);
                                  int64_t count = 0;
                                  auto [ptr, ec] = std::from_chars(str.data(), str.data() + str.size(), count);
                                  if (ec != std::errc {} || count <= 0)
                                  {
                                      ranges_.clear();
                                      valid = false;
                                      return false;
                                  }
                                  auto start = static_cast<int64_t>(file_size) - count;
                                  if (start < 0)
                                  {
                                      start = 0;
                                  }
                                  ranges_.push_back(
                                      range_type { start, static_cast<int64_t>(file_size) - 1 });
                                  return true;
                              }

                              std::string_view first_range;
                              std::string_view second_range;
                              int part_count = 0;
                              bool too_many = false;
                              util::split_visit(range,
                                                "-",
                                                [&](std::string_view part)
                                                {
                                                    if (part_count == 0)
                                                    {
                                                        first_range = part;
                                                    }
                                                    else if (part_count == 1)
                                                    {
                                                        second_range = part;
                                                    }
                                                    ++part_count;
                                                    if (part_count > 2)
                                                    {
                                                        too_many = true;
                                                        return false;
                                                    }
                                                    return true;
                                                });
                              // 空段（"bytes=,"、"bytes=1,,"）没有可解析区间，
                              // 段数 >2（"bytes=5-10-20"）是畸形区间，一并拒掉，
                              // 别静默取前两段。
                              if (part_count == 0 || too_many)
                              {
                                  ranges_.clear();
                                  valid = false;
                                  return false;
                              }
                              first_range = boost::trim_copy(first_range);

                              int64_t start = 0;
                              if (first_range.empty())
                              {
                                  start = -1;
                              }
                              else
                              {
                                  auto [ptr, ec] = std::from_chars(first_range.data(),
                                                                   first_range.data() + first_range.size(),
                                                                   start);
                                  if (ec != std::errc {})
                                  {
                                      ranges_.clear();
                                      valid = false;
                                      return false;
                                  }
                              }

                              int64_t end = 0;
                              if (part_count == 1)
                              {
                                  end = static_cast<int64_t>(file_size) - 1;
                              }
                              else
                              {
                                  second_range = boost::trim_copy(second_range);
                                  if (second_range.empty())
                                  {
                                      end = static_cast<int64_t>(file_size) - 1;
                                  }
                                  else
                                  {
                                      auto [ptr, ec] = std::from_chars(second_range.data(),
                                                                       second_range.data() + second_range.size(),
                                                                       end);
                                      if (ec != std::errc {})
                                      {
                                          ranges_.clear();
                                          valid = false;
                                          return false;
                                      }
                                  }
                              }

                              if (start >= static_cast<int64_t>(file_size) || (start != -1 && start > end))
                              {
                                  ranges_.clear();
                                  valid = false;
                                  return false;
                              }

                              if (end > 0 && end >= static_cast<int64_t>(file_size))
                              {
                                  end = static_cast<int64_t>(file_size) - 1;
                              }

                              if (start == -1)
                              {
                                  start = static_cast<int64_t>(file_size) - end;
                                  end = static_cast<int64_t>(file_size) - 1;
                              }
                              ranges_.push_back(range_type { start, end });
                              return true;
                          });
        return valid;
    }

    http_ranges::ranges_type const&
    http_ranges::ranges() const
    {
        return ranges_;
    }

    std::size_t
    http_ranges::size() const
    {
        return ranges_.size();
    }

    bool
    http_ranges::empty() const
    {
        return ranges_.empty();
    }

    std::size_t
    http_ranges::max_ranges() const
    {
        return max_ranges_;
    }

    void
    http_ranges::set_max_ranges(std::size_t n)
    {
        max_ranges_ = n;
    }

    http_ranges::range_type const&
    http_ranges::at(std::size_t index) const
    {
        return ranges_.at(index);
    }

    http_ranges::range_type const&
    http_ranges::front() const
    {
        return ranges_.front();
    }

    void
    http_ranges::add(range_type const& range)
    {
        ranges_.push_back(range);
    }

} // namespace httplib::detail
