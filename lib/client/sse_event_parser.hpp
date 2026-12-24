#pragma once
#include "httplib/client/stream_reader.hpp"
#include <charconv>
#include <deque>
#include <string>
#include <string_view>

namespace httplib::client::detail
{

    class sse_event_parser
    {
      public:
        void
        feed(std::string_view data)
        {
            buf_.append(data);

            auto pos = scan_;
            for (;;)
            {
                auto lf = buf_.find('\n', pos);
                if (lf == std::string::npos)
                {
                    scan_ = buf_.size();
                    break;
                }

                auto line = std::string_view(buf_).substr(start_, lf - start_);
                start_ = lf + 1;
                scan_ = start_;
                pos = start_;

                handle_line(line);
            }

            if (start_ >= compact_threshold_)
            {
                buf_.erase(0, start_);
                scan_ -= start_;
                start_ = 0;
            }
        }

        /// 流结束时调用：把没有换行结尾的最后一行当成完整行处理，并补发尚未被空行
        /// 终止的事件（SSE 规范要求 EOF 时 dispatch pending event）。幂等。
        void
        flush_at_eof()
        {
            if (start_ < buf_.size())
            {
                auto line = std::string_view(buf_).substr(start_);
                start_ = buf_.size();
                scan_ = start_;
                handle_line(line);
            }
            buf_.clear();
            start_ = 0;
            scan_ = 0;

            if (has_any_field())
            {
                events_.push_back(emit());
            }
        }

        bool
        has_event() const
        {
            return !events_.empty();
        }

        /// 是否还有未交付的数据（已解析但未发空行的事件，或还没处理完的最后一行）。
        /// is_done() 必须把它算进去，否则调用方会在最后一个事件交付前就停下。
        bool
        has_pending() const
        {
            return has_any_field() || start_ < buf_.size();
        }

        sse_reader::sse_event
        next()
        {
            auto ev = std::move(events_.front());
            events_.pop_front();
            return ev;
        }

      private:
        /// 处理一行（不含换行符，可能带尾部 '\r'）。
        void
        handle_line(std::string_view line)
        {
            if (!line.empty() && line.back() == '\r')
            {
                line.remove_suffix(1);
            }

            if (line.empty())
            {
                if (has_any_field())
                {
                    events_.push_back(emit());
                }
                return;
            }

            if (line[0] == ':')
            {
                return;
            }

            auto colon = line.find(':');
            if (colon == std::string_view::npos)
            {
                return;
            }

            auto field = line.substr(0, colon);
            auto value = line.substr(colon + 1);
            if (!value.empty() && value[0] == ' ')
            {
                value = value.substr(1);
            }

            if (field == "id")
            {
                id_ = value;
            }
            else if (field == "event")
            {
                event_ = value;
            }
            else if (field == "data")
            {
                // 每条 data 行都追加换行（SSE 规范的做法）；emit() 时剥掉末尾那一个。
                // 因此空 data 行也会留下 '\n'，不会被 has_any_field() 误判为「无字段」。
                data_.append(value.data(), value.size());
                data_ += '\n';
            }
            else if (field == "retry")
            {
                if (!value.empty())
                {
                    unsigned long long n = 0;
                    auto [ptr, ec] = std::from_chars(value.data(), value.data() + value.size(), n);
                    if (ec == std::errc {} && ptr == value.data() + value.size())
                    {
                        retry_ = std::chrono::milliseconds(n);
                    }
                }
            }
        }

        sse_reader::sse_event
        emit()
        {
            // 剥掉最后一个 data 行追加的换行；中间的换行保留为多行 data 的分隔。
            if (!data_.empty() && data_.back() == '\n')
            {
                data_.pop_back();
            }

            sse_reader::sse_event ev;
            ev.id = std::move(id_);
            ev.event = std::move(event_);
            ev.data = std::move(data_);
            ev.retry = retry_;

            id_ = {};
            event_ = {};
            data_ = {};
            retry_ = std::chrono::milliseconds { 0 };
            return ev;
        }

        bool
        has_any_field() const
        {
            return !id_.empty() || !event_.empty() || !data_.empty() || retry_ != std::chrono::milliseconds { 0 };
        }

        std::string buf_;
        std::size_t start_ = 0;
        std::size_t scan_ = 0;
        static constexpr std::size_t compact_threshold_ = 4096;
        std::deque<sse_reader::sse_event> events_;

        std::string id_;
        std::string event_;
        std::string data_;
        std::chrono::milliseconds retry_ { 0 };
    };

} // namespace httplib::client::detail
