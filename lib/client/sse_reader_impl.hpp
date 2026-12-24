#pragma once
#include "httplib/forward.hpp"
#include "response_impl.h"
#include "sse_event_parser.hpp"
#include <array>
#include <boost/system/errc.hpp>

namespace httplib::client
{
    class sse_reader_impl : public sse_reader
    {
      public:
        explicit sse_reader_impl(std::shared_ptr<response::impl> impl) : impl_(std::move(impl)) {}

        net::awaitable<boost::system::result<sse_event>>
        read_event() override
        {
            boost::system::error_code ec;
            while (!parser_.has_event() && !impl_->is_body_done())
            {

                auto bytes = co_await impl_->read_some_decoded(net::buffer(read_buf_), ec);
                if (ec)
                {
                    co_return ec;
                }
                if (bytes == 0)
                {
                    break;
                }
                parser_.feed(std::string_view(read_buf_.data(), bytes));
            }
            if (parser_.has_event())
            {
                co_return parser_.next();
            }
            if (impl_->is_body_done())
            {
                // 流结束：补发没有空行结尾的最后一个事件（flush_at_eof 幂等）。
                parser_.flush_at_eof();
                if (parser_.has_event())
                {
                    co_return parser_.next();
                }
            }
            // 流的末尾且无待交付事件：调用方应先查 is_done() 再调 read_event()。
            // 这里不返回空 sse_event —— 空字段是合法事件（retry-only / 空 data）。
            co_return boost::system::errc::make_error_code(boost::system::errc::no_message);
        }

        bool
        is_done() const override
        {
            return impl_->is_body_done() && !parser_.has_event() && !parser_.has_pending();
        }

      private:
        std::shared_ptr<response::impl> impl_;
        detail::sse_event_parser parser_;
        std::array<char, 4096> read_buf_;
    };

} // namespace httplib::client
