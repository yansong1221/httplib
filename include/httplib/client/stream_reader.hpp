#pragma once
#include "httplib/export.hpp"
#include "httplib/forward.hpp"
#include <boost/asio/awaitable.hpp>
#include <boost/json/value.hpp>
#include <boost/system/error_code.hpp>
#include <boost/system/result.hpp>
#include <chrono>
#include <memory>
#include <string>

namespace httplib::client
{

    /**
     * @brief 流式读取 `text/event-stream` 响应的事件。
     *
     * 由 @ref response::create_sse_reader "response::create_sse_reader()" 创建；
     * 请求须以 lazy body 模式发送。解析器按 SSE 规范处理空行分隔、多行 data、
     * CRLF、注释行，并在流结束时补发最后一个没有空行结尾的事件。
     *
     * 典型用法：先查 @ref is_done，再调 @ref read_event，直到返回错误或流结束。
     *
     * @par 结束语义
     * 流结束且无待交付事件时 @ref read_event 返回 `errc::no_message`，@ref is_done
     * 随之成立。空的 `sse_event`（如只有 `retry` 的空事件）是合法记录，不再充当
     * EOF 哨兵，不能用它判断流结束。
     */
    class HTTPLIB_API sse_reader
    {
      public:
        /// \brief 一条 SSE 事件的字段，对应规范里的同名 data / id / event / retry 行。
        struct sse_event
        {
            std::string id;                          ///< `id:` 行，最近一次指定的事件 ID。
            std::string event;                       ///< `event:` 行，事件类型；空串表示默认类型 "message"。
            std::string data;                        ///< 所有 `data:` 行以换行拼接后的 payload。
            std::chrono::milliseconds retry { 0 };   ///< `retry:` 行，重连时间；0 表示本事件未指定。
        };

        virtual ~sse_reader() = default;

        /// @brief 读取下一条事件；没有事件且流未结束时挂起等待。
        /// @returns 成功为 sse_event；失败为错误码，流结束用 `errc::no_message`。
        virtual net::awaitable<boost::system::result<sse_event>> read_event() = 0;

        /// @brief 流已结束且没有已缓存或待交付的事件时返回 true。
        virtual bool is_done() const = 0;
    };

    /**
     * @brief 逐行读取 NDJSON（每行一个 JSON 值）响应的记录。
     *
     * 由 @ref response::create_ndjson_reader "response::create_ndjson_reader()" 创建；
     * 请求须以 lazy body 模式发送。空行被跳过，末行不带换行符也算一条记录。
     *
     * 典型用法：先查 @ref is_done，再调 @ref read，直到返回错误或流结束。
     *
     * @par 结束语义
     * 流结束且无残留时 @ref read 返回 `errc::no_message`，@ref is_done 随之成立。
     * JSON `null` 是合法记录（RFC 7464 keep-alive 行），不能用作 EOF 哨兵。
     */
    class HTTPLIB_API ndjson_reader
    {
      public:
        virtual ~ndjson_reader() = default;

        /// @brief 读取下一条 JSON 记录；没有完整行且流未结束时挂起等待。
        /// @returns 成功为 boost::json::value；解析失败或流结束为错误码，
        ///          流结束用 `errc::no_message`。
        virtual net::awaitable<boost::system::result<boost::json::value>> read() = 0;

        /// @brief 流已结束且缓冲区无残留记录时返回 true。
        virtual bool is_done() const = 0;
    };
} // namespace httplib::client
