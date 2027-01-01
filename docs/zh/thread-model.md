# 线程与 Strand 模型

> 返回 [README](../../README.md)

本文汇总服务端、客户端、连接池、WebSocket 与下载调度器的并发约束。目的是让「哪段代码在哪个
executor 上跑、哪些状态归谁独占、哪些操作必须串行」有一处可查的说明，而不是散落在各头文件
的注释里。

阅读顺序建议：先看 [1. 三个基本约定](#1-三个基本约定)，再按需要跳到对应组件。

---

## 1. 三个基本约定

### 1.1 协程不等于串行

`co_await` 会让出执行权。**两个 `co_spawn` 出去的协程即使跑在同一个 strand 上，也是交错的**：
它们在 `co_await` 点互相穿插。strand 提供的保证是「不会同时执行」，不是「不会交错」。

因此本项目里凡是「必须连续执行、不能被打断」的状态，都用 mutex 或 atomic 保护，而不是依赖
strand。反过来，凡是「可以交错、但不能同时」的（如 socket 读写），用 strand 或单线程执行器串行就够了。

### 1.2 socket 操作的串行化靠执行器串行，不靠 mutex

所有 `async_read` / `async_write` / `async_read_some` / `async_write_some` 都在目标执行器
上执行，底层 socket 操作期间**不持有任何 mutex**。客户端 HTTP/1 交换把每个语义读写入口
`co_spawn` 到连接 strand 执行；服务端 `http1_session` / `http2_session` 与各自 exchange 的异步读写入口要求调用方
已经在连接所属核的执行器上（该核的 `io_context` 由单线程驱动，同一核上的连接天然串行），
直接 `co_await` 底层 I/O，不再额外 `co_spawn` 一层。这样做的收益是：读写路径上没有锁竞争，
且 `close()` 从任意线程投递进来时会被所属执行器排队到当前 I/O 之后，不会撕裂。

配套的硬性约定：**每个 socket 操作前都要重新 `stream_->load()` 取快照**。并发
`async_close()` 把 `stream_` 置空只会让在途操作以错误码返回，不会空指针解引用。

### 1.3 配置期与运行期

- **配置期**（`run()` 之前，单线程）：路由注册等无锁结构。见 `httplib::server::router` 的
  线程安全说明——router 内部**没有**任何同步，运行期注册路由是未定义行为。
- **运行期可改**：标量配置一律用 `std::atomic`；`compress_predicate`、`form_data_config`、
  `logger` 三者互不相关，各自放在独立的不可变快照槽（`detail::snapshot_store<T>`）中。
  setter 在互斥锁下复制当前值、修改后追加到只增不减的 `deque` 并原子发布裸指针（旧版本
  保留直到 server 析构）；读侧按需做一次无锁裸指针 acquire 读取，不会撕裂，也不产生
  `std::atomic<std::shared_ptr<T>>` 在 libstdc++ 上的自旋锁与引用计数竞争。
- **仅配置期**：`trusted_proxies`、`ssl_context` 只在 `run()` 前替换，请求/连接期直接读
  裸指针或 shared_ptr 引用，不参与运行期同步。

---

## 2. 服务端 `http_server`

### 2.1 监听 acceptor 与接受循环

```
自持模式：
core 0: io_context（1 个线程）── acceptor / accept 循环 / sessions / timeout_scheduler
core 1: io_context（1 个线程）── acceptor / accept 循环 / sessions / timeout_scheduler
...

借用模式（外部执行器 ex，可多线程驱动）：
strand 0 ── acceptor / accept 循环 / sessions / timeout_scheduler
strand 1 ── acceptor / accept 循环 / sessions / timeout_scheduler
```

`http_server(std::size_t io_threads = 1)` 自行创建并拥有每核 worker `io_context` 与工作
线程；`0` 自动探测可用 CPU 数。`http_server(net::io_context&)` 与
`http_server(net::any_io_executor const&, std::size_t concurrency = 1)` 借用调用方已有的
执行器：不创建线程，每个逻辑核是外部执行器上的一条 `make_strand(ex)`，由调用方驱动
`ex`。非 Windows 下两种模式每核拓扑一致：每核一个监听 acceptor、没有独立的 accept 线程；
自持模式每核 `io_context` 只由自己的一个线程驱动，借用模式的核状态只在该核 strand 内
访问，因此同一核上的连接读写、abort 天然串行，不同核之间完全并行，不需要每连接 strand。
`executor()` / `executors()` 返回各核执行器（自持模式由服务器持有，借用模式是外部
执行器上的 strand）。

非 Windows 下 `listen()` 为每核创建绑定同一地址端口的监听 acceptor（`port == 0` 时首核先
绑定拿到端口，其余核绑同一端口）。`async_run()` 在每核启动接受循环：核执行器只在本核
acceptor 上 `async_accept`，接受后调用 `install_session()` 就地 `assign()` socket、
构造连接前端（`protocol_detector` 或纯明文直达时的 `http1_session`）并 `co_spawn(conn->run())`，不跨核投递。控制协程（`run()` / `stop()`）与
`stop_event_` / `session_event_` 挂在 core 0 的执行器上，与 core 0 接受循环共线程串行。

Windows 下只在 core 0 建立一个监听 acceptor（不再多绑定同端口）：接受循环在 core 0 上
`async_accept`，接受后释放 native fd 并轮询投递到目标核 strand，由目标核调用
`install_session()` 完成 `assign()`（跨 `io_context` 的句柄此时重新关联到目标核 IOCP）、
构造连接前端（`protocol_detector` 或纯明文直达时的 `http1_session`）并 `co_spawn(conn->run())`。连接自登记起仍固定归属目标核。借用模式下
接受与各核 strand 共享外部执行器，分发路径相同。

借用模式下服务器不拥有外部执行器：停机只关闭自己的 acceptor、停时间轮并 abort 会话，
不调用外部 `io_context::stop()`；`~http_server()` 只投递停止请求即返回，调用方须等
`stop()` 的 future 就绪后再销毁外部执行器。

平台差异只在监听方式与绑核：

- **Linux / BSD / macOS**：设置 `SO_REUSEPORT`，内核按四元组哈希把新连接分发到各核；Linux
  上自持模式的 worker 线程启动时还会按 affinity 掩码逐个绑到不同 CPU（绑定失败静默跳过）。
- **Windows**：没有 `SO_REUSEPORT`，且多监听同端口不保证负载均衡，因此使用 single
  acceptor 并由 core 0 接受后轮询投递到各核，避免连接集中到单个 acceptor；socket 句柄在
  目标核 `assign()` 时重新关联到该核的 IOCP。

### 2.2 `sessions` 只归所属核线程

每核持有一个侵入式 `session_list` 与 `stopping` 标志，两者都只在核线程读写，无需加锁。
`co_spawn(conn->run())` 之前完成注册，保证停机排空一定看到所有已接受会话；`conn->run()`
的完成回调调用 `unlink_session()` 注销并递减全局原子计数 `active_sessions_`，归零时通知
`session_event_`。`async_run()` / `async_stop()` 只通过 `active_sessions_` 原子量与
`util::async_event`（内部并发 channel + 锁）跨线程观察排空状态。

### 2.3 停机时序

`http_server::stop()` / `async_stop()` 可从任意线程调用，内部 `co_spawn` 到控制执行器（core 0 线程）：

1. 向每核 `post` 回调：在本核线程取消并关闭本核 acceptor（打断挂起的 `async_accept`），设置 `stopping` 并中止在途会话；尚未登记的连接会因 `stopping` 直接关闭 fd。之后不再有新连接
2. `co_await stop_event_.wait()` —— `async_run()` 退出时关闭

`async_run()` 侧在启动阶段对每核依次 `co_await core->scheduler->async_start()`
（`single_threaded` 时间轮的无锁分片操作必须回到所属核线程执行并等待完成）；accept 循环
全部返回后按顺序做：

```
accept 循环结束
  → while (active_sessions_ != 0) co_await session_event_.wait();  // 排空在途会话
  → 每核 co_await core->scheduler->async_stop();                    // 同样回到所属核线程执行
  → router_backend_->reset();                                      // 此时确无并发读者
  → running_ = false;
```

`router_backend_->reset()` 之所以不需要锁：accept 已停 ⇒ 不会再有新会话；
`active_sessions_` 归零 ⇒ 所有连接协程都已结束。这是 router 能安全裸奔的前提。

### 2.4 `http1_session::abort()` / `protocol_detector::abort()` 不跨线程碰 socket

`http1_session::abort()`（`lib/server/http1/http1_session.cpp`）与 `protocol_detector::abort()`
（`lib/server/core/protocol_detector.cpp`）先 `abort_.exchange(true)` 做幂等门闩，
再按当前 state 分支关闭对应 socket / 取消任务。它们只在所属核线程上被调用
（`async_stop` 投递到核线程的停机回调），因此可直接操作连接资源。

### 2.4.1 HTTP/2 前端的线程约束

`http2_session`（`lib/server/http2/`）与 `http1_session`（`lib/server/http1/`）是平级前端，
共用同一条连接槽位；中立的 `protocol_detector`（`lib/server/core/`）完成 TLS/ALPN/h2c 判定后
通过 `handoff_connection()` 在所属核线程上同步摘旧挂新，`active_sessions` 计数不变。连接前端经
`server_connection` 基类挂入每核 `session_list`；读循环、写循环与每条 stream 的 handler 协程
都只在该核的单线程执行器上 `co_await` 协作，不加锁。每条 stream 的 `http2_exchange` 也只在该
核线程访问，其读/写超时经时间轮回调同样回到该核线程。`abort()` 只提交 `GOAWAY` 并唤醒写
循环，由写循环冲刷完待发帧后再关闭 socket，不在调用线程直接操作 socket。

### 2.5 request / response / writer 的线程与使用窗口

`http1_session` / `http2_session` 的 `read_*` / `write_*` 直接在调用方当前协程上执行，要求调用方本身就在所属核
执行器上；这**只串行化 I/O**，不保护对象内存状态：`request` / `response` 的 headers、
私有 HTTP message、serializer，以及 `stream_writer` / `sse_writer` / `ndjson_writer` 的
`mode_` 都没有同步。

契约：

- handler 在所属核执行器上执行；`request`、`response` 及其所有 writer 都只在该执行器上访问。
- 需要跨线程写入时，调用方必须自行 `post` / `net::dispatch` 回该执行器，且不能与 handler 并发。
- 使用窗口：`request` / `response` 及其 lazy reader / writer 必须在 handler 协程返回前用完，
  不得移入 detached / 延迟协程带出 handler。handler 返回后连接进入下一请求，`http1_session`
  的 `buffer_` / parser 会被复用；跨窗口读写会与下一请求竞争同一缓冲。
  `response` 销毁后 writer 返回 `operation_aborted` 只是兜底，不是跨窗口使用的许可。
- `response::create_stream_writer()` 的懒初始化缓存（`stream_writer_`）同样受此约束，不为它单独加锁。

---

## 3. 客户端 `http_client`

### 3.1 分层与执行器

客户端分为三层：

- **策略/业务层**：`http_client::impl` 只持有逻辑端点配置（与前端共享
  `std::shared_ptr<client_config>`）、重定向与重试策略；`request` / `response` /
  `lazy_request` 只通过协议无关接口 `client_exchange` 做语义读写，不感知 HTTP/1 序列化器、
  HTTP 解析器或 socket。
- **协议前端**：`client_frontend`（实现有 `http1_frontend`、`http2_frontend` 以及 TLS
  `http1 | http2` 时的 `protocol_selector`）负责连接、协议协商、交换分配与连接级生命周期。
  前端不直接持有 strand/resolver，而是组合持有一个共享的 `client_connection`
  （`lib/client/core/connection.*`）：strand、resolver、host/port/scheme、`stream_` 原子快照、
  惰性 TCP/TLS 建连（可带 ALPN）、关闭、存活探测、限速与连接阶段超时都在这里；前端把
  `executor()` 委托给连接 strand。`protocol_selector` 在首次建连时按 ALPN 选中 `h2` 或回落到
  HTTP/1.1，再把交换转发给对应的子前端。
- **协议交换**：`client_exchange`（实现有 `http1_exchange`、`http2_exchange`）承担单个
  请求/响应交换的线协议细节。HTTP/1 的 serializer / parser / 分帧都在交换内部，每个操作先
  `co_spawn`/`dispatch` 到前端 strand。HTTP/2 的交换只经 `http2_frontend` 的 strand-only 接口
  提交请求、读写缓冲与归还流控，所有会话状态都在连接 strand 上串行访问。

### 3.2 单飞与并发能力

**并发能力由前端决定。** HTTP/1 前端单飞：同一时刻只允许一个交换。`begin_exchange()` 在写
槽位或读槽位仍被占用时返回 `error::already_in_use`。eager 请求（`async_send_request` 及其族）
与 lazy 的 `write_header` 都经 `begin_exchange()` 建立交换，因此都有运行期防护，不再依赖调用方
自觉。HTTP/2 与 HTTP/3 前端多路复用：每次 `begin_exchange()` 分别新建一个 `http2_exchange` /
`http3_exchange` 并分配独立流，可并发多个交换；三个前端均支持 `when_all` 式并发请求。

槽位语义（HTTP/1）：

- **写槽位**：从 `begin_exchange()` 开始，到响应头到达（`attach_response`）或显式
  `release_request` / 写失败 / `cancel` 结束；由 `write_impl_` weak_ptr 标记载体（eager 为交换
  对象自身，lazy 为 writer）。
- **读槽位**：响应头到达时登记（`response::impl`），到响应体读完（`finish_response`）或响应
  销毁（`cancel` 并关闭连接）结束；由 `read_impl_` weak_ptr 跟踪。

槽位身份另外记录裸 token 指针用于在不锁弱引用的前提下按身份释放，避免地址复用误匹配。
`cancel_exchange()` 摘除**取消那一刻**的流再投递关闭，不能直接 `close_on_strand()`——延迟执行
的关闭若读 `stream_` 会误伤重连后新建的流。

**lazy writer 的存活计数** `live_writers_` 独立于交换槽位：writer 一旦创建就占用连接，直到
writer 析构（即使尚未发送或上一次交换已完成）。连接池通过 `has_active_session()` 判断复用
时机：`live_writers_` > 0 或任一槽位仍被占用即视为占用，因为空闲 writer 随时可能再次
`write_header`；连接一旦借给下一个 borrower，旧 writer 就会写到别人的连接上。

### 3.3 `stream_mutex_` 保护单飞槽位

`std::recursive_mutex stream_mutex_`（`lib/client/http1/http1_frontend.hpp`）只保护：
`write_impl_` 与 `read_impl_` 这对 weak_ptr、对应的裸 token 指针，以及 `has_active_session()`
/ `begin_exchange()` / `attach_response_slot()` / `release_*_slot()` / `cancel_exchange()` 对它们的
读写。writer 的存活计数 `live_writers_` 是 atomic，由 writer 构造/析构更新。
**它不保护 socket I/O**——I/O 靠连接 strand；`cancel()` 与 `async_close()` 可从任意线程调用，
槽位匹配在锁内完成，关闭动作投递到 strand 执行。`client_connection` 本身无锁，`stream_` 是
`std::atomic<std::shared_ptr<http_stream>>`，所有写/关闭都在 strand 上完成。

### 3.4 HTTP/2 客户端的并发结构

`http2_frontend` 的全部可变状态（`bridge_`、`streams_`、`exchanges_`、`outgoing_`、`generation_`
等）只在连接 strand 上访问，不加锁。会话建立后 `co_spawn` 两个 detached 协程跑读循环与写循环，
由 `generation_` + `session_active_` 标记会话代次，旧循环退出时不触碰新会话状态。每个
`http2_exchange` 的 strand-only 字段（请求/响应缓冲、状态事件）在连接 strand 上更新，公开的
异步接口由入口 `co_spawn` 到连接 strand（子协程关联该执行器），前端回调无 `co_await`、由前端
strand 循环直接调用；响应体读取后的流控归还也在 strand 上完成。前端以 `weak_ptr` 记录流表，
交换持有前端 `shared_ptr`，避免引用环。每流超时用 `util::async_event` 的 `wait_for`（`overall`
以请求开始时间为固定起点，`step` 每次等待重置，`never` 无限），超时只向该流发
`RST_STREAM(CANCEL)` 并返回 `timed_out`，不关闭连接。会话读/写循环退出或 `close()` 时统一以
错误通知在途交换并关闭底层流。`http3_frontend` 遵循同一 strand 契约（单循环收发 + QUIC
定时器，无独立读/写协程），详见 [HTTP/3](http3.md)。

### 3.5 超时计时

`client_connection` 的 `begin_io()` / `end_io()` / `finish_io()` 按 `client_config::timeout_policy`
（`overall` / `step` / `never`）在 strand 上起停 `http_stream` 的 steady_timer。
`overall_timer_active_` 是 atomic，因为判定需要在读侧也能看到。HTTP/1 在每次操作起停，HTTP/2
在建连阶段使用、会话建立后 `finish_io()` 解除，改为逐流 `async_event::wait_for` 计时。

### 3.6 契约：必须在连接空闲时调用的接口

以下接口做**同步** socket 操作或读 socket 状态，调用时连接必须空闲（无在途请求、无未读完的
lazy 响应），且不得与 `close()` 并发：

| 接口 | 说明 |
| --- | --- |
| `is_alive()` / `async_is_alive()` | 同步 `MSG_PEEK` 探测 TCP 层 FIN/RST，与在途 async I/O 并发操作同一 socket 不允许 |
| `is_open()` | 读 socket open 标志。`stream_` 是原子快照，但探测本身不是线程安全的（Asio shared socket 约定）；最坏返回过期值、不会崩溃 |
| `set_download_rate_limit()` / `set_upload_rate_limit()` | 内部投递到 strand 与 `plain_stream` 的限速记账串行化，但请求在途时改语义上不安全 |

`close()` / `async_close()` 可从任意线程调用（内部投递到前端 strand），但**不要在 io 线程的
处理函数里对 `close()` 返回的 future `.get()`**——会死锁，用 `async_close()`。

---

## 4. 连接池 `http_client_pool`

池维护自己的 strand（`ticker(net::make_strand(ex))`，`lib/client/client_pool.cpp:63`），
**每个 client 另有自己的 strand**。池 strand 只管池状态（分桶、计数、waiter 队列、ticker），
不碰 socket。

- **归还连接**（`client_handle` 析构）投递到池 strand。
- **驱逐 / teardown** 在 ticker 的 `on_stop()` / 检查周期回调里执行，都在池 strand 上。
- `on_stop()` 的拆除顺序是先 `move` 出所有待关连接并清空池状态，**再**逐个 `conn->close()`
  （`lib/client/client_pool.cpp:272` 起）——此时已不持有任何池状态，避免关闭过程回调重入池。
- `http_client_pool::stop()` 同步翻转 `is_running_` 并取消 ticker 循环，**不等**实际清理；
  清理在 `on_stop()` 里于池 strand 上异步完成。

---

## 5. WebSocket

### 5.1 服务端 `websocket_conn`

写入用 `util::async_mutex write_mutex_` 串行化（`lib/server/websocket_conn_impl.hpp:66`）。
这是**背压**而非无界队列：并发写会互相等待，而不是排进一个无限增长的队列。底层
`httplib::websocket::stream`（`lib/websocket/stream.cpp`）另有内部的 `write_mutex` /
`read_mutex`，用于串行帧写出与「读循环 / `async_close()` 等待对端 close 帧」两类读操作。

### 5.2 客户端 `ws_client`

自带 strand（`lib/client/ws_client_impl.h:73`），收包/发包/回调都在其上。
`async_abort()` 先 `co_await net::dispatch(strand_)` 再 `stream_.exchange(nullptr)` 并
`shutdown` + `close`（`lib/client/ws_client_impl.cpp:468`）。

### 5.3 `action_queue`

公共 `action_queue` 提供可选的 `max_pending`，用于给待投递动作封顶。

---

## 6. downloader 落盘 `disk_writer`

`downloader` 的载荷落盘集中在 `disk_writer`（`lib/client/download/disk_writer.h`），它持有
**每个 downloader 一个**的 strand，并独占一次下载的**唯一**输出文件（`open()` 打开一次，
`write` 不再重新打开）。`write` 先 `net::dispatch` 到该 strand，且文件体内不再 `co_await`，
因此同一次下载的写入彼此串行（不同 downloader 之间仍并行）。网络协程只负责
`co_await disk_.write(...)`，不直接触碰文件。

---

## 7. 速查：各组件的并发原语

| 组件 | strand | mutex | atomic | 备注 |
| --- | --- | --- | --- | --- |
| `server::impl` | —（控制协程在 core 0 线程上） | — | 超时/压缩/表单/可信代理 | 每核独立 `io_context` 与时间轮；会话链表按核线程独占、无锁；每核接受循环与 core 0 控制协程共线程串行 |
| `http1_session` / `protocol_detector` / `http2_session` | — | — | — | 运行在所属核线程上；`abort()` 由核线程停机回调调用 |
| `websocket_conn` | — | `write_mutex_` | — | 背压式串行写；idle 到期回调切回所属核执行器 |
| `http1_frontend` | `strand_` | `stream_mutex_`（仅单飞槽位） | 配置/超时/`stream_`/`live_writers_` | 单飞由前端裁决；eager 与 lazy 均经 `begin_exchange` |
| `client_pool` | 池 strand | — | 计数 | 不碰 socket |
| `ws_client::impl` | `strand_` | — | `stream_` | 收发同 strand |
| `disk_writer` | `strand_`（每 downloader 一个） | — | — | 载荷写入在 strand 上串行；单一输出文件 |
| `server::router` | **无** | **无** | — | 仅配置期可写 |

---

## 8. 常见误区

- **「都 `co_spawn` 到 strand 了，那两个协程不会交错」** —— 错。`co_await` 点就会交错。
  跨 `co_await` 的不变量必须用 mutex/atomic 保护。
- **「`stream_` 是原子的，所以随便关」** —— 原子只保证指针读取不撕裂。`exchange(nullptr)`
  与在途 `async_read` 并发是**设计允许**的（后者以错误码返回），但同步 PEEK 之类操作不行。
- **「`stop()` 返回了连接就都关了」** —— 池的 `stop()` 不同步等清理；server 的
  `async_stop()` 会等 `stop_event_`。
- **「router 有锁」** —— 已经没有。运行期注册路由是 UB，见 `router.hpp` 的类级说明。
