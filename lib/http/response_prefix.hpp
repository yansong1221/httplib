#pragma once
#include "http/date.hpp"
#include <cassert>
#include <cstddef>
#include <cstring>
#include <ctime>
#include <string_view>

namespace httplib::http
{
    /// 粗粒度实时时钟（秒）；Linux 走 vDSO 共享页，精度足以生成 HTTP Date。
    inline std::time_t
    current_coarse_seconds() noexcept
    {
#if defined(__linux__)
        timespec ts {};
        if (::clock_gettime(CLOCK_REALTIME_COARSE, &ts) == 0)
        {
            return static_cast<std::time_t>(ts.tv_sec);
        }
#endif
        return ::time(nullptr);
    }

    /// 连接级响应通用头 wire 前缀（Server / Date）。
    ///
    /// 通用头在每个 keep-alive 连接上预拼成连续 wire bytes，由 response_serializer
    /// 直接 memcpy；Date 每秒最多刷新一次（仅覆盖 29 字节值区），Server 不变。
    /// 与 HeaderMap 中对应字段的值保持同步校验：一旦处理器改写了 Server/Date，
    /// 序列化器自动退回逐字段构建，保证语义完全一致。
    class response_wire_prefix
    {
      public:
        static constexpr std::size_t max_size = 128;

        void
        refresh(std::string_view server, std::time_t now_sec)
        {
            if (!ready_ || server != server_value())
            {
                rebuild(server, now_sec);
                return;
            }
            if (now_sec != date_sec_)
            {
                auto const date = format_date(now_sec);
                assert(date_off_ + date.size() + 2 <= max_size);
                std::memcpy(buf_ + date_off_, date.data(), date.size());
                date_len_ = date.size();
                date_sec_ = now_sec;
            }
        }

        std::string_view
        view() const noexcept
        {
            return ready_ ? std::string_view(buf_, len_) : std::string_view {};
        }
        std::string_view
        server_value() const noexcept
        {
            return ready_ ? std::string_view(buf_ + server_off_, server_len_) : std::string_view {};
        }
        std::string_view
        date_value() const noexcept
        {
            return ready_ ? std::string_view(buf_ + date_off_, date_len_) : std::string_view {};
        }

      private:
        void
        rebuild(std::string_view server, std::time_t now_sec)
        {
            auto const date = format_date(now_sec);
            std::size_t pos = 0;
            auto append = [&](std::string_view s)
            {
                assert(pos + s.size() <= max_size);
                std::memcpy(buf_ + pos, s.data(), s.size());
                pos += s.size();
            };
            append("Server: ");
            server_off_ = pos;
            server_len_ = server.size();
            append(server);
            append("\r\nDate: ");
            date_off_ = pos;
            date_len_ = date.size();
            append(date);
            append("\r\n");
            len_ = pos;
            date_sec_ = now_sec;
            ready_ = true;
        }

        char buf_[max_size] {};
        std::size_t len_ = 0;
        std::size_t server_off_ = 0;
        std::size_t server_len_ = 0;
        std::size_t date_off_ = 0;
        std::size_t date_len_ = 0;
        std::time_t date_sec_ = 0;
        bool ready_ = false;
    };
} // namespace httplib::http
