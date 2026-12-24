#pragma once
#include "httplib/forward.hpp"
#include "response_impl.h"
#include <array>
#include <boost/json/parse.hpp>
#include <boost/system/errc.hpp>
#include <boost/system/result.hpp>
#include <string>
#include <string_view>

namespace httplib::client
{

    class ndjson_reader_impl : public httplib::client::ndjson_reader
    {
      public:
        explicit ndjson_reader_impl(std::shared_ptr<response::impl> impl) : impl_(std::move(impl)) {}

        net::awaitable<boost::system::result<boost::json::value>>
        read() override
        {
            boost::system::error_code ec;

            for (std::size_t offset = 0;;)
            {
                auto lf = buf_.find('\n', offset);
                if (lf != std::string::npos)
                {
                    auto line = std::string_view(buf_).substr(0, lf);
                    if (!line.empty() && line.back() == '\r')
                    {
                        line.remove_suffix(1);
                    }
                    if (line.empty())
                    {
                        offset = 0;
                        buf_.erase(0, lf + 1);
                        continue;
                    }
                    auto result = parse_line(line);
                    buf_.erase(0, lf + 1);
                    co_return result;
                }
                offset = buf_.size();
                if (!impl_->is_body_done())
                {
                    auto bytes = co_await impl_->read_some_decoded(net::buffer(read_buf_), ec);
                    if (ec)
                    {
                        co_return ec;
                    }
                    if (bytes != 0)
                    {
                        buf_.append(read_buf_.data(), bytes);
                    }
                    continue;
                }
                co_return finish_tail();
            }
        }

        bool
        is_done() const override
        {
            return impl_->is_body_done() && buf_.empty();
        }

      private:
        /// 流到尽头而 buf_ 里还有残留时，把残留当作最后一条记录交出，并清空 buf_ 使
        /// is_done() 得以成立。末行不带换行是合法的（RFC 7464 §2 允许最后一行省略结尾
        /// 换行），本库之外的 NDJSON 生产者也很常见这么写。
        ///
        /// 流已结束且无残留时返回 no_message —— 调用方应先查 is_done() 再调 read()。
        /// 不返回空 value：JSON null 是合法记录（RFC 7464 keep-alive 行），与"没有记录"
        /// 必须区分。
        boost::system::result<boost::json::value>
        finish_tail()
        {
            auto line = std::move(buf_);
            buf_.clear();
            if (!line.empty() && line.back() == '\r')
            {
                line.pop_back();
            }
            if (line.empty())
            {
                return boost::system::errc::make_error_code(boost::system::errc::no_message);
            }
            // 残留不是完整 JSON（流被截断）就如实报错，不静默当成"没有记录"。
            return parse_line(line);
        }

        /// 解析一行并把失败以 error_code 报回去。
        ///
        /// read() 的返回类型是 boost::system::result<value>，即"失败走 error_code"的契约，
        /// 所以这里必须用 boost::json::parse 的非抛异常重载。旧实现两处都用抛异常重载：
        /// 坏行会把 boost::system::system_error 抛穿协程，而不是返回 error——于是调用方按契约
        /// 写的 result.has_error() 对解析失败而言是死代码（tests/common.hpp 的
        /// collect_ndjson_lines 就先判 has_error()），而数据损坏表现为一个意外异常。
        /// lib/db/row.cpp 用的正是这个非抛异常形式。
        boost::system::result<boost::json::value>
        parse_line(std::string_view line)
        {
            boost::system::error_code ec;
            // 非抛异常重载的签名是 value parse(string_view, system::error_code&)，失败经 ec
            // 报告、直接返回 value（不是 result<value>）。
            auto parsed = boost::json::parse(line, ec);
            if (ec)
            {
                return ec;
            }
            return std::move(parsed);
        }

        std::shared_ptr<response::impl> impl_;
        std::string buf_;
        std::array<char, 4096> read_buf_;
    };

} // namespace httplib::client
