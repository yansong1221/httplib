#pragma once
#include "httplib/export.hpp"
#include "httplib/forward.hpp"
#include "httplib/fs.hpp"
#include "httplib/http/form_data.hpp"
#include "httplib/server/fwd.hpp"
#include "httplib/server/proxy_interceptor.hpp"
#include "httplib/server/proxy_strategy.hpp"
#include "httplib/server/ws_interceptor.hpp"
#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/awaitable.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <cstdint>
#include <functional>
#include <future>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace httplib::server
{
    /**
     * @brief 服务端监听端口允许的 HTTP 协议集合（位枚举）。
     *
     * 用位或组合多个协议并传给 @ref http_server::listen "listen()" /
     * @ref http_server::listen_tls "listen_tls()" 的 @p protocols 参数（省略或传
     * @ref none 时使用兼容默认行为）。传输方式由调用的监听接口决定：
     * `listen()` 为明文，`listen_tls()` 为 TLS，因此 `http2`（TLS + ALPN）只适用于
     * `listen_tls()`，`h2c`（明文 prior knowledge）只适用于 `listen()`。
     *
     * @par 可选特性
     * 选择 `http2`/`h2c` 需要库启用 `HTTPLIB_ENABLED_HTTP2`；未启用时在监听配置阶段
     * 抛出 `protocol_not_supported`，不会静默降级。
     */
    enum class http_protocol : std::uint8_t
    {
        /// 空集合；作为监听参数时表示未指定协议集合，使用兼容默认行为。
        none = 0,
        /// HTTP/1.x，可用于明文与 TLS。
        http1 = 1u << 0,
        /// HTTP/2 over TLS（ALPN `h2`）。
        http2 = 1u << 1,
        /// HTTP/2 over cleartext（prior knowledge）。
        h2c = 1u << 2,
    };

    /// 合并两个协议集合。
    constexpr http_protocol
    operator|(http_protocol a, http_protocol b) noexcept
    {
        return static_cast<http_protocol>(static_cast<std::uint8_t>(a) | static_cast<std::uint8_t>(b));
    }

    /// 求两个协议集合的交集。
    constexpr http_protocol
    operator&(http_protocol a, http_protocol b) noexcept
    {
        return static_cast<http_protocol>(static_cast<std::uint8_t>(a) & static_cast<std::uint8_t>(b));
    }

    /// @p set 是否包含 @p value 的全部协议位。
    constexpr bool
    has_protocol(http_protocol set, http_protocol value) noexcept
    {
        return (static_cast<std::uint8_t>(set) & static_cast<std::uint8_t>(value)) == static_cast<std::uint8_t>(value);
    }

    /**
     * @brief 基于 Boost.Asio 的异步 HTTP 服务器。
     *
     * 服务器默认自行创建并拥有执行器与工作线程；也可通过接受外部 io_context /
     * 执行器的构造函数借用调用方已有的执行器，此时不创建线程。每个逻辑核拥有
     * 自己的会话链表与超时时间轮：自持模式下核是单线程 io_context，
     * 借用模式下核是外部执行器上的一条 strand；连接自登记起固定绑定到该核，由该核
     * 串行推进，不需要每连接 strand，会话链表也无锁。监听方式见 @note。
     *
     * 一个服务器分为两个阶段：配置阶段与运行阶段。
     * @ref run "run()" / @ref async_run "async_run()" 使服务器进入运行
     * 阶段并启动内部工作线程；修改 acceptor 或路由表的成员属于配置阶段，
     * 不与在途请求做同步。
     *
     * @par 线程安全
     * @li <b>配置阶段</b>。以下成员必须在服务器启动前、由同一线程串行调用：
     *     - @ref http_server::listen "listen()"
     *     - @ref http_server::router "router()"
     *     - @ref http_server::set_reverse_proxy "set_reverse_proxy()"
     *     - @ref http_server::set_ws_forward "set_ws_forward()"
     *     - @ref http_server::set_ssl "set_ssl()"
     *     这些成员会修改 acceptor 或路由表，在服务器运行期间调用不安全。
     * @li <b>运行阶段</b>。以下成员可随时从任意线程调用，包括服务器运行
     *     期间。它们内部使用原子量或只读缓存，不影响在途连接：
     *     - @ref http_server::executor "executor()" / @ref
     *       http_server::executors "executors()"
     *     - @ref http_server::local_endpoint "local_endpoint()"
     *     - @ref http_server::read_timeout "read_timeout()" / @ref
     *       http_server::set_read_timeout "set_read_timeout()"
     *     - @ref http_server::write_timeout "write_timeout()" / @ref
     *       http_server::set_write_timeout "set_write_timeout()"
     *     - @ref http_server::logger "logger()" / @ref http_server::set_logger
     *       "set_logger()"
     *     - @ref http_server::set_compress_content_types
     *       "set_compress_content_types()"
     *     - @ref http_server::set_form_data_config "set_form_data_config()"
     *     - @ref http_server::set_header_limit "set_header_limit()" / @ref
     *       http_server::set_body_limit "set_body_limit()"
     *     - @ref http_server::stop "stop()" / @ref
     * http_server::async_stop "async_stop()"
     * @li <b>生命周期</b>。每个实例只允许一个运行周期。运行期间再次调用
     *     @ref run "run()" 会返回 @c already_started 错误码。@ref stop
     *     "stop()" 与 @ref async_stop "async_stop()" 可从任意线程调用，
     *     其返回的 future 在服务器完全停止、所有会话排空后变为就绪。
     *
     * @par 反向代理 location
     * @ref set_reverse_proxy "set_reverse_proxy()" 与 @ref set_ws_forward
     * "set_ws_forward()" 的 @c location 是路由模式，不是裸前缀：@c "/api" 只匹配
     * 精确路径 @c /api，要覆盖 @c /api 下的子路径必须写 @c "/api/*"。该位置只支持
     * 静态前缀（末尾可带 @c *），不支持 @c :param 或 @c {name:regex} 等动态段；
     * 上游路径按字面前缀重写。通配符至少消费一个路径段，因此 @c "/api/*" 不匹配
     * @c /api 本身；需要同时代理两者时，分别注册 @c "/api" 与 @c "/api/*"。
     *
     * @note 每核一个单线程 worker，会话自登记起固定归属某核，无需每连接 strand：
     *       连接内串行、核间并行。非 Windows 下每核一个监听 acceptor，由内核分流；
     *       Windows 只在 core 0 建一个监听 acceptor，接受后轮询投递到各核登记会话。
     *       完整拓扑与停机时序见 \c docs/zh/thread-model.md。
     */
    class HTTPLIB_API http_server
    {
      public:
        class impl;

        using compress_predicate = std::function<bool(std::string_view)>;
        using proxy_interceptor_factory = std::function<std::shared_ptr<proxy_interceptor>(request& req)>;
        using ws_interceptor_factory = std::function<std::shared_ptr<ws_interceptor>(request& req)>;

      public:
        /**
         * @brief 构造一个自持 I/O 上下文的 HTTP 服务器。
         *
         * 服务器为每个 reactor 创建独立的 io_context 与工作线程，不依赖外部
         * 执行器；工作线程在 @ref run "run()" / @ref async_run "async_run()"
         * 首次启动时创建，每个核一个，没有单独的 accept 线程。
         *
         * @param io_threads worker 核数量（也就是线程数）。0 表示自动探测可用
         *                   CPU 数，1 表示单核（默认）。
         */
        explicit http_server(std::size_t io_threads = 1);
        /**
         * @brief 构造一个借用外部 I/O 上下文的 HTTP 服务器。
         *
         * 服务器不创建线程，也不拥有 @p ioc：它把 @p concurrency 个逻辑核分别
         * 绑定到 @p ioc 执行器上的独立 strand，由调用方驱动 @p ioc（例如调用
         * @c ioc.run()）。每个逻辑核仍拥有自己的会话链表、时间轮与空闲扫描，
         * 监听方式与自持模式一致（Windows 为单 acceptor 分发）；核内串行、核间
         * 并行，不同 strand 可并发跑在驱动 @p ioc 的多个线程上。
         *
         * @param ioc 由调用方持有并驱动的 I/O 上下文。
         * @param concurrency 逻辑核数量（即 strand 数量）。0 表示自动探测可用
         *                    CPU 数，1 表示单核（默认）。
         *
         * @warning 调用方负责驱动 @p ioc，并保证它在 @ref stop "stop()" 返回的
         *          future 就绪后再销毁。
         */
        explicit http_server(net::io_context& ioc, std::size_t concurrency = 1);
        /**
         * @brief 构造一个借用任意外部执行器的 HTTP 服务器。
         *
         * 与上一重载相同，只是直接接受任意执行器（例如线程池的、strand 或
         * @c net::any_io_executor）。@p ex 必须由调用方驱动并在服务器停止前
         * 保持存活。
         *
         * @param ex 由调用方持有并驱动的执行器。
         * @param concurrency 逻辑核数量（strand 数量）。0 表示自动探测可用 CPU
         *                    数，1 表示单核（默认）。
         */
        explicit http_server(net::any_io_executor const& ex, std::size_t concurrency = 1);
        /**
         * @brief 销毁 HTTP 服务器。
         *
         * 自持模式在外部线程析构时同步等待 @ref stop "stop()" 完成，并停止内部
         * io_context、回收所有工作线程。
         *
         * @par 内部线程上的析构
         * 若析构发生在服务器自己的 io 线程上（例如 handler 释放了最后一份
         * 持有），不能自等待停止协程，改为尽力而为：停止请求排队，实现由在途
         * 协程的 shared_ptr 维持存活，最后一份引用释放时停止内部 io_context
         * 并回收线程。需要确定性回收时，请把释放动作 post 到服务器之外的线程。
         *
         * @par 借用执行器时的析构
         * 外部执行器可能已停转或尚未被驱动，同步等待停止协程会死锁；因此析构
         * 只投递停止请求即返回。需要确定性回收时，请先等待 @ref stop "stop()"
         * 返回的 future 就绪，再销毁外部执行器。
         */
        ~http_server();

        /**
         * @brief 借用服务器首个 reactor 的执行器。
         *
         * 自持模式下该执行器由服务器内部持有；借用模式下它是外部执行器上的
         * strand，所有权仍属调用方。仅用于投递或构造与服务器共享 reactor 的
         * 客户端等对象；调用方不得依赖其生命周期长于服务器实例。
         *
         * @return 首个 reactor 的执行器。
         *
         * @par 线程安全
         * 可随时从任意线程调用。
         */
        net::any_io_executor executor() const noexcept;
        /**
         * @brief 借用服务器所有 reactor 的执行器。
         *
         * 顺序与 reactor 编号一致；自持模式下所有权仍属于服务器，借用模式下
         * 是外部执行器上的 strand。
         *
         * @return 每核执行器的向量。
         *
         * @par 线程安全
         * 可随时从任意线程调用。
         */
        std::vector<net::any_io_executor> executors() const noexcept;

        /**
         * @brief 绑定到本地端点并开始监听连接。
         *
         * @param host 要绑定的地址，例如 @c "127.0.0.1"。
         * @param port 要绑定的端口。端口为 0 时请求内核分配一个临时端口，
         * 之后可通过 @ref local_endpoint "local_endpoint()" 查询。
         * @param protocols 允许的协议集合，只能包含 @ref http_protocol::http1 与/或
         *                  @ref http_protocol::h2c。仅 `http1` 时直接进入 HTTP/1 前端并跳过
         *                  协议探测；仅 `h2c` 时只接受 HTTP/2 prior knowledge；两者都含时
         *                  按 h2c 前导自动识别并回退 HTTP/1。省略或传 @ref http_protocol::none
         *                  时使用兼容默认行为：若已通过 @ref set_ssl 配置证书，则本端口执行
         *                  明文/TLS 混合探测，否则为明文；默认协议集合为 `http1`，启用 HTTP/2
         *                  时额外允许 `http2` 与 `h2c`。
         *
         * @throws std::invalid_argument @p protocols 包含只适用于 TLS 的 `http2` 位。
         * @throws boost::system::system_error 选择 `h2c` 但库未启用 HTTP/2 支持。
         *
         * @return 指向本服务器的引用。
         *
         * @par 线程安全
         * 配置阶段。必须在服务器启动前调用。
         */
        http_server& listen(std::string_view host, uint16_t port, http_protocol protocols = http_protocol::none);
        /**
         * @brief 绑定到全部接口并开始监听连接。
         *
         * 等价于以 @c "0.0.0.0" 作为 host 的 @ref listen(std::string_view
         * "listen()", uint16_t, http_protocol) 重载。
         *
         * @param port 要绑定的端口；为 0 时由内核分配。
         * @param protocols 允许的协议集合，语义与 host 重载一致。
         *
         * @par 线程安全
         * 配置阶段。必须在服务器启动前调用。
         */
        http_server& listen(uint16_t port, http_protocol protocols = http_protocol::none);
        /**
         * @brief 绑定到本地端点并监听专用 TLS 连接，跳过协议探测。
         *
         * 必须先调用 @ref set_ssl 或 @ref set_ssl_file 配置证书；该端口从接受连接
         * 起直接进入 TLS 握手，不执行 async_detect_ssl，明文连接会在握手阶段失败。
         * 需要同一端口同时服务明文与 TLS 时仍使用 @ref listen。
         *
         * @param host 要绑定的地址，例如 @c "127.0.0.1"。
         * @param port 要绑定的端口；为 0 时由内核分配。
         * @param protocols 允许的协议集合，只能包含 @ref http_protocol::http1 与/或
         *                  @ref http_protocol::http2。TLS 握手通过 ALPN 协商：允许 `http2`
         *                  且客户端选择 `h2` 时进入 HTTP/2 前端；否则仅当允许 `http1` 时进入
         *                  HTTP/1 前端，否则关闭连接。省略或传 @ref http_protocol::none 时使用
         *                  兼容默认行为：默认协议集合为 `http1`，启用 HTTP/2 时额外允许
         *                  `http2`（ALPN 协商）。
         *
         * @throws std::invalid_argument @p protocols 包含只适用于明文的 `h2c` 位。
         * @throws boost::system::system_error 库未启用 SSL、尚未配置证书，或选择 `http2`
         *                                   但库未启用 HTTP/2 支持。
         *
         * @par 线程安全
         * 配置阶段。必须在服务器启动前调用。
         */
        http_server& listen_tls(std::string_view host, uint16_t port, http_protocol protocols = http_protocol::none);
        /**
         * @brief 绑定到全部接口并监听专用 TLS 连接。
         *
         * 等价于以 @c "0.0.0.0" 作为 host 的 @ref listen_tls(std::string_view
         * "listen_tls()", uint16_t, http_protocol) 重载。
         *
         * @param port 要绑定的端口；为 0 时由内核分配。
         * @param protocols 允许的协议集合，语义与 host 重载一致。
         *
         * @par 线程安全
         * 配置阶段。必须在服务器启动前调用。
         */
        http_server& listen_tls(uint16_t port, http_protocol protocols = http_protocol::none);

        /**
         * @brief 启动服务器并返回停止时就绪的 future。
         *
         * 首次调用会启动内部每核工作线程，各自驱动所属 reactor 的 io_context。
         * 本成员不阻塞调用线程。
         *
         * @return 一个 future，在服务器停止后变为就绪，其中携带结果错误码。
         * 若服务器已在运行，该 future 解析为 @c already_started 错误码。
         *
         * @par 线程安全
         * 可从任意线程调用；每个实例只允许一个运行周期。
         */
        std::future<boost::system::error_code> run();
        /**
         * @brief 启动服务器，不阻塞。
         *
         * 等价于 @ref run "run()"，但返回一个可被任意线程 co_await 的
         * awaitable；结果错误码经 @p ec 输出而非作为返回值。
         *
         * @param ec 输出参数。若服务器已在运行，写入 @c already_started；若
         *           某个监听（accept）循环以非 @c operation_aborted 的错误
         *           结束，写入该错误。正常运行停止时不会改写此值，调用前请
         *           先清零。
         *
         * @par 线程安全
         * 可从任意线程 co_await；每个实例只允许一个运行周期。
         */
        net::awaitable<void> async_run(boost::system::error_code& ec);

        /**
         * @brief 请求服务器停止。
         *
         * 停止接受新连接，并中止所有在途会话。
         *
         * @return 一个 future，在服务器完全停止、所有会话排空后变为就绪。
         *
         * @par 线程安全
         * 可随时从任意线程调用。
         */
        std::future<void> stop();
        /**
         * @brief 请求服务器停止，不阻塞。
         *
         * 等价于 @ref stop "stop()"，但返回一个可被任意线程 co_await 的
         * awaitable。
         *
         * @return 一个 awaitable，在服务器完全停止、所有会话排空后完成。
         *
         * @par 线程安全
         * 可随时从任意线程 co_await。
         */
        net::awaitable<void> async_stop();

        /**
         * @brief 获取用于注册 handler 与中间件的 router。
         *
         * @return 指向服务器 router 的引用。
         *
         * @par 线程安全
         * 配置阶段。路由注册不与在途请求同步，必须在服务器启动前完成。router
         * 内部**不加锁**，运行期间修改路由属于未定义行为（详见
         * @ref httplib::server::router 的线程安全说明）。
         */
        httplib::server::router& router();

        /**
         * @brief 获取服务器正在监听的端点。
         *
         * 该值在 @ref listen "listen()" 调用时缓存，之后不再变化；可用于在
         * 绑定端口 0 后查询真实端口。
         *
         * @return 指向缓存的本地端点的引用。
         *
         * @par 线程安全
         * 可随时从任意线程调用。
         */
        tcp::endpoint const& local_endpoint() const;

        /**
         * @brief 设置应用于在途连接的读超时。
         *
         * 超时由连接所属 worker 核的独立时间轮调度，以约 10ms 的粒度生效；实际触发
         * 时刻落在 [dur, dur + 10ms) 内。dur <= 0 等价于在下一个调度 tick 内
         * 超时。超时触发时关闭底层连接，不等待当前读取完成。
         *
         * @par 线程安全
         * 可随时从任意线程调用；对后续读取立即生效。
         */
        void set_read_timeout(std::chrono::steady_clock::duration const& dur);
        /**
         * @brief 设置应用于在途连接的写超时。
         *
         * 与 @ref set_read_timeout 共用所属核的同一时间轮，粒度与 dur <= 0 语义相同。
         * 该超时同时约束 WebSocket 握手响应的写入；握手完成后改由
         * @ref set_websocket_idle_timeout 管理连接空闲。
         *
         * @par 线程安全
         * 可随时从任意线程调用；对后续写入立即生效。
         */
        void set_write_timeout(std::chrono::steady_clock::duration const& dur);

        /**
         * @brief 获取配置的读超时。
         *
         * @par 线程安全
         * 可随时从任意线程调用。
         */
        std::chrono::steady_clock::duration read_timeout() const;
        /**
         * @brief 获取配置的写超时。
         *
         * @par 线程安全
         * 可随时从任意线程调用。
         */
        std::chrono::steady_clock::duration write_timeout() const;

        /**
         * @brief 设置 WebSocket 连接的空闲超时；`0` 表示不启用。
         *
         * 空闲期内收到数据帧或 ping/pong 控制帧都会重置计时。超时后连接被
         * 中止并触发其 close_handler。心跳语义仍由业务层决定，本设置只是
         * 防止静默半开连接长期占用会话表的兜底。
         *
         * @par 线程安全
         * 可随时从任意线程调用；对之后建立的 WebSocket 连接生效。
         */
        void set_websocket_idle_timeout(std::chrono::steady_clock::duration const& dur);
        /**
         * @brief 获取配置的 WebSocket 空闲超时；`0` 表示未启用。
         *
         * @par 线程安全
         * 可随时从任意线程调用。
         */
        std::chrono::steady_clock::duration websocket_idle_timeout() const;

        /**
         * @brief 获取服务器使用的 logger。
         *
         * @par 线程安全
         * 可随时从任意线程调用。
         */
        std::shared_ptr<spdlog::logger> logger() const;
        /**
         * @brief 替换服务器使用的 logger。
         *
         * @par 线程安全
         * 可随时从任意线程调用；对后续日志输出立即生效。
         */
        void set_logger(std::shared_ptr<spdlog::logger> logger);

        /**
         * @brief 替换用于判断某内容类型是否可压缩的谓词。
         *
         * @par 线程安全
         * 可随时从任意线程调用；对后续响应立即生效。
         */
        void set_compress_content_types(compress_predicate predicate);

        /**
         * @brief 替换 multipart 表单数据的解析配置。
         *
         * @param params 表单数据参数，例如保存目录、最大文件大小与最大字段
         * 数。
         *
         * @par 线程安全
         * 可随时从任意线程调用；对后续请求立即生效。
         */
        void set_form_data_config(httplib::form_data::param const& params);

        /**
         * @brief 设置允许的最大 header 大小。
         *
         * @par 线程安全
         * 可随时从任意线程调用；对后续请求生效。
         */
        void set_header_limit(std::uint32_t limit);
        /**
         * @brief 设置允许的最大 body 大小。
         *
         * @par 线程安全
         * 可随时从任意线程调用；对后续请求生效。
         */
        void set_body_limit(std::uint64_t limit);

        /**
         * @brief 配置可信代理来源，决定 request::get_client_ip() 是否采信
         *        X-Forwarded-For。
         *
         * 默认（从未调用本方法）**不信任任何代理**：get_client_ip() 一律返回 TCP
         * 对端地址。`X-Forwarded-For` 的内容完全由客户端填写，直接采信等于允许
         * 任何人自己声明 IP——按 IP 限流、访问日志、审计全部可被伪造。
         *
         * 只有当本机确实部署在反向代理（CDN / nginx / 另一台 httplib 服务器）
         * 之后时才需要配置。此时从 X-Forwarded-For **右往左**跳过同样属于可信
         * 集合的地址，取第一个非可信地址作为真实客户端；全部可信或无法解析时
         * 退回对端地址。
         *
         * @param cidrs CIDR（如 "10.0.0.0/8"）或单个地址（如 "192.0.2.7"）列表。
         *              传空列表等价于取消配置。非法项抛 std::invalid_argument。
         *
         * @par 线程安全
         * 配置阶段。必须在服务器启动前调用。
         */
        void set_trusted_proxies(std::vector<std::string> const& cidrs);

        /**
         * @brief 将 location 路由模式匹配到的请求反向代理到固定的上游 URL。
         *
         * @par location
         * 静态前缀；@c "/api" 只匹配精确路径，覆盖子路径用 @c "/api/*"。
         * 详细规则见类文档的「反向代理 location」。
         *
         * @par 上游超时
         * 上游交换按**空闲**计时：只要上游还在产出（或接收）数据，转发就继续，
         * 流式响应（SSE、分块下载）与慢上传不会被整体时长掐断；相邻两次读/写之间
         * 停顿超过 60 秒才断开连接。
         *
         * @par 线程安全
         * 配置阶段。必须在服务器启动前调用。
         */
        void set_reverse_proxy(std::string_view location,
                               std::string_view url,
                               proxy_interceptor_factory factory = nullptr);
        /**
         * @brief 将 location 路由模式匹配到的请求反向代理，上游由 provider 动态提供。
         * location 规则同上一重载。
         *
         * @par 线程安全
         * 配置阶段。必须在服务器启动前调用。
         */
        void set_reverse_proxy(std::string_view location,
                               std::shared_ptr<upstream_provider> provider,
                               proxy_interceptor_factory factory = nullptr);
        /**
         * @brief 将 location 路由模式匹配到的请求反向代理到一组后端，按 locator 选择。
         * location 规则同上一重载。
         *
         * @par 线程安全
         * 配置阶段。必须在服务器启动前调用。
         */
        void set_reverse_proxy(std::string_view location,
                               std::vector<upstream_backend> backends,
                               upstream_locator locator = upstream_locator::round_robin,
                               proxy_interceptor_factory factory = nullptr);

        /**
         * @brief 将 location 路由模式匹配到的 WebSocket 连接转发到固定的上游 URL。
         *
         * @par location
         * 静态前缀；@c "/ws" 只匹配精确路径，覆盖子路径用 @c "/ws/*"。
         * 详细规则见类文档的「反向代理 location」。
         *
         * @par 线程安全
         * 配置阶段。必须在服务器启动前调用。
         */
        void set_ws_forward(std::string_view location, std::string_view url, ws_interceptor_factory factory = nullptr);
        /**
         * @brief 将 location 路由模式匹配到的 WebSocket 连接转发，上游由 provider
         * 动态提供。location 规则同上一重载。
         *
         * @par 线程安全
         * 配置阶段。必须在服务器启动前调用。
         */
        void set_ws_forward(std::string_view location,
                            std::shared_ptr<upstream_provider> provider,
                            ws_interceptor_factory factory = nullptr);
        /**
         * @brief 将 location 路由模式匹配到的 WebSocket 连接转发到一组后端，按
         * locator 选择。location 规则同上一重载。
         *
         * @par 线程安全
         * 配置阶段。必须在服务器启动前调用。
         */
        void set_ws_forward(std::string_view location,
                            std::vector<upstream_backend> backends,
                            upstream_locator locator = upstream_locator::round_robin,
                            ws_interceptor_factory factory = nullptr);

        /**
         * @brief 使用给定的证书与私钥缓冲区启用 HTTPS/WSS。
         *
         * 需要库以 @c -DHTTPLIB_ENABLED_SSL=ON 构建；未启用时抛
         * @c protocol_not_supported。
         *
         * @throws boost::system::system_error 若库未启用 SSL 支持，或证书/
         * 私钥无法加载。
         *
         * @par 线程安全
         * 配置阶段。必须在服务器启动前调用。
         */
        void set_ssl(std::span<char const> const& cert_file,
                     std::span<char const> const& key_file,
                     std::string passwd = {});
        /**
         * @brief 使用指定路径的证书与私钥文件启用 HTTPS/WSS。
         *
         * 需要库以 @c -DHTTPLIB_ENABLED_SSL=ON 构建；未启用时抛
         * @c protocol_not_supported。
         *
         * @throws boost::system::system_error 若库未启用 SSL 支持，或证书/
         * 私钥无法加载。
         *
         * @par 线程安全
         * 配置阶段。必须在服务器启动前调用。
         */
        void set_ssl_file(fs::path const& cert_file, fs::path const& key_file, std::string passwd = {});

      private:
        http_server(http_server const&) = delete;
        http_server& operator=(http_server const&) = delete;

        std::shared_ptr<impl> impl_;
    };

} // namespace httplib::server
