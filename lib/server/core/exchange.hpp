#pragma once
#include "http/body_segment.hpp"
#include "http/message.h"
#include "httplib/forward.hpp"
#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/awaitable.hpp>
#include <boost/asio/buffer.hpp>
#include <boost/asio/error.hpp>
#include <boost/system/error_code.hpp>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

namespace httplib::server
{
    class trusted_proxies;

    /**
     * @brief 单个请求/响应交换的协议无关数据面接缝。
     *
     * 业务侧（router / middleware / handler / request / response）只依赖本接口，
     * 不感知底层是 HTTP/1 连接、HTTP/2 流还是 HTTP/3 流。协议前端负责自己的
     * 线协议解析与分帧：
     *   - HTTP/1 前端：picohttpparser 请求解析、response_serializer、chunked / Content-Length；
     *   - HTTP/2 / HTTP/3 前端：各自的帧解析、HPACK/QPACK、流控与重置。
     *
     * 请求体的读取与响应体的写出都以「语义字节块」为单位，不暴露任何 HTTP/1
     * parser / serializer 类型。实现必须保证：
     *   - read_request_body() 返回 0 表示请求体结束（request_body_done() 应为 true）；
     *   - write_response_head() 只写响应头，write_response_body(data, false) 结束本次
     *     响应；具体分帧、流控、帧拆分都由协议前端处理；
     *   - 调用方已在 executor() 上；接口本身不做跨线程投递。
     *
     * 本接口刻意只包含协议无关的异步语义读写；单连接协议（如 HTTP/1）的同步写等
     * 传输优化完全属于各自前端内部实现，不通过本接口暴露，也不得进入共享业务层。
     */
    class http_exchange
    {
      public:
        virtual ~http_exchange() = default;

        /// 当前交换所属的执行器。
        virtual net::any_io_executor executor() const noexcept = 0;

        /// 服务端配置的可信代理集合，用于解析客户端真实地址。
        virtual trusted_proxies const* get_trusted_proxies() const = 0;

        // ---- 请求头 / 请求体（由协议前端解析并填充）----

        /// 当前请求的语义消息模型（方法、目标、版本、头部）。
        virtual httplib::http::request_message& request_message() = 0;
        virtual httplib::http::request_message const& request_message() const = 0;

        /// 请求体长度（若线协议/头部给出）；未知时为空。
        virtual std::optional<std::uint64_t> request_content_length() const = 0;

        /// 请求体是否已经读完（同步查询，供 is_body_done() / 空 body 快路径使用）。
        virtual bool request_body_done() const = 0;

        /// 读取解帧后的请求体字节到 buf；返回写入字节数，0 表示请求体结束。
        virtual net::awaitable<std::size_t> read_request_body(net::mutable_buffer buf, boost::system::error_code& ec)
            = 0;

        // ---- 响应写（协议前端负责线格式、分帧与流控）----

        /// 写出响应头。响应体是否会继续由后续 write_response_body 决定；
        /// headers_only 表示 HEAD 等只写头、不写 body 的响应。
        virtual net::awaitable<void> write_response_head(httplib::http::response_message& msg,
                                                         bool headers_only,
                                                         boost::system::error_code& ec)
            = 0;

        /// 为即将跟随 body 的普通响应准备响应头。协议前端可以只装配头而不立即写出，
        /// 等首块 body 到达后把两者合并为同一写批次；流式写头、HEAD 和 1xx 仍必须调用
        /// write_response_head() 立即刷新。默认实现退化为立即写出。
        virtual net::awaitable<void>
        write_response_head_deferred(httplib::http::response_message& msg, boost::system::error_code& ec)
        {
            co_await write_response_head(msg, false, ec);
        }

        /// 写出一块响应体；more == false 表示本次响应结束。
        virtual net::awaitable<void> write_response_body(net::const_buffer data,
                                                         bool more,
                                                         boost::system::error_code& ec)
            = 0;

        /// 写出一批有序 body 段；more == false 表示本次响应结束。默认逐段退化为
        /// write_response_body，协议前端可以覆盖为多缓冲区 scatter-gather 或批量成帧。
        /// 段的 keep_alive 在调用返回前由调用方保持，前端若将引用排入异步队列则需自行持有。
        virtual net::awaitable<void>
        write_response_body_batch(std::span<httplib::http::body_segment const> segments,
                                  bool more,
                                  boost::system::error_code& ec)
        {
            if (segments.empty())
            {
                co_await write_response_body(net::const_buffer {}, more, ec);
                co_return;
            }
            for (std::size_t i = 0; i < segments.size(); ++i)
            {
                bool const seg_more = more || i + 1 < segments.size();
                co_await write_response_body(segments[i].data, seg_more, ec);
                if (ec)
                {
                    co_return;
                }
            }
        }

        /// 丢弃/重置当前响应写出状态（响应对象复用或改写前调用）。
        virtual void
        reset_response_writer() noexcept
        {
        }
    };

    /**
     * @brief body_reader 的服务端语义视图。
     *
     * 把 http_exchange 的请求消息与 body 状态适配成 body_reader 期望的
     * parser 形态（get / content_length / is_done）。不持有任何协议细节，
     * 因而 HTTP/1、HTTP/2、HTTP/3 前端共用同一套请求体读取栈。
     */
    class exchange_request_view
    {
      public:
        using message_type = httplib::http::request_message;

        explicit exchange_request_view(http_exchange* exchange) noexcept : exchange_(exchange) {}

        message_type&
        get() noexcept
        {
            return exchange_->request_message();
        }

        message_type const&
        get() const noexcept
        {
            return exchange_->request_message();
        }

        std::optional<std::uint64_t>
        content_length() const
        {
            return exchange_->request_content_length();
        }

        bool
        is_done() const
        {
            return exchange_->request_body_done();
        }

      private:
        http_exchange* exchange_ = nullptr;
    };
} // namespace httplib::server
