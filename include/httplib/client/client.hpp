#pragma once
#include "httplib/client/fwd.hpp"
#include "httplib/client/request.hpp"
#include "httplib/client/response.hpp"
#include "httplib/export.hpp"
#include "httplib/forward.hpp"
#include "httplib/fs.hpp"
#include "httplib/http/protocol.hpp"
#include "httplib/url/scheme.hpp"
#include <boost/asio/awaitable.hpp>
#include <future>
#include <memory>

namespace httplib::client
{
    /// 协议位枚举与客户端共用的公共词汇；保留 client 命名空间别名。
    using ::httplib::has_protocol;
    using ::httplib::http_protocol;
    using ::httplib::operator&;
    using ::httplib::operator|;

    /**
     * \brief HTTP 客户端逻辑端点。
     * \details
     * 一个对象代表一个逻辑端点（host / port / scheme）及其策略配置；底层连接、
     * 协议协商与并发能力由协议前端决定。当前实现使用 HTTP/1 前端：一个对象对应
     * 一条底层 TCP/TLS 连接，所有异步操作返回 awaitable，并在客户端自己的 strand
     * （由构造传入的 executor 派生的 \c net::strand）上串行执行；连接在首次发送
     * 请求时惰性建立（DNS 解析、握手、TLS 等），\ref close 之后再次发送会自动重连。
     * 非池化场景建议配合 \ref http_client_pool 复用连接。未来接入 HTTP/2、HTTP/3
     * 前端后，同一逻辑端点可在多条流上并发交换，具体并发度由前端决定。
     *
     * \par 单飞与并发能力
     * 并发约束按前端能力决定而非对所有协议固定。HTTP/1 前端同一时刻只允许一个
     * 交换：在前一请求仍在写或等待响应头、或已有交换的响应体尚未读完时，新请求
     * （包括 eager 请求与 lazy 的 \c write_header）返回
     * \c client::error::already_in_use。lazy 请求的 writer 存活期间始终占用连接
     * （即使尚未发送或上一次交换已完成），释放 writer 后才解除占用。支持多路复用
     * 的前端可为每个请求分配独立流，并允许同一 client 并发多个请求。
     *
     * \par 线程安全
     * 不可拷贝。除标注「可任意线程调用」的配置接口外，其余接口建议在连接空闲时
     * （无在途请求、无未读完的 lazy 响应）调用；底层串行化由协议前端的执行器承担。
     *
     * \note 完整 strand 拓扑、超时计时与「必须空闲时调用」的接口清单见仓库根目录的
     *       \c docs/zh/thread-model.md。
     */
    class HTTPLIB_API http_client
    {
      public:
        /**
         * \brief 超时策略。
         * \details \c overall：整个请求（连接 + 发送 + 接收）共用一个总时限；
         * \c step：每个 I/O 步骤独立计时；\c never：不设超时。
         */
        enum class timeout_policy
        {
            overall,
            step,
            never
        };

        /**
         * \brief 响应体读取方式。
         * \details \c eager：\ref async_send_request 返回前已读完整响应体，返回后连接
         * 即可用于下一个请求。\c lazy：仅完成响应头解析即返回，响应体按需读取
         * （见 \ref response 的 \c read_* / 流式读取接口）。lazy 必须先把响应体读完
         * （或让响应对象析构——析构会关闭连接）才能发起下一个请求。
         */
        enum class body_mode
        {
            eager,
            lazy
        };
        using response_result = boost::system::result<response>;

      public:
        /// \brief 创建一个客户端。
        /// \param ex 客户端使用的 io_context 或其 executor。
        /// \param host 主机名，用于 DNS 解析与 Host 头。
        /// \param port 端口。
        /// \param s 传输方案（\ref httplib::url::scheme）：\c url::scheme::tls 走 HTTPS，默认 \c url::scheme::plain。
        explicit http_client(net::io_context& ex,
                             std::string_view host,
                             uint16_t port,
                             httplib::url::scheme s = httplib::url::scheme::plain);
        explicit http_client(net::any_io_executor const& ex,
                             std::string_view host,
                             uint16_t port,
                             httplib::url::scheme s = httplib::url::scheme::plain);

        /// \brief 从 URL 创建客户端。
        /// \param url HTTP(S) URL（如 \c https://api.example.com:8443/base ），解析出 host、port、ssl。
        /// \throws boost::system::system_error `client::error::invalid_url`（URL 无法解析）。
        explicit http_client(net::io_context& ex, std::string_view url);
        explicit http_client(net::any_io_executor const& ex, std::string_view url);

        ~http_client();

        /// \brief 设置超时策略。可任意线程调用；对在途请求仍生效（overall 模式）。
        void set_timeout_policy(timeout_policy const& policy);

        /// \brief 设置请求超时时长。可任意线程调用；在 \c overall / \c step 策略下生效。
        void set_timeout(std::chrono::steady_clock::duration const& duration);

        /// \brief 返回主机名。
        std::string_view host() const;

        /// \brief 返回端口。
        uint16_t port() const;

        /// \brief 是否使用 TLS。
        httplib::url::scheme scheme() const;

        /// \brief 返回当前日志器。
        std::shared_ptr<spdlog::logger> logger() const;

        /// \brief 设置日志器。可任意线程调用。
        void set_logger(std::shared_ptr<spdlog::logger> logger);

        /// \brief 设置最大重定向次数。可任意线程调用；`0` 表示不跟随重定向。
        void set_max_redirects(int n);

        /// \brief 是否校验服务端证书。可任意线程调用；仅 SSL 连接生效。
        void set_verify_ssl(bool verify);

        /// \brief 设置 CA 证书（PEM 格式）。可任意线程调用；仅 SSL 连接生效。
        /// \details 原子替换内部证书快照，对在途请求的后续（重连）也生效。
        void set_ca_cert(std::string_view cert);

        /**
         * \brief 选择客户端使用的 HTTP 协议集合。
         *
         * 非并发配置接口：不得与在途请求或存活的 lazy writer 并发；切换协议会关闭
         * 旧前端的已有连接（含空闲连接与 HTTP/2 会话），后续请求按新协议重新建连。
         * 重定向派生出的新端点继承该配置。默认（未调用或传 `http_protocol::none`）
         * 保持兼容的 HTTP/1.1 行为。
         *
         * 连接池按 (origin, protocols) 管理连接：通过池借出时请在 `async_acquire()` 指定
         * 协议策略；池在新建与归还连接时会把它重置为该策略，借出后手动修改会在归还时被覆盖。
         *
         * 明文端点只接受 `http1` 或 `h2c`（客户端不做 h2c Upgrade/嗅探，二者不能
         * 同时选择）；TLS 端点接受 `http1`、`http2`、`http1 | http2`（后者通过 ALPN
         * 优先协商 h2，未选中 h2 时回落 HTTP/1.1），或单独的 `http3`（QUIC
         * prior-knowledge，不做 Alt-Svc 自动升级，也不能与 `http1`/`http2` 混用）。
         *
         * @param protocols 协议集合。
         *
         * @throws std::invalid_argument 协议集合与端点传输方式不匹配，或包含未知位。
         * @throws boost::system::system_error 选择 `http2`/`h2c` 但库未启用 HTTP/2，
         *                                   选择 `http3` 但库未启用 HTTP/3，或 TLS 选择
         *                                   `http2`/`http3` 但库未启用 SSL。
         */
        void set_http_protocol(httplib::http_protocol protocols);

        /// \brief 设置响应头解析上限（字节）。可任意线程调用；超出时报错关闭连接。
        void set_header_limit(std::uint32_t limit);

        /// \brief 设置响应体上限（字节）。可任意线程调用；超出时报错关闭连接。
        void set_body_limit(std::uint64_t limit);

        /// \brief Cap the response-body (download) throughput for this connection, in
        /// bytes per second. A value of 0 means unlimited. Backed by the stream's
        /// read rate limit.
        ///
        /// Contract: must not be called while a request is in flight on the same
        /// client（更新活连接的 rate_policy，与在途读写并发不安全）。空闲时设置，
        /// 或在对连接发起请求之前设置。
        void set_download_rate_limit(std::uint64_t bytes_per_second);

        /// \brief Cap the request-body (upload) throughput for this connection, in bytes
        /// per second. A value of 0 means unlimited. Backed by the stream's write
        /// rate limit.
        ///
        /// Contract: 同 set_download_rate_limit，请求在途时调用不安全。
        void set_upload_rate_limit(std::uint64_t bytes_per_second);

        /// \brief 异步关闭底层连接（阻塞式包装）。
        /// \details 可在任意线程调用，内部把关闭动作投递到 strand 执行并向 future 就绪。
        /// 注意：在 io 线程的处理函数里对该 future \c .get() 会死锁（完成回调与当前
        /// 线程互相等待），应使用 \ref async_close。
        std::future<void> close();

        /// \brief 异步关闭底层连接的协程版本。
        net::awaitable<void> async_close();

        /// \brief 当前是否仍有已打开的底层连接。
        /// \details 连接句柄以原子快照读取；对底层 socket open 标志的探测是标量读，
        /// 与 open 状态的并发写（如 \ref async_close 中的 close()）在实践上安全（最坏
        /// 返回过期值、不会崩溃），但按 Asio 约定（shared socket: unsafe）不属于
        /// 线程安全。建议仅在连接空闲时调用。
        bool is_open() const;

        /// \brief 是否存在未结束的 lazy 会话。
        /// \details 以下任一成立即为 \c true：本 client 上还有存活的 lazy_request（即使
        /// 尚未发送——它随时可能开始写）、已开始发送且响应头未到、或响应体未读完。
        /// 因此“持有 writer”本身就是占用连接：归还池 handle 前应先释放所有 writer。
        /// 供连接池判断连接是否已可复用；返回 \c false 才可安全发起下一个请求。
        /// 可任意线程调用。
        bool has_active_session() const;

        /// \brief 探测对端连接是否存活（TCP 层 FIN/RST 检测，MSG_PEEK）。
        /// \returns future 在连接存活时回 \c true。
        /// \details Contract：只能在连接空闲时调用（requests/读写未在途，且不与
        /// close() 并发）。探测是对底层 socket 的同步 PEEK，与在途 async I/O 并发
        /// 操作同一 socket 是不允许的。
        std::future<bool> is_alive() const;

        /// \brief \ref is_alive 的协程版本。Contract 同上：连接必须空闲。
        net::awaitable<bool> async_is_alive() const;

      public:
        /// \brief 创建一个可延迟发送的请求对象（lazy）。
        /// \details 每次调用返回新对象。返回的 \ref lazy_request 绑定到本 client：
        /// 在其上发送时写请求体走独立缓冲，与 \ref async_send_request 互斥。
        /// 请求互斥由前端裁决：HTTP/1 单飞，两个 writer 并发使用、同一 writer 在上一条
        /// 响应未读取前再次发送，或上一个响应体未读完就开始下一个请求时，write_header
        /// 返回 \c error::already_in_use；HTTP/2/HTTP/3 多路复用前端为每个请求分配独立流，
        /// 可并发多个 writer（writer 存活期间仍占用连接，见 \ref has_active_session）。
        /// \note writer 存活期间该连接不会被放回池（即使尚未发送）：它随时可能再次
        /// write_header。归还池 handle 前应先释放所有 writer，否则连接会随 writer
        /// 析构而关闭，无法复用；把旧 writer 带出借出窗口后继续使用，会与下一个
        /// borrower 争用同一条连接。
        std::shared_ptr<lazy_request> create_lazy_request();
        // ---- core send ----

        /// \brief 发送一个 HTTP 请求并等待响应。
        /// \param req 请求（含方法、头与请求体）。
        /// \param mode 响应体读取方式，见 \ref body_mode。
        /// \returns \ref response_result：\c response 或 error_code。
        /// \details
        /// Contract：并发能力由协议前端决定——HTTP/1 单飞，HTTP/2/HTTP/3 支持多路复用
        /// （见类文档的「单飞与并发能力」）。\c eager 模式下返回即请求结束；\c lazy 模式下
        /// HTTP/1 必须先读完响应体再发起下一个请求。
        /// 负责：按需连接（含重连）、模板化请求序列化、响应解析、跟随重定向
        /// （次数上限见 \ref set_max_redirects）。
        net::awaitable<response_result> async_send_request(request& req, body_mode mode = body_mode::eager);
        net::awaitable<response_result> async_send_request(request&& req, body_mode mode = body_mode::eager);
        // net::awaitable<response_result> async_send_request(request req, body_mode mode = body_mode::eager);

        // ---- HTTP method shorthands (no body) ----

        /// \brief shorthands：构造一个无请求体的请求并按 eager 发送。
        /// \param path 请求路径。
        /// \param params 附加到路径的查询参数。
        /// \param headers 附加请求头。
        net::awaitable<response_result> async_get(std::string_view path,
                                                  httplib::query::params const& params = {},
                                                  httplib::headers const& headers = httplib::headers());
        net::awaitable<response_result> async_head(std::string_view path,
                                                   httplib::query::params const& params = {},
                                                   httplib::headers const& headers = httplib::headers());
        net::awaitable<response_result> async_post(std::string_view path,
                                                   httplib::query::params const& params = {},
                                                   httplib::headers const& headers = httplib::headers());
        net::awaitable<response_result> async_put(std::string_view path,
                                                  httplib::query::params const& params = {},
                                                  httplib::headers const& headers = httplib::headers());
        net::awaitable<response_result> async_patch(std::string_view path,
                                                    httplib::query::params const& params = {},
                                                    httplib::headers const& headers = httplib::headers());
        net::awaitable<response_result> async_del(std::string_view path,
                                                  httplib::query::params const& params = {},
                                                  httplib::headers const& headers = httplib::headers());
        net::awaitable<response_result> async_options(std::string_view path,
                                                      httplib::query::params const& params = {},
                                                      httplib::headers const& headers = httplib::headers());

        // ---- HTTP method shorthands (with body) ----

        /// \brief shorthands：按给定请求体 + content-type 发送（eager）。
        net::awaitable<response_result> async_post(std::string_view path,
                                                   std::string_view body,
                                                   std::string_view content_type,
                                                   httplib::query::params const& params = {},
                                                   httplib::headers const& headers = httplib::headers());
        net::awaitable<response_result> async_post(std::string_view path,
                                                   boost::json::value&& body,
                                                   httplib::query::params const& params = {},
                                                   httplib::headers const& headers = httplib::headers());
        net::awaitable<response_result> async_put(std::string_view path,
                                                  std::string_view body,
                                                  std::string_view content_type,
                                                  httplib::query::params const& params = {},
                                                  httplib::headers const& headers = httplib::headers());
        net::awaitable<response_result> async_put(std::string_view path,
                                                  boost::json::value&& body,
                                                  httplib::query::params const& params = {},
                                                  httplib::headers const& headers = httplib::headers());
        net::awaitable<response_result> async_patch(std::string_view path,
                                                    std::string_view body,
                                                    std::string_view content_type,
                                                    httplib::query::params const& params = {},
                                                    httplib::headers const& headers = httplib::headers());
        net::awaitable<response_result> async_patch(std::string_view path,
                                                    boost::json::value&& body,
                                                    httplib::query::params const& params = {},
                                                    httplib::headers const& headers = httplib::headers());

        // ---- download ----

        /// \brief 流式下载到文件（自动处理分块与 content-encoding 解压）。
        /// \param method HTTP 方法（GET/HEAD/POST 等）。
        /// \param path 请求路径。
        /// \param save_path 保存路径。
        /// \param headers 附加请求头。
        net::awaitable<response_result> async_download(httplib::http::method method,
                                                       std::string_view path,
                                                       fs::path const& save_path,
                                                       httplib::headers const& headers = httplib::headers());

        class impl;

      private:
        http_client(http_client const&) = delete;
        http_client& operator=(http_client const&) = delete;

        std::shared_ptr<impl> impl_;

        friend class ::httplib::client::response::impl;
        friend class ::httplib::client::request::impl;

        friend std::shared_ptr<impl>& get_impl(http_client& self);
        friend std::shared_ptr<impl> const& get_impl(http_client const& self);
    };

} // namespace httplib::client
