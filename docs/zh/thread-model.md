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
上执行，底层 socket 操作期间**不持有任何 mutex**。客户端的读写模板内部 `co_spawn` 到连接
strand；服务端 `session` 的读写入口要求调用方已经在连接所属的 strand 上，直接 `co_await`
底层 I/O，不再额外 `co_spawn` 一层。这样做的收益是：读写路径上没有锁竞争，且 `close()` 从任意
线程投递进来时会被所属 strand 排队到当前 I/O 之后，不会撕裂。

配套的硬性约定：**每个 socket 操作前都要重新 `stream_->load()` 取快照**。并发
`async_close()` 把 `stream_` 置空只会让在途操作以错误码返回，不会空指针解引用。

### 1.3 配置期与运行期

- **配置期**（`run()` 之前，单线程）：路由注册等无锁结构。见 `httplib::server::router` 的
  线程安全说明——router 内部**没有**任何同步，运行期注册路由是未定义行为。
- **运行期可改**：标量配置一律用 `std::atomic`；`compress_predicate`、`form_data_config`、
  `logger` 收拢在不可变的 `server::runtime_config` 快照中，由 `runtime_config_store`
  发布。setter 在互斥锁下复制当前快照、修改字段，并把新快照放入只增不减的 `deque` 后
  原子发布裸指针（旧版本保留直到 server 析构）；请求开始时取一次快照指针，整个请求复用，
  读侧只做一次无锁裸指针原子读取，不会撕裂，也不产生 `std::atomic<std::shared_ptr<T>>`
  在 libstdc++ 上的自旋锁与引用计数竞争。
- **仅配置期**：`trusted_proxies`、`ssl_context` 只在 `run()` 前替换，请求/连接期直接读
  裸指针或 shared_ptr 引用，不参与运行期同步。

---

## 2. 服务端 `http_server`

### 2.1 单 acceptor + 每连接 strand

```
调用方执行器（io_context / thread_pool，由调用方驱动）
  ├── 控制 strand（run() / stop() / stop_event_ / session_event_）
  ├── 32 个预挂 accept 循环 ── 同一个 tcp::acceptor（accept_mutex_ 串行化发起）
  └── 每条连接一个 make_strand(executor) ── socket / session / handler / 超时回调
```

`http_server(net::io_context&)` / `http_server(net::any_io_executor const&)` 只绑定
调用方提供的执行器，不创建内部线程，也不驱动执行器。`listen()` 在该执行器上创建
**一个** `tcp::acceptor`；`async_run()` 预挂 32 个 `co_accept()` 循环并发接受连接，
acceptor 的 `async_accept` 发起与 `cancel()`/`close()` 由 `accept_mutex_` 串行化。
每条连接接受时 `net::make_strand(executor_)` 建独立 strand，socket、session 与
`co_spawn(conn->run())` 全部绑定到该 strand：连接内所有 I/O、handler 与 abort/超时
回调串行，连接之间在不同线程上并行。accepted socket 一律设为非阻塞，使响应侧的乐观同步写
在发送缓冲满时立即回退异步写，不会阻塞驱动该连接 strand 的线程。`executor()` 返回构造时
传入的执行器，所有权仍归调用方。

### 2.2 活跃会话链表与超时调度

每份 `impl` 持有一个侵入式 `session_list`、`stopping_` 标志与 `accept_mutex_` /
`sessions_mutex_`：接受完成与连接关闭分布多个线程，故链表由 `sessions_mutex_`
保护。`co_spawn(conn->run())` 之前完成注册，保证停机排空一定看到所有已接受会话；
`conn->run()` 完成回调调用 `unlink_session()` 摘链并在链表清空时通知
`session_event_`。`async_run()` / `async_stop()` 只通过 `session_event_` 与
`stop_event_` 跨线程观察排空与停机状态。

读/写超时由所有连接共享的 `timeout_scheduler`（16 分片哈希时间轮，分片互斥锁 +
分片 strand）调度：每次 I/O 之前用连接内嵌的 `entry` 排程、退出时取消；到期回调
在分片 strand 上执行，再 `net::post` 回本连接 strand 调用 `handle_timeout()`，
避免跨线程访问 `session::state_`。

### 2.3 停机时序

`http_server::stop()` / `async_stop()` 可从任意线程调用，内部 `co_spawn` 到控制
strand：

1. 在 `accept_mutex_` 下取消并关闭 acceptor（打断所有挂起的 `async_accept`）
2. 在 `sessions_mutex_` 下置 `stopping_` 并快照活跃会话，逐条 `abort()`（内部
   `net::post` 回各自连接 strand 关闭 socket）；尚未登记的连接会因 `stopping_`
   直接关闭
3. `co_await stop_event_.wait()` —— `async_run()` 退出时关闭

`async_run()` 侧在启动阶段 `timeout_scheduler_->start()`，等 32 个 accept 循环全部
返回后再排空活跃会话，随后按顺序做：

```
accept 循环结束
  → while (sessions_ 非空) co_await session_event_.wait();  // 排空在途会话
  → timeout_scheduler_->stop();
  → router_backend_->reset();                               // 此时确无并发读者
  → running_ = false;
```

`router_backend_->reset()` 之所以不需要锁：accept 已停 ⇒ 不会再有新会话；
`sessions_` 排空 ⇒ 所有连接协程都已结束。这是 router 能安全裸奔的前提。

析构只发出 `stop()` 请求而**不等待**：等待可能在析构发生于 io 线程上时自锁，
或在调用方已停止驱动执行器时永不完成。需要确定性回收时，先观察 `stop()` /
`run()` 的 future 就绪，再销毁服务器与其执行器。

### 2.4 `session::abort()` 不跨线程碰 socket

`session::abort()` 先 `abort_.exchange(true)` 做幂等门闩，再 `net::post` 回本连接
strand 关闭对应 socket / 取消任务，因此从不从停机调用线程直接触碰连接对象。

### 2.5 request / response / writer 的线程与使用窗口

`session` 的 `read_*` / `write_*` 直接在调用方当前协程上执行，要求调用方本身就在
本连接 strand 上；这**只串行化 I/O**，不保护对象内存状态：`request` / `response`
的 headers、私有 HTTP message、serializer，以及 `stream_writer` / `sse_writer` /
`ndjson_writer` 的 `mode_` 都没有同步。

契约：

- handler 在本连接 strand 上执行；`request`、`response` 及其所有 writer 都只在该
  strand 上访问。
- 需要跨线程写入时，调用方必须自行 `post` / `net::dispatch` 回该 strand，且不能与
  handler 并发。
- 使用窗口：`request` / `response` 及其 lazy reader / writer 必须在 handler 协程
  返回前用完，不得移入 detached / 延迟协程带出 handler。handler 返回后连接进入
  下一请求，`session` 的 `buffer_` / parser 会被复用；跨窗口读写会与下一请求竞争
  同一缓冲。`response` 销毁后 writer 返回 `operation_aborted` 只是兜底，不是跨窗口
  使用的许可。
- `response::create_stream_writer()` 的懒初始化缓存（`stream_writer_`）同样受此
  约束，不为它单独加锁。

---

## 3. 客户端 `http_client`

### 3.1 一个 strand 包住整个连接

`http_client::impl` 持有一个 `net::strand<net::any_io_executor> strand_`
（`lib/client/client_impl.h:287`），它同时是 `get_executor()` 的返回值。读写模板
（`async_write` / `async_write_some` / `async_read` / `async_read_some`）统一
`co_spawn(strand_, ...)`，内部每次操作前 `stream_.load()` 取快照。

### 3.2 单飞行（single-flight）约束

**同一时刻同一 client 上最多只允许一个请求在途。** eager 请求返回即结束；lazy 请求的
writer 一旦创建就占用连接，直到 writer 析构（即使请求尚未发送或上一次交换已完成）。

lazy 路径有运行期防护：`create_lazy_request()` 返回的 writer 在 `write_header` 时经
`begin_write()` 登记，若已有请求在途（包括同一 writer 上一次响应尚未读取）、或上一条
响应体未读完，返回 `error::already_in_use`，而不是静默交错读写或 pipeline 出第二个请求。eager 路径（`async_send_request` 及其族）仍是
调用方契约，没有运行时防护。

连接池通过 `has_active_session()` 判断复用时机（`lib/client/client_impl.h:83`）：存活 writer
数（`live_writers_`）> 0 即视为占用，因为空闲 writer 随时可能再次 `write_header`；连接一旦
借给下一个 borrower，旧 writer 就会写到别人的连接上。因此持有 writer 归还 handle 时连接
不回池，而是随 writer 析构关闭。

### 3.3 `stream_mutex_` 保护 lazy 会话配对

`std::recursive_mutex stream_mutex_`（`lib/client/client_impl.h:303`）只保护两件事：
`write_impl_` 与 `read_impl_` 这对 weak_ptr（写端 / 读端的**在途标记**：`write_impl_`
在 `write_header` 开始时登记、响应头到达后注销；`read_impl_` 在响应创建时登记、body 读完后
注销），使用点在 `has_active_session()`、`begin_write()` 与 `read_response_lazy()`。
writer 的**存活计数** `live_writers_` 是 atomic，由 writer 构造/析构更新。
**它不保护 socket I/O**——I/O 靠 strand。

### 3.4 超时计时

`begin_io()` / `end_io()` 按 `timeout_policy_`（`overall` / `step` / `never`）在 strand 上
起停 steady_timer。`overall_timer_active_` 是 atomic，因为判定需要在读侧也能看到。

### 3.5 契约：必须在连接空闲时调用的接口

以下接口做**同步** socket 操作或读 socket 状态，调用时连接必须空闲（无在途请求、无未读完的
lazy 响应），且不得与 `close()` 并发：

| 接口 | 说明 |
| --- | --- |
| `is_alive()` / `async_is_alive()` | 同步 `MSG_PEEK` 探测 TCP 层 FIN/RST，与在途 async I/O 并发操作同一 socket 不允许 |
| `is_open()` | 读 socket open 标志。`stream_` 是原子快照，但探测本身不是线程安全的（Asio shared socket 约定）；最坏返回过期值、不会崩溃 |
| `set_download_rate_limit()` / `set_upload_rate_limit()` | 内部投递到 strand 与 `plain_stream` 的限速记账串行化，但请求在途时改语义上不安全 |

`close()` / `async_close()` 可从任意线程调用（内部投递到 strand），但**不要在 io 线程的处理
函数里对 `close()` 返回的 future `.get()`**——会死锁，用 `async_close()`。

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
| `server::impl` | 控制 strand | `accept_mutex_` / `sessions_mutex_` | 超时/压缩/表单/可信代理 | 单 acceptor + 32 预挂 accept 循环；连接独占 strand；共享分片时间轮 |
| `session` | 每连接独立 strand | — | `abort_` | `abort()` / 超时回调投递回连接 strand |
| `websocket_conn` | — | `write_mutex_` | — | 背压式串行写；idle 到期回调切回连接 strand |
| `client::impl` | `strand_` | `stream_mutex_`（仅 lazy 配对） | 超时/limits/SSL/`stream_` | 单飞行为硬约束 |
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
