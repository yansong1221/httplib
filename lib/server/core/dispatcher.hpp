#pragma once
#include "httplib/forward.hpp"
#include "server/router_impl.h"
#include <chrono>
#include <cstddef>
#include <memory>
#include <string>

namespace httplib::server
{
    class http_exchange;
    class request;
    class response;
    class server_context;

    /**
     * @brief 协议前端可提供的诊断日志上下文。
     *
     * dispatcher 不感知连接、socket 或协议端点；需要把对端地址写进日志时，
     * 由协议前端通过该回调在日志级别实际启用时才格式化，避免热路径分配。
     */
    struct dispatch_log_context
    {
        void* owner = nullptr;
        std::string (*format_endpoints)(void*) = nullptr;
    };

    /**
     * @brief 协议无关的请求分发管线。
     *
     * 统一承接路由预匹配、100-continue、非 lazy 请求体物化、全局中间件 / 路由
     * 处理器、异常兜底与 lazy 未消费 body 的收口。HTTP/1、HTTP/2、HTTP/3 前端
     * 只负责各自连接/流与交换的创建，然后调用同一个 dispatcher。
     */
    class dispatcher
    {
      public:
        enum class status
        {
            completed,
            /// 协议前端应关闭该连接/重置该流（body 读取或中间响应写出失败）。
            transport_failed,
        };

        struct result
        {
            status state = status::completed;
            bool executed = false;
            std::chrono::milliseconds handler_time {};
        };

        explicit dispatcher(server_context& context) noexcept;

        /// 同步直达快路径：无全局钩子、无 100-continue、空请求体且命中无切面同步
        /// 处理器时直接执行处理器（异常同样收口为 500），省去每请求协程帧与交换
        /// 共享所有权构造。返回 true 表示已完整处理；false 表示应走 @ref dispatch。
        bool try_dispatch_direct(request& req, response& resp);

        net::awaitable<result> dispatch(std::shared_ptr<http_exchange> exchange,
                                        request& req,
                                        response& resp,
                                        dispatch_log_context log_context = {});

      private:
        server_context* context_ = nullptr;
    };
} // namespace httplib::server
