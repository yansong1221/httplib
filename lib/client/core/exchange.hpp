#pragma once
#include "http/body_segment.hpp"
#include "http/message.h"
#include "httplib/forward.hpp"
#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/awaitable.hpp>
#include <boost/asio/buffer.hpp>
#include <boost/system/error_code.hpp>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>

namespace httplib::client
{
    /**
     * @brief 客户端单个请求/响应交换的协议无关数据面接缝。
     *
     * 业务侧（request / lazy_request / response / 重定向与重试策略）只依赖本接口，
     * 不感知底层是 HTTP/1 连接、HTTP/2 流还是 HTTP/3 流。协议前端负责自己的
     * 线协议解析与分帧：
     *   - HTTP/1 前端：request_serializer、picohttpparser 响应解析、chunked / Content-Length；
     *   - HTTP/2 / HTTP/3 前端：各自的帧解析、HPACK/QPACK、流控与重置。
     *
     * 语义契约：
     *   - write_request_head() 只写请求头；write_request_body(data, false) 结束本次
     *     请求体；具体分帧、流控、帧拆分都由协议前端处理；
     *   - read_response_head() 完成后 response_message() 可读；read_response_body()
     *     返回写入字节数，0 表示响应体结束（response_body_done() 应为 true）；
     *   - 调用方在 executor() 上可串行调用；实现可自行把操作投递到其内部 strand，
     *     保证与并发的 cancel/finish 等生命周期调用互斥。
     *
     * 单飞槽位由前端维护：一个交换持有一个写槽位（从 begin_exchange 到响应头
     * attach_response 或显式 release_request），随后持有读槽位（到响应体完成
     * finish_response 或 cancel）。
     */
    class client_exchange
    {
      public:
        virtual ~client_exchange() = default;

        /// 当前交换所属的执行器。
        virtual net::any_io_executor executor() const noexcept = 0;

        // ---- 请求写（协议前端负责线格式、分帧与流控）----

        /// 写出请求头。headers_only 表示调用方不会继续写请求体（如 HEAD 语义）。
        virtual net::awaitable<void> write_request_head(httplib::http::request_message& msg,
                                                        bool headers_only,
                                                        boost::system::error_code& ec)
            = 0;

        /// 延迟写出请求头：允许协议前端把头部字节与首个 body 批次合并成一次写出。
        /// 调用后头部可能在内存中尚未上线，调用方必须随后通过 write_request_body /
        /// write_request_body_batch(..., false) 驱动写出；默认实现保持立即写头。
        virtual net::awaitable<void>
        write_request_head_deferred(httplib::http::request_message& msg, boost::system::error_code& ec)
        {
            co_await write_request_head(msg, false, ec);
        }

        /// 写出一块请求体；more == false 表示本次请求体结束。
        virtual net::awaitable<void> write_request_body(net::const_buffer data,
                                                        bool more,
                                                        boost::system::error_code& ec)
            = 0;

        /// 写出一批有序请求体段；more == false 表示本次请求体结束。默认逐段退化为
        /// write_request_body，协议前端可以覆盖为多缓冲区 scatter-gather 或批量成帧。
        /// 段的 keep_alive 在调用返回前由调用方保持，前端若把引用排入异步队列则需自行持有。
        virtual net::awaitable<void>
        write_request_body_batch(std::span<httplib::http::body_segment const> segments,
                                 bool more,
                                 boost::system::error_code& ec)
        {
            if (segments.empty())
            {
                co_await write_request_body(net::const_buffer {}, more, ec);
                co_return;
            }
            for (std::size_t i = 0; i < segments.size(); ++i)
            {
                bool const seg_more = more || i + 1 < segments.size();
                co_await write_request_body(segments[i].data, seg_more, ec);
                if (ec)
                {
                    co_return;
                }
            }
        }

        /// 丢弃/重置当前请求写出状态（请求对象复用或失败重试前调用）。
        virtual void
        reset_request_writer() noexcept
        {
        }

        // ---- 响应读（协议前端解析并填充语义消息）----

        /// 读取并解析响应头。method 供 HTTP/1 等按 HEAD 跳过响应体。
        virtual net::awaitable<void> read_response_head(httplib::http::method method, boost::system::error_code& ec)
            = 0;

        /// 当前响应消息模型（读取响应头成功后有效）。
        virtual httplib::http::response_message& response_message() = 0;
        virtual httplib::http::response_message const& response_message() const = 0;

        /// 响应体长度（若线协议/头部给出）；未知时为空。
        virtual std::optional<std::uint64_t> response_content_length() const = 0;

        /// 响应体是否已经读完（同步查询，供 is_body_done() 快路径使用）。
        virtual bool response_body_done() const = 0;

        /// 读取解帧后的响应体字节到 buf；返回写入字节数，0 表示响应体结束。
        virtual net::awaitable<std::size_t> read_response_body(net::mutable_buffer buf, boost::system::error_code& ec)
            = 0;

        // ---- 生命周期 / 单飞槽位 ----

        /// 死连接重试：关闭当前底层连接但保留写槽位，随后可复用同一交换重发。
        virtual net::awaitable<void> reset_for_retry() = 0;

        /// 取消当前交换（关闭底层连接并释放槽位）；可从任意线程调用。
        virtual void cancel() noexcept = 0;

        /// 请求写出结束（成功或失败）后释放写槽位，但不再附加响应。
        virtual void release_request() noexcept = 0;

        /// 响应头到达：清除写槽位并登记读槽位（token 通常为 response::impl）。
        virtual void attach_response(std::shared_ptr<void> response_token) = 0;

        /// 响应体物化/读取完成后清除读槽位。
        virtual void finish_response() noexcept = 0;
    };

    /**
     * @brief body_reader 的响应侧语义视图。
     *
     * 把 client_exchange 的响应消息与 body 状态适配成 body_reader 期望的
     * parser 形态（get / content_length / is_done）。不持有任何协议细节，
     * 因而 HTTP/1、HTTP/2、HTTP/3 前端共用同一套响应体读取栈。
     */
    class exchange_response_view
    {
      public:
        using message_type = httplib::http::response_message;

        explicit exchange_response_view(client_exchange* exchange) noexcept : exchange_(exchange) {}

        message_type&
        get() noexcept
        {
            return exchange_->response_message();
        }

        message_type const&
        get() const noexcept
        {
            return exchange_->response_message();
        }

        std::optional<std::uint64_t>
        content_length() const
        {
            return exchange_->response_content_length();
        }

        bool
        is_done() const
        {
            return exchange_->response_body_done();
        }

      private:
        client_exchange* exchange_ = nullptr;
    };
} // namespace httplib::client
