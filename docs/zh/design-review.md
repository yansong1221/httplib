# httplib 设计审查报告

> 返回 [README](../../README.md)

> 日期：2026-10-20
> 范围：`include/httplib/`（公共 API）与 `lib/`（实现）全量代码审查；`examples/`、`tests/` 仅作佐证引用。
> 方法：三路并行深度分析（server / client / body-db-util-middleware），关键高危结论逐一对照源码复核。
> 说明：以下每条问题均附文件:行号证据。个别条目在复核时被修正（见 §13 勘误），已在正文标注。

---

## 目录

- [总体评价](#总体评价)
- [一、安全问题（P0）](#一安全问题p0)
- [二、正确性 / 生命周期缺陷](#二正确性--生命周期缺陷)
- [三、错误模型不统一（最大面积的设计债）](#三错误模型不统一最大面积的设计债)
- [四、性能热点](#四性能热点)
- [五、静默配置陷阱](#五静默配置陷阱)
- [六、API 一致性杂项](#六api-一致性杂项)
- [七、勘误](#七勘误)
- [八、优先级总表](#八优先级总表)

---

## 总体评价

库的整体架构方向是健康的：PIMPL 隐藏 Boost 类型、明确的 strand/mutex 拓扑（thread-model.md）、
配置期/运行期 API 分区文档、ctest 六目标 + 特性门控测试。

但存在三类**系统性**设计缺口，几乎贯穿所有模块：

1. **错误模型不统一** —— 同一操作家族里混用
   「抛异常 / 返回 `error_code`（出参）/ 返回 `boost::system::result` / 返回哨兵值」四种约定，
   调用方无法写出一致的错误处理代码。
2. **生命周期不编码** —— 借用视图、裸指针跨层持有，生命周期约束靠注释而非类型/运行期断言表达。
3. **静默降级（fail-open)** —— 配置错误或异常路径悄悄落到默认行为；安全相关 API（JWT、CORS、
   反向代理、WS 升级）也存在同样的 fail-open 缺省值。

---

## 一、安全问题（P0）

### 1.1 JWT verifier 默认不校验签名（fail-open）⚠️【高】

**证据**：`lib/jwt.cpp:562-579`（旧实现，文件现已拆分为 `lib/jwt/`）

```cpp
void verifier::verify(decoded_jwt const& jwt, boost::system::error_code& ec) const
{
    ec.clear();
    if (alg_)                       // ← 算法比较 + 签名校验整体包在这个 if 里
    {
        auto jwt_alg = jwt.get_algorithm();
        if (jwt_alg != alg_->name()) { ec = ...algorithm_mismatch; return; }
        if (!jwt.verify(*alg_, ec)) { return; }
    }
    // alg_ 为空时直接跌进 claims 校验（exp/iss/nbf 均为明文 JSON）
}
```

**为什么不合理**：默认构造的 verifier（未调用 `allow_algorithm()`）只校验 claims 就放行，
而 claims 任何人都能改写。安全 API 的默认值必须 fail-closed。

**建议**：`verify()` 开头加 `if (!alg_) { ec = make_error_code(error::not_initialized); return; }`；
或把 `jwt.hpp:276-282` 已鼓励的 `verify(algorithm const&)` 工厂变成唯一入口，删除无参路径。

> **✅ 已修复（2026-10）**：jwt 模块整体改为委托 jwt-cpp（模块拆分为 `include/httplib/jwt/`
> + `lib/jwt/`，分工边界见 `lib/jwt/engine.hpp` 与 `lib/jwt/error_detail.hpp` 顶部注释）。
> verifier 改为 PIMPL + 算法白名单：允许列表为空 → `error::not_initialized`（新增枚举值）；
> token 声明的算法不在白名单 → `error::algorithm_mismatch`（与 jwt-cpp verifier 的
> wrong_algorithm 语义一致）。`allow_algorithm()` 同时从「覆盖」改为「追加」，支持多算法
> 轮换。fail-closed 白名单实现于 `lib/jwt/verifier.cpp` 的 verify() 入口。回归测试：
> `tests/jwt_p0_test.cpp`（[p0][jwt][regression]）。

### 1.2 `builder::sign()` 重置 header，`set_content_type`/`set_key_id` 静默丢失【高】

**证据**：`lib/jwt.cpp:464-476` 与 `:388-404`（旧实现，文件现已拆分为 `lib/jwt/`）

```cpp
std::string builder::sign(algorithm const& alg)
{
    header_ = { { claim::algorithm, alg.name() } };   // ← 整体覆盖 header_
    ...
}
builder& builder::set_key_id(std::string_view kid)
{ return set_header_claim(claim::key_id, ...); }      // ← 写入的就是 header_，随后被覆盖
```

**为什么不合理**：`sign()` 前调用 `set_header_claim()` 设置的任意 header claim（kid 在 JWKS
场景是必需的）被无声抹掉，生产环境签名方才知道。

**建议**：`sign()` 改为 `header_.emplace(claim::algorithm, alg.name())`（保留并覆盖语义），
并补测试：`create().set_key_id("k1").sign(hs256)` 的 token header 必须含 `kid`。

> **✅ 已修复（2026-10）**：`sign()` 改为对 alg/typ 两个结构性字段 `insert_or_assign`
> （重复 sign 允许换算法），其余 header claim 全部保留；公共头文件补了契约注释。
> 回归测试：`tests/jwt_p0_test.cpp`（kid/cty/自定义 claim 三断言 + typ 对照组）。

### 1.3 WebSocket 升级请求路由不命中时不回任何 HTTP 响应【高】

> **✅ 已修复（2026-10）**：路由判定前移到 session 分叉点——命中 WS 路由才劫持
> 转 `websocket_task`（`ws_handler_entry` 随构造移交，`run()` 不再二次查询）；
> 未命中的升级请求按普通 HTTP 请求路由，404/405 与中间件语义照常生效。
> 回归测试：`tests/server_regression_test.cpp` 中 `server: unmatched WS upgrade returns 4xx HTTP response`。

**证据**：`lib/server/session.cpp:277-283`、`lib/server/websocket_conn_impl.cpp:216-222`

```cpp
// session.cpp —— is_upgrade 为真，在路由匹配【之前】就转成 websocket_task
if (websocket::is_upgrade(get_impl(req).get())) {
    co_return std::make_shared<websocket_task>(...);
}
// websocket_conn_impl.cpp —— 找不到 handler 时直接结束
auto entry = server_impl_->router().query_ws_handler(req_);
if (!entry) { co_return; }          // TCP 关闭，无响应
```

**为什么不合理**：
- 违反 RFC 6455 §4.2（不能升级时应返回 4xx），浏览器端表现为晦涩的 connection closed 而非 404；
- 任何带 `Upgrade: websocket` 头的请求都被抢走路由语义，与「未匹配 → 404/405」的路由契约不一致。

**建议**：`query_ws_handler` 未命中时走普通 HTTP 路径回 404（`resp.set_error_content(404)`）。

### 1.4 流式响应中途失败不标脏连接 → keep-alive 协议 desync【高】

> **✅ 已修复（2026-10，handler 抛异常路径）**：`body_writer` 引入 header 上线事实
> 闩锁 `header_sent`（write_header 成功置位、永不回落），session/response 的判据
> 换底；`response_impl` 全部 body 写入入口在头上线后拒绝改写。中途失败 ⇒ catch
> 里 `keep_alive(false)` 标脏关闭（既有路径），`async_write` 经闩锁跳过，500 不会再
> 叠加进悬空 chunked body。
> 回归测试：`tests/server_regression_test.cpp` 中 `server: mid-stream failure must not emit a second response on the same connection`。
>
> **✅ 已修复（2026-11，反向代理上游读失败路径）**：`relay_response` 中上游 body 读
> 失败时此前只 `return`，下游已发出的部分 body 无法补齐却仍保持 keep-alive。现在该
> 路径显式 `get_impl(resp).keep_alive(false)`，session 在 handler 返回后关闭连接；
> 上游连接本身由 `client::response::impl` 析构时的「body 未读完 ⇒ close」关闭。
> 回归测试：`tests/proxy_test.cpp`「proxy: truncated upstream body closes the
> downstream connection」（裸 socket 断言对端在 3s 内发 FIN，不靠时序猜测）。

**证据链**：

| 位置 | 现象 |
|---|---|
| `lib/server/reverse_proxy_impl.cpp:394-403` | 上游读失败仅 `logger_->trace(); co_return;`（2026-11 已补 `keep_alive(false)`） |
| `lib/server/session.cpp:425-429` | `async_write` 返回时仅查 `keep_alive()` |
| `lib/server/response_impl.hpp:52` / `lib/body/body_writer.hpp:503-507` | `keep_alive` 只在构造置 true、仅写入失败才置 false；**上游读失败路径不会**（反代路径已显式补） |
| `lib/server/session.cpp:360-368` | header 已发送后 handler 再抛异常，catch 里 `set_error_content(500)` 写进的是永远发不出去的消息，且连接未标脏 |

**为什么不合理**：chunked / Content-Length 响应体没写完就复用连接读下一条请求，
客户端会把下一个响应头当作上一个响应 body 的延续 —— 跨连接协议错乱。proxy relay、
SSE/NDJSON、用户 stream_writer 所有流式路径共同缺口。

**建议**：body_writer/session 增加 `mark_broken()`：`begin_stream` 后任何中途提前退出
（错误、协程异常、上游失败） ⇒ `keep_alive(false)`；session 在 `async_write` 后补
「流式响应未自然收尾 ⇒ 强关连接」检查（如 `writer().streaming() && !writer().done()`）。
反代路径已按此显式标脏。
>
> **✅ 已修复（2026-12）**：不新增状态成员，也不新增公共 API。`response::impl::stream_incomplete()`
> 内部复用 `body_writer::body_done()`（现有 serializer 的 `is_done()`）与已有的
> `stream_writer_` 收口「流式是否已写头但尚未收尾」；`session::http_task::async_write`
> 只调 `get_impl(resp).stream_incomplete()`，不再各自拼判断。覆盖 SSE/NDJSON 与用户 `stream_writer`
> 正常返回却未写结束块的路径；反代在转发循环开始前就用上游
> `is_body_done()` 判断是否无 body（204/304/CL:0），无 body 时直接写空收尾
> 驱动 serializer 到 done。`body_done()` 保持纯 serializer
> 语义。回归测试：`tests/stream_response_test.cpp`（低层 writer / SSE /
> NDJSON 三路径 + 正常收尾 control）与 `tests/proxy_test.cpp` 的 200/404/204
> 同连接用例。

### 1.5 cors_middleware 多 origin 配置静默失效【中】

> **✅ 已修复（2026-10）**：静态 `origin_header()` 改为按请求 Origin 解析：白名单
> 命中回显该 Origin + Vary: Origin（按 comma token 判重追加）；凭据开启时通配
> 改回显请求 Origin，`"*"` 与 `ACAC:true` 不再同屏；未命中不回 ACAO。无 Origin
> 的请求保持既有行为（通配/单值按配置原样回应）。
> 回归测试：`tests/server_regression_test.cpp` 中两条 `cors:` 用例。

**证据**：`lib/server/middleware/cors.cpp:34-55`

```cpp
std::string origin_header() const {
    if (origins_.empty()) return "*";
    if (origins_.size() == 1) return origins_[0];
    return {};                  // >1 个 origin → 空串 → apply() 跳过 ACAO
}
```

另：`allow_credentials(true)` 配合默认 `origins_ = {"*"}` 产生的
`Access-Control-Allow-Origin: *` + credentials 组合按 Fetch spec 无效。

**建议**：多 origin 时回显请求 Origin（校验白名单 + 追加 `Vary: Origin`）；
`*` 与 credentials 组合在配置阶段报错。

### 1.6 session id 使用 MT19937 随机源【中→低】

> **✅ 已修复（2026-10）**：`generate_id()` 改为整 id 由 boost 的 UUID 随机生成器
> 产出（`random_generator` 各实例独立接线随机源，生成器按线程实例化，无跨请求
> 可外推的状态）；id 作为 store 键与 cookie 值本身不透明，形状变化无外部依赖。
> 回归测试：`tests/middleware_test.cpp` session 系列。

**证据**：`lib/server/middleware/session_mw.cpp:402`

```cpp
static thread_local std::mt19937_64 rng(std::random_device {}());
```

**为什么不合理**：session id 是安全敏感值（cookie 承载），MT19937 状态可预测性有公开结论；
库在 SSL 构建下已依赖 OpenSSL。

**建议**：`#ifdef HTTPLIB_ENABLED_SSL` 用 `RAND_bytes` / `CRYPTO_rand_bytes`；无 SSL 时
逐 id 用 `std::random_device` 而非播种 MT。

---

## 二、正确性 / 生命周期缺陷

### 2.1 `~http_server()` 不等待停止完成，与文档承诺相反【高】

**证据**：`include/httplib/server/server.hpp:89-93`

```cpp
/// @brief 销毁 HTTP 服务器。
/// 若服务器仍在运行，析构会请求停止并等待其完成。
~http_server();
```

但 `lib/server/server_impl.cpp:484`：

```cpp
http_server::~http_server() { stop(); }   // 返回的 std::future 被丢弃，成员立即析构
```

**为什么不合理**：`stop()` 的 future（`server_impl.cpp:103-114`）被丢弃；一旦 io_context 同时
退出，stop 协程可能根本没机会跑完 —— 服务器「析构后」还在派协程访问已亡的 executor（UB）。

**建议**：析构**不能**同步等待，两条路都不可行：

- 析构发生在 io 线程（例如 server 由 handler 持有的最后一份引用释放）时，等待自己
  所在的 strand 排空即自锁；
- io_context 已停转时 `stop()` 的 future 永远不会就绪，等待即永久挂起；
- 「带上限超时」只是把确定性 UB 换成概率性 UB，同样不取。

因此改为**契约明确 + 调试期断言**：

1. 析构的前置条件 = 已观察到 `stop()` 的 future（或 `run()` 的 future）就绪。头文件注释
   相应改成「析构不等待停止完成；仍在运行时仅尽力取消并给出诊断」，不再承诺等待。
2. 析构内保留 fire-and-forget `stop()`（io_context 仍在跑时资源最终收敛），不额外加诊断。
   **不加 assert/warn**：仓库内绝大多数用例与常见写法都是 io 线程上 `stop()` 后立即析构，
   此刻 `running_` 仍为真，断言会大面积误伤；trace 级日志默认不可见，同样没有实用价值。
3. 需要「析构即收敛」的调用方自己持有线程与等待点：外部线程 `run()` / `stop().get()`，
   确认 future 就绪后再释放对象；在 handler 里自毁时必须把最后一份 `shared_ptr`
   `post` 到外部线程再释放（`async_stop()` 完成后由外部持有者释放）。
4. 若将来要由库自己保证收敛，唯一可行路径是库自持线程池并在析构时 join；这与当前
   「执行器由调用方提供」的模型冲突，不作为默认设计。

> **✅ 已按契约化落地（2026-10）**：`server.hpp` 的析构注释改为「不等待」并写明前置条件与
> 自毁场景的正确用法；`server_impl.cpp` 的析构保留 fire-and-forget `stop()` 并注释原因，
> 不引入断言或诊断输出。断言方案经用例复核否决（见上）。

### 2.2 proxy_client 读失败后不关闭连接（死代码）【高】

**证据**：`lib/client/proxy_client_impl.cpp:121-136`

```cpp
co_return co_await s->async_read_some(buffer, util::net_awaitable[ec]);
if (ec)                      // ← co_return 之后，永不可达
{
    co_await async_close();
}
```

**为什么不合理**：读失败后底层连接不会被 shutdown/close，只留半死 `http_stream`；
下次 `get_stream()` 报 `not_initialized`，但底层 fd/SSL 对象一直占着。同文件 `async_write`
（:139-158）与 `http_client::impl::async_read_some`（client_impl.h:244-278）是同构正确写法 ——
明显是复制改写遗漏。

**建议**：拆成 `auto n = co_await ...; if (ec) { co_await async_close(); } co_return n;`。

> **✅ 已修复（2026-10）**：`async_read_some` 改为先取返回值，`ec` 非空时在同一 strand 上
> `co_await async_close()`，再 `co_return n`——与 `async_write` / `client_impl` 的写法对齐。
> 回归：`tests/proxy_test.cpp` 的 "CONNECT: read failure closes the tunnel"（隧道对端先关闭，
> 断言读失败后 `is_open()` 为 false；未修复时该断言失败）。

### 2.3 连接池归还经 `net::detached` 投递 —— ioContext 停转后归还被推迟【低 / 契约化】

**证据**：`lib/client/client_pool.cpp:199-211`

```cpp
void release(std::unique_ptr<http_client> conn)
{
    net::co_spawn(get_executor(),
        [this, self = shared_from_this(), conn = std::move(conn)]() mutable
            -> net::awaitable<void> { co_await async_release(std::move(conn)); ... },
        net::detached);
}
```

**为什么不合理**：po 后 executor 停转则 detached 协程永不调度；`conn` 滞留在挂起协程帧里，
不关闭、不回池、`total_active_` 不递减（`async_release` 是唯一 `-1` 处，:213-245），
产生幽灵连接。对照组 `http_client::impl::close()`（client_impl.cpp:433-444）用的
`use_future` 有兜底路径，此处没有。

**建议**：`release()` 先探测 executor 可用性，不可用直接析构 `conn`；或先同步修正计数再投递。

> **➖ 契约化，不修（2026-10）**：结论是「按 Asio 语义，这里没有需要代码兜底的缺陷」。
>
> - `stop()` 之后池是终态：`async_acquire` 直接返回 `operation_canceled`，计数不再有使用者；
>   teardown 没跑也不影响任何可用行为，`impl` 随 context 析构。
> - 未 `stop()` 时，排队中的归还协程会在 `io_context::restart() + run()` 后自行恢复，
>   记账、归池、唤醒 waiter 全部照常完成，不需要补偿逻辑。
> - 两种情况都不存在「永久泄漏」：`io_context` 析构会销毁未执行的 handler，连同捕获的
>   `conn` 一起回收并关闭 socket。这正是 `async_read(..., callback)` 在 stop 后回调不回来
>   的同一条规则 —— stop 只停止派发，不取消未完成操作。
>
> 因此不引入执行器探测或离线队列，改为契约化：`client_pool.hpp` 的 `stop()` 写明
> 「先停池、再停执行器」的停止顺序、`stop` 不取消未完成操作、以及停转期间计数不再更新。

### 2.4 `write_impl_` 永不清理 → 连接永不回池；`create_lazy_request` 复用同一对象【高】

**证据**：

- 声明 `lib/client/client_impl.h:308`；全库 grep 该成员仅 4 处，**无 `.reset()`**
  （对照读方向 `read_impl_.reset()` 在 `response_impl.h:36-38` 有清理回调）。
- 复用判定：`lib/client/client_impl.cpp:110-115` —— `has_active_session()` 就是
  `!read_impl_.expired() || !write_impl_.expired()`。
- 创建：`lib/client/client_impl.cpp:409-420` —— 已持有时 `create_lazy_request()` 返回
  **同一个** `shared_ptr`。

**为什么不合理**：
1. 用户只要还持有一次 lazy_request 的引用，归还 `client_handle` 时该连接**一定被销毁**
   而不是回池（`client_pool.cpp:230-242`），池复用率被静默拉低；
2. 名义「创建」实际「返回当前活动写端」，写成两个变量名会误以为拿到两条独立请求通道。

**建议**：`lazy_request` 完成 `read_response*` 时（on_stored 同型回调）在 strand 上
`write_impl_.reset()`；`create_lazy_request` 语义文档化或改名（`borrow_lazy_request()`）。

> **✅ 已修复（2026-10）**：复核后确认原第 1 条不成立——**writer 存活即占用连接是必要的
> 安全语义，不是缺陷**：空闲 writer 随时可能再次 `write_header`，连接若已借给下一个
> borrower 就会写到别人的连接上。真正保留并修正的是第 2 条（工厂语义 + 单飞裁决）。
> - 新增 `live_writers_`（writer 构造 +1 / 析构 -1）；`has_active_session()` 在存活
>   writer 数 > 0 时恒为 true，连接不回池，随最后一个 writer 析构关闭。
> - `write_impl_` 改为 `write_header` 时登记、响应头到达后注销，仅用于单飞裁决。
> - `create_lazy_request()` 回归工厂语义：每次返回新对象；已有请求在途（含同一 writer
>   上一次响应尚未读取）、或上一条响应体未读完时，`write_header` 返回新增的
>   `error::already_in_use`，避免同一条连接上 pipeline 出第二个请求。
> 回归：`tests/client_pool_test.cpp` 的 "live lazy writer keeps the connection out of the
> pool" 与 "releasing the writer before the handle allows pooling"；
> `tests/client_test.cpp` 的 "lazy writers are distinct and exclusive"、
> "same lazy writer cannot start a second request before reading the response" 与
> "next request waits for the previous response body"。

### 2.5 默认构造的 `response` 半数成员方法是 UB【高】

**证据**：`lib/client/response.cpp`

- `response::response() = default;`（:17-23，`impl_` 为空 shared_ptr）
- 直接解引用无防护：`result()`(:25-29)、`result_int`(:31-35)、`operator[]`(:37-46)、
  `at`(:49-58)、`has`/`count`(:61-83)、`headers/base`(:85-108)、`content_length`(:110-119)、
  `as_string/as_json/type`(:121-149)、`read_string`(:163-191)
- 仅两处做了防护：`read_some_*`(:202-208)、`is_body_done`(:244-248)，返回 `not_initialized`

**为什么不合理**：`error.hpp:28-29` 明确记录了 `not_initialized` 的语义「如空的 response」
—— 设计上打算全面判空，实际一半判一半不判，防护等于没有。

**建议**：所有成员统一走判空分支返回 `not_initialized`；或私有化默认构造，
要求通过 `result<response>` 获取实例。

> **✅ 已修复（2026-10）**：取「显式空状态」方案（私有化默认构造不彻底——移出后的对象
> 仍是空的，判空逻辑无论如何都要写）。新增 `valid()`；查询类返回空值
> （`http::status::unknown` / 空头集合 / `body_type::none` / `nullopt`），`at()` 抛
> `std::out_of_range`，`as_*` 与流式 reader 工厂抛 `system_error(not_initialized)`，
> 异步读取统一返回 `not_initialized`，`is_body_done()` 视为已结束。
> 回归：`tests/response_test.cpp` 的 "default-constructed response has defined behaviour"
> 与 "empty response async readers report not_initialized"。

### 2.6 per-route aspects 的所有权取决于实参值类别【中】

**证据**：`include/httplib/server/router.inl:117-124`

```cpp
if constexpr (sizeof...(Aspects) > 0)
{
    // std::tuple<std::decay_t<Aspects>...> aspects(std::move(asps)...);
    std::tuple<Aspects...> aspects(std::forward<Aspects>(asps)...);   // ← 存原始类型
}
```

- 传临时对象：tuple 持拷贝 —— 安全。
- 传 lvalue：tuple **存引用**，路由闭包长期持有调用方栈对象的地址（悬垂风险）。
- 对照全局 `router::use()`（router.inl:91-113）无一例外 `make_shared` 深拷贝。

**建议**：统一为 `router::use()` 的做法 —— 注册即拷贝进 shared_ptr；或文档明示
「aspect 必须比服务器活得久」并加 static_assert 栈地址断言。

> **✅ 已修复（2026-10）**：`make_coro_http_handler` 与 `router::use()` 统一为注册期接管：
> `helper::own_aspect()` 把每个 aspect 移入/拷贝进 `shared_ptr<decay_t<Aspect>>`，
> 闭包不再保存 `T&`。
> - rvalue 被 move、lvalue 被拷贝；`do_before`/`do_after` 经 `unwrap_aspect()`
>   取回真实对象，同时支持显式借用 `std::ref(instance)` / `std::cref(instance)`。
> - 有状态且不可拷贝的中间件（`session_middleware`）通过 `std::ref` 共享同一实例，
>   寿命约束写进 `router.hpp` 与 README；误传不可拷贝 lvalue 会在注册处
>   `static_assert` 报错并提示改用 `std::ref`。
> 回归：`tests/aspect_test.cpp` 的 "lvalue is copied into the route at registration"、
> "lvalue aspect survives the registration scope"（修复前分别为 `copies == 0` 与
> 直接失败）；`[session]` 全部用例改为 `std::ref(sm)` 后通过。

### 2.7 `const request/response` 的 `base()` 返回可写借用视图【中】

**证据**：`lib/server/request.cpp:47-52`、`lib/client/response.cpp:86-90`、
`lib/client/request.cpp:177-182`

```cpp
httplib::headers request::base() const
{
    // unique_ptr 的 const 不传递到被指对象…
    return httplib::headers::impl::borrow(impl_->get());
}
```

**为什么不合理**：`headers` 借用视图承诺「写入直接落到本响应上」（headers.hpp:67-70），所以
const 重载与非常量重载**同语义** —— 经过 `const request&` 传递的所有代码里的 const 都是装饰，
多线程下极易造成数据竞争。

**建议**：const 版返回只读视图类型（`headers_view`），可写收口到非 const 重载。

> **✅ 已修复（2026-12）**：新增公共 `httplib::headers_view`，私有继承 `headers` 复用
> 全部查询 / 遍历实现，public 区只 `using` 暴露只读成员；`set` / `insert` / `erase` /
> `clear` / `merge` 仍是私有基类成员，调用方不可达，也没有转发样板。通过 `as_headers()`
> 显式取出 `headers const&` 传给只读接口，不能转成 `headers&`。`server::request` /
> `server::response` / `client::request` 的 `base() const` 与 `client::response` 的
> `headers() const` / `base() const` 均改返回 `headers_view`，可写重载保持 `headers`。
> 自有来源深拷贝、消息借用来源继续借用底层集合。回归：`tests/headers_test.cpp`
> 的四类返回类型断言、mutator 缺失断言与视图查询用例。

### 2.8 sse/ndjson writer 持有 `stream_writer*` 裸指针 → `response::impl&`【高】

**证据**：

- `lib/server/sse_writer_impl.hpp:13,136` 与 `lib/server/ndjson_writer_impl.hpp:14,53`：
  `server::stream_writer* cw_;`
- `lib/server/stream_writer_impl.hpp:16,72`：`response::impl& resp_;`
- `lib/server/response.cpp:179-199`：`create_stream_writer()` 返回**裸指针**、
  `create_sse_writer()` 返回 **unique_ptr** —— 同类工厂两种所有权语义。

**为什么不合理**：SSE 常见模式是 handler 里 spawn 后台任务延后发事件；一旦 writer
（用户看似 `unique_ptr` 拥有）被带出 handler，`cw_` 悬垂到已析构的 response：三层
裸引用链没有任何一层表达所有权，约束既不编码也不写进接口注释。

**建议**：sse/ndjson writer 持 `shared_ptr<stream_writer>`，stream_writer 持
weak/shared `response::impl`；或文档写死「writer 生命周期 ≤ response」并加调试断言。

> **✅ 已修复（2026-10）**：采用「共享所有权 + weak 观察」，三层引用链全部 RAII 化：
> - `response::impl` 改为 `std::shared_ptr` 持有；`response` 显式删除拷贝，保持原本
>   因 `unique_ptr` 成员而不可拷贝的语义。
> - `stream_writer_impl` 持 `std::weak_ptr<response::impl>`，每个入口 `lock()`；response
>   已销毁时返回 `net::error::operation_aborted`。写操作在 `co_await` 期间持有局部
>   `shared_ptr`，挂起中析构也不会踩空。
> - `sse_writer_impl` / `ndjson_writer_impl` 由 `stream_writer*` 改为
>   `std::shared_ptr<stream_writer>`；`create_stream_writer()` 改为返回
>   `std::shared_ptr<stream_writer>`（公共 API 变更），SSE/NDJSON 工厂签名不变。
> 契约：writer 必须在 response 存活期内（handler 协程内）用完。真正支持「handler 返回后
> 后台继续推事件」需要 session 侧等待流结束的握手（`header_sent` 后当前直接读下一请求），
> 单列为后续项，不在本条范围内。
> 回归：`tests/response_test.cpp` 的 stream / sse / ndjson 三条
> "reports operation_aborted after response destruction"。

### 2.9 request/response 反向强持有 `http_task`，使用窗口无约束【中】

**证据**：`lib/server/request_impl.hpp:194-198`、`lib/server/response_impl.hpp:209-210` ——
request/response 持有 `shared_ptr<http_task>`；而 `http_task::read_header/read_some`
（session.hpp:96-124）与 keep-alive 主循环（session.cpp:255-411）共用同一 `buffer_` /
`raw_parser_`。

**为什么不合理**：所有权图 `session → task_ ← request/response` 是回环借用关系。handler
只要把 request / stream_reader 挪进延迟/detached 协程（lazy 读设计明确鼓励），就绕开
「单请求单窗口」隐含前提：本请求读协程与下一条请求的 header 解析在同一 buffer 上竞争，
框架没有断言拦截。HTTP/1.0 + `http_proxy_task`（session.cpp:385,500-551）生命周期更长。

**建议**：至少在 `thread-model.md` / 头文件注明「request/response 须在 handler 内用完」；
更好：body_reader 用尽后置 invalid 标志，复用前断言。

> **✅ 文档已明确（2026-12）**：`request.hpp` / `response.hpp` 类文档与 `thread-model.md`
> §2.5 写明使用窗口：request/response 及其 lazy reader / writer 必须在 handler 协程
> 返回前用完，不得带出到 detached / 延迟协程；handler 返回后 `http_task::buffer_` /
> parser 会复用于下一请求。
> 运行期断言经评估后不实现（2026-12）：它只能拦住「把 req/resp 存起来再调访问器」这类
> 误用，拦不住 §2.9 真正的风险——lazy reader 已挂起在 `async_read` 后才失效窗口，
> 恢复时仍与下一请求竞争同一 `buffer_`，而守卫不会二次触发。徒增每个访问器的维护成本
> 与虚假安全感，故以文档 + 代码评审约束此契约。

### 2.10 `set_reverse_proxy`/`set_ws_forward` 的 location 惯例陷阱【中】

**证据**：`lib/server/server_impl.cpp:408-426`（location 原样传 router）、`:455`（ws 同）；
匹配语义见 `lib/server/proxy_util.hpp:17-26`（约定输入应是 `"prefix/*"`）；
全部测试都用 `/api/*`（tests/proxy_test.cpp:59 等）掩盖了问题。

**为什么不合理**：文档写「将 location 前缀下的请求反向代理」（server.hpp:303-305），但用户写
`set_reverse_proxy("/api", ...)` 时实际只匹配精确路径，`GET /api/foo` 静默 404，零提示。

**建议**：注册时校验 location：不含 `/*` 或以 `/` 结尾时自动补 `/*` 或
`throw std::invalid_argument`。

> **✅ 文档已明确（2026-10）**：实现保持「location 必须显式写 `/*` 才覆盖子树」，
> 不自动补全。`server.hpp` 的类文档与各重载注释、`README.md` / `README.en.md`
> 已写明 `"/api"` 只匹配精确路径、子树用 `"/api/*"`，且 location 只支持静态前缀，
> 不支持 `:param` / `{name:regex}`；上游路径按字面前缀重写。

### 2.11 路由匹配语义缺陷（route confusion / 优先级丢失 / 回溯）【高+中】

三个相关子问题：

**a) 先 显式 url_decode 再分段**：`lib/server/request_impl.hpp:42-51`、`:58-66`；
路由树在解码后路径上匹配（`router_impl.cpp:334`），而注册 key 原样（:128）。
`/api%2Fsecret` 解码成 `/api/secret` 后可命中静态路由；mount point 用 wildcard
参数防穿越（mount_point_entry.cpp:147-161），客户端可以用 `%2F` 拼出预期外段数。
RFC 3986 里 `%2F` 与 `/` 不同 —— 常规做法是逐段解码而非整条。

**b) 动态路由优先级未文档化 + 无界回溯 + 404 双遍历**：`lib/server/router_impl.cpp:374-458`
`match_nodes` 每层按 static→regex→param→wildcard 固定类序尝试，同类子节点按插入序。
这是有意设计，但公共文档此前未写明。一类失配回溯重展其他类（:402-435），深混合树
失配时可指数级重放；未命中还要整树二次遍历收集 allows（:351-368）。

**c) 尾斜杠不对称与段 trim**：`lib/server/router_impl.cpp:108-118` ——
`util::split`（lib/util/misc.cpp:38-41）对每段 trim + 去头尾分隔符；注册 `/x/` →
`["x",""]`，请求 `/x` → `["x"]`，互不 404 且文档未写该约定；含空格路径 `/ a /` 等价
`/a/` 意外命中。

**建议**：a) 逐段解码（`%2F` 保留为段内容）；b) 文档写明
static→regex→param→wildcard、同类按注册序，allows 收集并入匹配过程，回溯加去重/步数上限；
c) 注册时把尾斜杠归一（或 301 重定向），split 不要 trim 路径段。

> **✅ a) 已修复（2026-10）**：`request::path()` 改为返回原始编码路径，路由器先按字面 `/`
> 分段再逐段解码并缓存到 `request::decoded_segments()`，段边界不再因 `%2F` 丢失；
> `request::decoded_path()` 保留完整解码值，仅供展示/兼容。mount point 也改为直接消费
> `decoded_segments()`：目录存在时无尾 `/` 补 301，段内 `%2F` 返回 400。回归用例覆盖
> `/api%2Fsecret`、`:id = "a/b"`、`%252F` 单次解码、mount point 的 `%2F` 段数与 `..` 校验。
>
> **b) / c) 现状（2026-12 更新）**：c) 已采用严格字面分段，尾斜杠精确匹配、不 trim
> 路径段，测试覆盖单路由不回落、空格段、重复 `/`；b) 的优先级是设计契约
> （static→regex→param→wildcard，同类按注册序），`router_test.cpp` 的
> `regex route wins over param route` 与 `dynamic route priority is class-ordered`
> 锁定该契约；结构性回溯与 404 allows 二次遍历已收口：allows 在单遍匹配的叶子处
> 顺带收集，`match_context` 以步数上界兜底异常庞大的重叠分支。回归：
> `router_test.cpp` 的 `405 collects methods from all matching branches`、
> `successful match does not expose collected Allow`、
> `405 Allow includes GET for websocket-only route` 与 `match_nodes respects the step budget`。

### 2.12 `upstream_group` 健康机制是死代码；on_acquired/on_released 按字符串配对【中】

**证据**：

- `lib/server/upstream_group.cpp:140-156` 提供 `mark_unhealthy`/`mark_healthy`；
  全仓库调用点只有 tests/ —— 反代转发失败（`reverse_proxy_impl.cpp:286-324` 仅回 502 类
  文案）不标脏后端，rr/weighted/least_conn 会持续把 1/n 流量派给坏节点。
- `lib/server/upstream_group.cpp:61-78`、`reverse_proxy_impl.h:71-94` ——
  acquire/release 以 url 字符串精确配对；自定义 provider（公共接口唯一扩展点）返回
  大小写/尾斜杠/带 query 的变体时静默 miss → active 计数永久偏低 → least_conn 永远选它。

**建议**：失败路径回调 provider 钩子（`on_probe_failed` 类）并自动标脏 + 半开恢复；
lease 改为持不透明 ticket 而非再字符串匹配，miss 时至少打 debug 日志。

> **✅ 已修复（2026-10）**：`upstream_provider` 增加带默认实现的
> `acquire_ticket()` / `release_ticket()` / `report_success()` / `report_failure()`；
> 默认 ticket 0 继续走 legacy `on_acquired()`/`on_released()`，`upstream_group` 返回
> backend index + 1 的 ticket。反代和 WS 在 resolve 后立即取 ticket，连接/握手失败因此也能
> 标脏对应后端；release 按 ticket，不再做 URL 精确匹配。`upstream_group` 后端状态改为
> `healthy / unhealthy / half_open` 三态，失败后冷却 5s，到期由下一个真实请求做单飞半开探测；
> 探测成功恢复，失败或取消重新计时。URL miss、非法 ticket 均打 debug 日志；重复 backend URL
> 在构造期拒绝。测试覆盖 ticket 配对、失败标脏、半开恢复、取消探测和反代成功/失败回报。

---

## 三、错误模型不统一（最大面积的设计债）

这是跨模块的共性设计问题，作为整体列出（每条均有代码证据）：

| # | 场景 | 现状（证据） |
|---|---|---|
| 3.1 ✅ | URL 解析失败 | client 构造抛 `std::invalid_argument`（`lib/client/client_impl.cpp:475-486`）；pool 返回 `error::invalid_url`（`client_pool.cpp:841-847`，注释还写明「统一映射」，client 没遵循） |
| 3.2 ✅ | 取 request body（服务端） | `as_*` 抛 `bad_variant_access`（request.cpp:155-177）/ `read_*` 抛 system_error（:185-233）/ `read_body()` 返回 ec / 内部 `take_materialized` 特意用 result（body_reader.hpp:241-251）—— 同一个概念四条路径四种表达 | 保持 `as_*` / `read_*` 抛异常形态不变，但错误码统一为新增的 `httplib::body_error`（not_read / type_mismatch / already_streamed）的 `boost::system::system_error`；低层流式 `read_some_*` 与 `read_body()` 保留原 `ec&`/ec 契约；内部 `result` 仅为 body_reader 实现细节；测试 `tests/body_reader_test.cpp` |
| 3.3 ✅ | `as_json()` 返回 `const&` 的稳定性 | body_state 可被 `read_body()` 重物化或 `read_string()` take 走（`take` 是移出语义，body_reader.hpp:250），await 点挂起期间引用即失效，无 API 保证 —— 保持零拷贝 `const&`：`read_body()` 已幂等（body_reader.hpp:257/277，已物化直接成功不覆盖），非 lazy 路由在 handler 前完成物化；`as_*()` 引用在 request 存活期稳定，唯一例外是 `read_*()` 移出语义（头文件已注明「request 不再持有 body」）。回归：`body_reader_test.cpp` 的 "read_body is idempotent and keeps materialized references stable" |
| 3.4 ✅ | `close()` 返回类型 | `client.hpp:138` `future<void>`（吞错） / `ws_client.hpp:179-187` `future<ec>` / `is_alive()` `future<bool>` | 设计接受：close 是 best-effort 清理，底层 close 错误不可操作，不向调用方暴露；`ws_client` / `websocket_conn` 的 `close()` 统一为 `future<void>`，`async_close()` 统一为无 `ec&` 的 `awaitable<void>`，`is_alive()` 保持 `bool`（探测错误按不存活处理） |
| 3.5 ✅ | db pool 生命周期错误 | 借 generic `errc::operation_canceled`/`connection_aborted`（`lib/db/runtime/{pool,pool_acquire}.cpp`（原 `connection_pool_impl.cpp:24-25,423`）），与 `db::error` 枚举（error.hpp:15-32）两套 category；调用方要先判 category 再分流 | `db::error` 新增 `pool_closed` / `connection_failed`，池关闭与空 session 工厂均改用 `httplib.db` category；`db_error_test` 覆盖新枚举，`db_regression_test` 补充空 session 用例 |
| 3.6 ✅ | proxy CONNECT 拒绝 | Beast 原生 `http::error::bad_status` 直接漏出公共 API（`proxy_client_impl.cpp:103-108`） |
| 3.7 ✅ | downloader 重试策略 | `too_many_redirects`（结论性永久错误）被当可重试错误退避重试满 `max_retries`（`downloader_impl.cpp:505-514`）；预算耗尽兜底码是语义错位的 `errc::timed_out`（:510-543,700） |
| 3.8 ✅ | 重定向预算耗尽 | `http_client` 拿回最后的 3xx 响应且 client_impl.cpp:280 兜底码**永不可达**；downloader 得到 `error::too_many_redirects`（:315-317）—— 两个实现行为分叉 |
| 3.9 ✅ | JWT claim getter | 构造号称不抛（jwt.hpp:120-123），`get_issuer()` 等缺 claim 时抛 `out_of_range`（旧 jwt.cpp:302-341） —— 8 个标准 getter + 模板 `get_payload_claim<T>` 均加 `error_code& ec` 不抛异常重载（缺 claim / 类型不符 → `claim_mismatch`，解析失败 → token 自身 `invalid_token`），无 ec 版本内联为抛 `system_error` 薄包装；同时修掉解析失败时 `inner` 空 optional 被直接解引用的 UB。回归：`jwt_test.cpp` 的 "claim getters report errors via error_code without throwing" |
| 3.10 ✅ | 非 SSL 构建 JWT | 签名实现深处抛裸 `std::runtime_error`（jwt.cpp:173-210），不经模块 `error` 枚举 —— JWT 已重写为 jwt-cpp 后端 + 模块 `error` 枚举 + `#ifdef/#else` 失效桩，非启用构建统一经 `error::not_enabled` 收口，无裸 `runtime_error` |

> **✅ 3.1 / 3.6 / 3.7 / 3.8 已修复（2026-10）**：
> - 3.1：`http_client(url)` 构造失败统一返回 `client::error::invalid_url`，不再抛 `std::invalid_argument`。
> - 3.6：proxy CONNECT 非 2xx 返回 `client::error::http_status`，具体状态由新增的
>   `proxy_client::http_status()` 保留；不再漏 Beast `http::error::bad_status`。
> - 3.7：`download_single` 不再重试 `too_many_redirects` / 取消等结论性错误，并移除
>   `errc::timed_out` 兜底，直接返回真实错误。
> - 3.8：`http_client` 重定向预算耗尽返回 `client::error::too_many_redirects`；
>   跨 origin 递归时剩余预算继续传递，不再把 0 误解释为「用户主动不跟随」。
>
> **✅ 3.10 已随 jwt→jwt-cpp 重写消除（2026-10）**：jwt-cpp 恒依赖 OpenSSL，OpenSSL 与
> `jwt-cpp::jwt-cpp` 成为库的无条件依赖（`lib/CMakeLists.txt`），HS* 在任何构建配置下均可用，
> 非 SSL 抛异常路径整条删除；`httplib_test_jwt` 相应解除 `HTTPLIB_ENABLED_SSL` 门控。

**建议**：先定一条全库契约再逐点整理。推荐：

> **公共异步 API 一律 `error_code` 传播（必要时返回 `boost::system::result`）；
> 同步便捷层提供「抛异常薄包装」；用户可重入的快照查询用 optional/哨兵时必须加显式
> 结束标志（见 §5.5）。**

该决策一次落地后，3.1–3.10 都是机械改写。

---

## 四、性能热点

### 4.1 每条新连接新建 `ssl::context`【中】

**证据**：`lib/stream/http_stream.hpp:225-277`（`http_stream::create` 内），调用点
`client_impl.cpp:369-378`、`proxy_client_impl.cpp:54`、`ws_client_impl.cpp:45`。

SSL_CTX 初始化（算法表、密码套件、会话缓存）开销大且是会话复用/票据单元；
池累计新建的每条 HTTPS 连接都重付一次，无缓存路径。

**建议**：按 (verify 标志, CA 哈希) 缓存 `shared_ptr<ssl::context>`，
`create()` 只做 per-stream SNI + verify_callback。

> **✅ 已修复（2026-12）**：`http_stream::create()` 的客户端 context 改为进程内缓存，
> 键为 `(verify_ssl, CA PEM 原文)`；用带透明 hash/equal 的 `unordered_map` 做异构查找，
> 命中时不构造字符串。context 只在创建时配置，之后只读共享；SNI 与
> `host_name_verification` 仍在每条连接的 `tls_stream` 上设置。server 侧
> `use_ssl()` 本来就用 `atomic<shared_ptr<ssl::context>>` 单实例共享，没有重复创建。
> 回归：`http_stream_test.cpp` 用 `ssl_context_creation_count()` 钩子验证同键命中、
> 异键重建。

### 4.2 middleware 全局互斥锁把关键路径串行化【中】

- `rate_limit`：`lib/server/middleware/rate_limit.cpp:28-29` —— 全部桶共用一把全局
  `std::mutex` + `string_map`；每个请求 before 阶段都要进这把锁 lookup+更新。
- `session` store：`session_mw.cpp:202`（全锁）、`:227-241`（sweep 持锁 O(n) 全表 erase）、
  `:252-258`（evict 线扫最旧）。容量逼近上限时**每个新 session 创建**触发一次持锁全表扫描，
  锁争用时间与存储量线性相关。

**建议**：两处都按 key hash 分片（N 片各一把锁/一个 strand）；session 增加按
last_access 排序的辅助索引，锁内 O(log n) 摘除；或容量满时拒新（fail-fast）。

> **✅ rate_limit 已修复（2026-12）**：桶表按 IP 哈希分成 32 片，每片独立 mutex，
> 空闲回收按片节流；全局 `total_tracked` 用原子 CAS 预留名额，跨分片并发请求不会
> 一起越过 `max_tracked`。桶满时先解锁所有片，再全局挑最久未访问的桶淘汰，保持
> 原先 LRU 语义。`tracked_clients()` 返回原子计数。回归：64 个并发客户端 +
> `max_tracked_clients(8)`，断言全部放行且跟踪数恰好为 8。
>
> **✅ session store 已修复（2026-12）**：`memory_session_store` 增加
> `set<(last_access, id)>` 辅助索引，`load` / `save` / `destroy` / 过期回收同步维护；
> 容量满时从索引头部 O(log n) 摘除最久未访问的会话，不再持锁全表扫描。回归：
> `session_cookie_test.cpp` 验证 `load()` 刷新 LRU 后淘汰的是 b 而非 a。

### 4.3 `when_all` 用 `std::function` 载体 + 无 fail-fast + 左值重载掏空入参【中】

**证据**：`include/httplib/util/when_all.hpp`

- `:112,127,165-170` —— vector<function<awaitable()>>，move-only awaitable 还要再包一层
  `shared_ptr`：N 个操作 ≈ 3N 次堆分配。
- `:130-131,193-194` —— `wait_for_all()`：一路挂死整体永不返回；一路失败其余继续跑完。
- `:112` 左值引用重载内 `std::move(op)` —— 传 lvalue vector 却被搬空，违反最小惊讶。
- `:174,213` —— 公共头里的 **static** 自由函数（每个 TU 一份拷贝，膨胀目标文件）。

**建议**：接口改 `vector<F>&&` / 可变参数模板（:235-245 已有正确雏形）；
提供 `wait_for_one_error` 变体；static 去掉、inline 化。

> **✅ 已修复（2026-12）**：`when_all` 改为泛型重载——左值 `vector` 复制 callable、
> rvalue `vector` 移动 callable / move-only awaitable；载体统一为
> `std::move_only_function`，去掉 `std::function` + `shared_ptr` 双层包装；公共函数均为
> 模板（不再 static），唯一非模板的 `detail::run(void)` 标为 inline。新增 `when_all_fail_fast`，
> 用自定义 `wait_for_one_exception`
> 取消条件在首个异常后触发 Asio cancellation（取消是否生效取决于被等待操作是否响应）。
> 结果仍按输入顺序返回，错误从 completion-order 的第一个 exception_ptr 抛出。回归：
> `tests/when_all_test.cpp` 覆盖左值不掏空、rvalue awaitable、变参、错误传播、fail-fast、
> void 重载与按移动捕获对象在源对象出作用域后仍存活。`server_impl` 的
> `when_all(std::move(ops))` 调用保持不变。

### 4.4 `request_data` 锁 + typeid 字符串 key【中】

**证据**：`include/httplib/server/request_data.hpp:28-29,49,73,86`（每个操作
`lock_guard`）、`:100-112`（每次 `typeid(type).name()` 拼 key 字符串）。

request 生命周期内单 strand 独占（`thread-model.md` 拓扑本身就是为此设计），该锁
把「谁在并发访问 request」这个本应暴露的问题藏了起来，还付出锁+字符串构造常数。

**建议**：文档化「仅可在会话 strand 上访问」并去锁；key 用编译期 hash 或 MW 注册表 index。

> **✅ 已修复（2026-12）**：`request_data` 去掉 `mutex_`，类文档与 `request::data()`
> 明确「仅会话 strand 访问，内部不加锁」。键改为编译期 FNV-1a
> hash（`__FUNCSIG__` / `__PRETTY_FUNCTION__`）+ tag，不再 `typeid(...).name()`；
> `fetch` / `has` / `erase` 用透明 `key_view` 异构查找，不构造字符串，`store` 才为
> tag 分配一次。原有类型 / tag / decay 测试保留；不再成立的并发删改测试移除。

### 4.5 路由匹配与 404 双遍历

> **✅ 已修复（2026-12）**：`pre_routing` 不再对整棵树做第二遍 `match_nodes`。
> `match_nodes` 新增 per-request `match_context`：每个叶子先由 `collect_allows`
> 汇总 method / WS GET，再由 handler 决定是否继续；命中时 allows 不被使用，
> 未命中时已经完整，405 / 404 语义不变。`ctx.steps` 对递归入口计数，
> 超过 `detail::match_step_limit` 即停止展开，params 在所有回溯路径上同步擦除。
> 回归见 `router_test.cpp` 的 405 多分支、命中不泄漏 Allow、WS-only Allow 与步数上界用例。

### 4.6 headers 每字段一次堆分配【低】

**证据**：`lib/headers.cpp:49-54`

```cpp
header::header(header const& other) : impl_(std::make_unique<impl>(*other.impl_)) {}
```

作者注释自己承认（:47-48）「拷贝一次即一次堆分配：遍历时务必用 auto const&」并把责任推给
调用侧。迭代应产生无所有权的 `header_view`，需要持久化时再升级 owned。

> **✅ 已修复（2026-12）**：`header` 不再持有 `unique_ptr<impl>`，改为单个
> `void const*` 指向底层字段节点；`name()` / `name_string()` / `value()` 在 lib 内用
> `decltype(*iterator)` 推导实际元素类型后转发。拷贝 / 移动 / 赋值退化为指针操作，
> 零堆分配；`fields()` 仍复用协程帧里一个 `header` 并 `rebind` 到各节点。不新增
> `header_view` 类型：`header` 本身已经是无所有权视图，持久化拷贝也不再分配。
> 生命周期仍借用底层 `headers`，集合 erase / 销毁后视图失效。回归：`headers_test.cpp`
> 的 header 字段访问、drain 拷贝与生成器用例。

### 4.7 杂项

- `async_mutex` waiter 用 `deque<shared_ptr>` + cancel O(n) 摘除（`async_mutex_impl.hpp:512,402-406`）
  —— 建议 intrusive hook。
- `least_conn` 选择无原子性：并发请求同选最小后端的窗口（upstream_group.cpp:221-245）。
  ✅ **已修复（2026-12）**：新增 `acquire_least_conn_ticket()`，在同一临界区内完成
  「选最小 active + active+1」；`url(req)` 对 least_conn 走该路径并把 ticket 通过
  `request_data` 留给 `upstream_lease`，lease 不再通过 URL 二次计数。`resolve_url()`
  旧路径保持不变。回归：`proxy_strategy_test.cpp` 的 64 线程并发选路，断言 active
  总和等于请求数且两台后端差值不超过 1。
- base64 当前仅 `auth.cpp` 有一份本地实现，JWT 走 jwt-cpp；仓库内已不存在“三种实现并存”。

---

## 五、静默配置陷阱（fail-open / fail-silent）

以下均为「写错了也不告诉你」的配置/运行行为，建议 fail-fast：

| # | 问题 | 证据 | 建议 |
|---|---|---|---|
| 5.1 ✅ | handler 抛异常时**整条 after 链被跳过**，无 error 钩子 | `router.inl` 异常处理器 + after 异常路径执行；全局 after 在 `router_impl::dispatch` 中异常路径同样执行 | 已提供 `set_exception_handler`，after 短路/异常都执行 |
| 5.2 ✅ | 全局 `use()` 在路由注册**之后**对新路由不生效，无告警 | 已删除注册期 `wrap_global`；`dispatch` 每次请求从 `global_before_`/`global_after_` 现取 | 全局中间件改为请求级管线，天然生效 |
| 5.3 ✅ | 405/404 响应不经过任何全局中间件 | `session` 未命中也调用 `_router.dispatch`；404/405 与 not-found / post-routing handler 同管线 | 全局 before/after 覆盖所有路由结果 |
| 5.4 ✅ | accept 循环任何非 EMFILE 错误永久退环，无自愈无上报 | `server_impl.cpp:216-232`（其余错误 `break`） | ECONNABORTED/EINTR 类 continue；异常退出上报 ec |
| 5.5 ✅ | SSE/NDJSON 用「空载荷/空 value」当 EOF 哨兵，与合法数据同形 | `sse_reader_impl.hpp`（EOF := `sse_event{}`）、`ndjson_reader_impl.hpp`（EOF := null） —— 流结尾改为返回 `errc::no_message` 错误码（调用方应先查 `is_done()`，不引入 EOF 错误码、不改公共 API）；空 `sse_event`（retry-only）与 JSON null 均为合法记录正常交付。SSE 的 `:` 注释心跳仍由 parser 内部吞掉（符合规范），NDJSON 的 null 按主流 NDJSON 库语义作为合法记录交给业务层（原依据"RFC 7464 keep-alive 是 null 行"不成立，RFC 7464 是 RS 分帧且未定义 null 心跳）。回归：`sse_test.cpp` retry-only 用例、`ndjson_test.cpp` "null record is delivered, not treated as EOF" |
| 5.6 ✅ | `Location: //host/path` 协议相对重定向被当相对路径发给原主机 | `client_impl.cpp:216-251`、`http_header_util.hpp:246-261`（两处独立实现，均只判 `http://`/`https://` 前缀） | 抽出共用 `classify_location()` 处理 `//` 分支 |
| 5.7 ✅ | 重定向 drain 把 body 整体读进内存（OOM 面） | `client_impl.cpp:209-213`（`read_string()`）、`downloader_impl.cpp:304-311,557-563`（`read_body()`） | 提供 `response::drain()`（空 sink） |
| 5.8 ✅ | disk_cache 只用 64 位 FNV 哈希做 key，冲突即静默返回错误内容 | `disk_cache_impl.cpp`（put 冲突 `remove_all` 别的 entry；get 无 key 比对） —— entry 新增 `key` 文件落盘完整 key，格式版本 1→2（老 entry 无 key 自动淘汰），`get`/`put` 快速路径/`update_metadata`/`remove` 全部加 key 比对，不匹配按 miss；`get`/`update_metadata` 顺带淘汰错位 entry。回归：`downloader_test.cpp` 的 "disk_cache: key mismatch is treated as a miss" |
| 5.9 ✅ | pool `stats()` future 式重载的 `string_view` 参数可能悬空 | `client_pool.cpp:890-902`（co_spawn 延迟执行，临时 string 已亡）；对照 `downloader_impl.cpp:75-84` 的正确写法已存在 | 参数先拷贝 std::string |
| 5.10 ✅ | `max_size == 0`（不再新建连接）与 `max_total == 0`（不限）语义冲突未文档化 | `client_pool.cpp:374-377` vs `client_pool.hpp:19-25` | 文档写明或统一 0=不限 |
| 5.11 ✅ | ws/proxy `async_connect` 已连接时静默忽略新 target（ws 侧还用 ping 探测、未文档化） | `ws_client_impl.cpp:33-41`、`proxy_client_impl.cpp:41-45` | 显式检查已连接状态 + 文档化 or 返回专用错误 |
| 5.12 ✅ | before 返回 false 且未写响应时落回「默认 404 页」（响应默认状态是 not_found） | `response_impl.hpp:48`、`session.cpp:312` —— `router_impl::dispatch` 返回 bool 表示 handler 是否被执行（false = 全局 before 短路），session 在短路且响应仍为默认 not_found、未发 header 时打 debug 日志提示「before 短路但响应未写」 |
| 5.13 ✅ | url_encode 空格输出 `+`（form 约定用于 path 场景），且 form 解码不把 `+` 还原为空格 | `url.cpp:10-40`、`query_params.cpp:47-75` —— `url_encode`/`url_decode` 固定为 RFC 3986（空格 `%20`、`+` 原样、大写 hex），新增 `form_urlencode`/`form_urldecode`（空格 ↔ `+`），`query_params` 全面改用 form 版本；底层改用 `boost::urls::encode` + `make_pct_string_view::decode`，由 `encoding_opts::space_as_plus` 区分两套语义；非法 `%` 整串原样返回仍沿用 §6.18b 决策，不新增 strict/result 变体。回归：`body_utils_test.cpp` 的 form 往返与 plus/space 区分用例 |
| 5.14 ✅ | 正则段缺 `:` 名时 param_name 退化成整个 pattern 堆进 params | `router_impl::insert` 解析 `{...}` 时校验 `pos == npos || pos == 0` | 注册期抛 `std::invalid_argument`，要求 `{name:pattern}` |
| 5.15 ✅ | `on_released` 字符串配对 miss 时静默 | 见 §2.12；ticket 路径 + miss debug 日志已落地 | 已随 §2.12 修复 |

> **✅ 5.4 已修复（2026-10）**：accept 遇到 `ECONNABORTED` / `ECONNRESET` / `EINTR` /
> `EAGAIN` / `EWOULDBLOCK` 继续等待；`EMFILE` 保留 100ms 退避；`operation_aborted`
> 作为停机正常退出；其余错误记录 `error` 日志并返回 ec。
>
> **✅ 5.6 已修复（2026-10）**：`client` 与 `downloader` 共用
> `redirect::classify_location()`；`Location: //host/path` 先继承当前 scheme 再按绝对 URL
> 解析，authority 变化时仍走跨 origin 的敏感头剥离。
>
> **✅ 5.7 已修复（2026-10）**：新增 `response::drain()`，用固定 8 KiB 缓冲逐块读取并丢弃
> body，不经过 sink/body_state；redirect 与 downloader 的非成功响应均改用它，不再
> `read_string()` / `read_body()` 整体物化。
>
> **✅ 5.9 已修复（2026-10）**：`stats()` 在 `co_spawn` 前把 host/URL 复制成拥有的
> `std::string`，由闭包持有到协程结束；`stats(url)` 的规范化也放在持有副本的协程里。
> 回归用例在池执行器未运行时改写输入，确认查询不再读取调用方缓冲区。
>
> **✅ 5.10 已修复（2026-10）**：`pool_params` 文档明确 `max_size == 0` 表示不再新建连接
> （已有 idle 连接仍可复用），`max_total == 0` 表示全局不限；运行期行为不变。
>
> **✅ 5.11 已修复（2026-10）**：ws/proxy 的 `async_connect` 在已连接时仍返回成功并保留
> 现有连接，但会记录 warning；头部文档明确 target/headers 被忽略，ws 切换前需
> `close()` / `async_abort()`，proxy 需先 `close()`。

---

## 六、API 一致性杂项

| # | 问题 | 证据 |
|---|---|---|
| 6.1 ✅ | ws_client 与 server 端回调命名相同形态完全不同：server 带 `websocket_conn::weak_ptr`，client 的 close 回调**无参**（拿不到死因 ec）；client 读循环把 ec 丢弃 | 双端 close handler 统一改为单签名：server `(weak_ptr, ec)`、client `(ec)`；读循环 ec 与 open 失败 ec 原样传出，所有调用点同步更新；测试 `tests/websocket_test.cpp` |
| 6.2 ✅ | server `close(reason)` 带 reason，client 恒 `"normal"` | `websocket_conn.hpp:66-76` vs `ws_client.hpp:178-187`、`ws_client_impl.cpp:323` |
| 6.3（writer）✅ | 三个 writer 的 ec/throw 双重载是机械复制，而 request read 族又是另一套单身形态 | 三个 writer 的 throw 版改为非 virtual 薄包装，ec 版为唯一 virtual 实现；源码调用不变、vtable 变小；request read 族未动 |
| 6.4 ✅ | `stream_writer::mode::relay` 是反代内部语义却放公共 API，普通用户写 relay 得理解上游分帧 | 公共 `write_header` 删除 `mode` 参数并固定 chunked；`relay` 与 `mode` 收进 `stream_writer_impl`，反代走内部 `write_header_relay()` |
| 6.5 ✅ | `stream_writer` 空 statements: `create_stream_writer` 裸指针 vs `create_sse_writer` unique_ptr（同 §2.8） | `response.cpp:179-199`；已统一为 shared_ptr（低层）/ unique_ptr（高层），内部持 `shared_ptr<stream_writer>` |
| 6.6 ✅ | websocket open handler 抛异常时不关连接、close_handler 不触发；正常路径 close 必回调 —— 生命周期不对称 | `websocket_conn_impl::run` 用 `open_failed` 标志区分两条路径，末尾统一 `async_abort()` 后调用一次 `close_handler` |
| 6.7 ✅ | websocket 读循环无 idle/timeout 定时器（HTTP 路径全程 `expires_after`，WS 没有），半开连接永久占会话表 | `http_server` 新增 `websocket_idle_timeout`（默认 0 禁用）；`websocket_conn_impl` 用独立 idle 监控协程，数据帧与 ping/pong 控制帧均重置计时，超时走统一 `async_abort` + `close_handler`；测试 `tests/websocket_test.cpp` |
| 6.8 ✅ | downloader `download_single` 对永久错误也退避重试；预算耗尽兜底码 `errc::timed_out` 语义错位 | `downloader_impl.cpp:505-514,700`（详见 §3.7） |
| 6.9 ✅ | `fnv1a_64`/`fnv1a_hex` 两处重复实现；base64 三处重复 | FNV 已收敛到 `lib/util/fnv.hpp` 的 `httplib::util::fnv1a_hex()`，两处调用点共用，测试 `tests/fnv_test.cpp`；base64 当前仅 `auth.cpp` 一份本地实现，JWT 走 jwt-cpp，仓库内三处重复已不成立 |
| 6.10 ✅ | ODBC 手工 `#define` SQL Server 按私结构并按推测布局用 `SQL_C_BINARY` 解引用 —— 驱动内布局变更是静默错位 | 布局仍本地复刻（Windows 运行时不带 `msodbcsql.h`），但尺寸钉在编译期 `static_assert`（TIME2=12、DATETIMEOFFSET=20），读取后用 `check_ss_binary_size` 校验 `ind == sizeof`、`check_time_fields` / `check_datetimeoffset_fields` 校验各字段范围，任何偏差抛 `type_mismatch` 而非静默解出错误时间；`lib/db/backend/odbc/odbc_backend.cpp:48-51,741,771` |
| 6.11 ✅ | db 三后端 bind/read 样板同构三写（sqlite 文本 4 分支重复、odbc CHAR/BINARY probe-read 双拼、mysql if/else+static_assert 兜底）—— 新类型需三处同步 | 三后端样板已收敛：SQLite `text`/`date`/`datetime`/`time` 统一走 `bind_text_value()`；ODBC `read_text`/`read_blob` 统一走 `read_var_data<Out, Elem>`；MySQL/ODBC/SQLite/render 的不可达兜底统一为 C++23 `static_assert(false, ...)` |
| 6.12 ✅ | `middleware::data.hpp::store` 要调用方先包 `std::any` 再 `any_cast` 回来，错误时才 bad_any_cast | `store<MW>(request&, MW::value_type, tag)` 按值直传、编译期类型检查；测试 `tests/middleware_test.cpp` |
| 6.13 ✅ | `query_params()`(URL) 与 `as_query_params()`(body) 同名不同物，极易取错 | body 侧统一为 form-urlencoded：`as_form_urlencoded()` / `read_form_urlencoded()` / `body_type::form_urlencoded` / `form_urlencoded_sink`；URL 侧保留 `query_params()` |
| 6.14 ✅ | response 缺 `keep_alive()` 读口；缺少独立状态码设置口 | `keep_alive()` getter 已存在；新增 `response::result(status)` setter；content setter 的 `status` 参数保留为便捷写法；测试 `tests/response_test.cpp` |
| 6.15 ✅ | `verifier::allow_algorithm` 单槽覆盖语义，与「allow 白名单」名义相悖，不支持算法轮换 | 已是追加式白名单 + 空列表 `not_initialized` fail-closed；测试 `tests/jwt_p0_test.cpp` |
| 6.16 ✅ | `websocket_stream` 缺硬关闭原语（teardown/abort），ws_client 只能拿 `socket()` 裸 shut/close 绕过抽象 | `websocket_stream` 新增 `close(ec)`（`shutdown_both` + `close`，close 错误仅在 shutdown 成功时回写）；`ws_client_impl` / `websocket_conn_impl` 均改走该原语；测试 `tests/websocket_test.cpp` |
| 6.17 ✅ | `http_stream::is_peer_alive` 永久改写 socket non_blocking 且不恢复；`close()` shutdown 的错误被 close 覆盖 | `http_stream::is_peer_alive` 读回原值、局部 ec peek、退出前恢复；`close()` 用局部 ec 接 close，仅 shutdown 成功时回写 |
| 6.18a ✅ | `to_url()` 对 IPv6 用裸 `find(':')` 判断，已带括号的 host 变成 `[[::1]]` | `to_url()` 复用 `make_host_value()`，两处方括号/端口判断收敛；测试 `tests/url_test.cpp` |
| 6.18b ✅ | `url_decode` 无错误通道，非法 `%` 转义静默保留 | 底层 `url_decode` 遇到非法转义时**整串原样返回**，不做部分解码；不新增 error/result 通道；测试 `tests/body_utils_test.cpp` |
| 6.19 ✅ | `parse_url` 丢弃 userinfo，URL 身份信息静默消失（host 白名单/缓存键场景有歧义风险） | `url_info` 增加百分号编码 `userinfo` 字段，`parse_url` 填入、`to_url()` 拼回；测试 `tests/url_test.cpp` |
| 6.20 ✅ | 枚举名表三处人工镜像（enums.hpp / enum_conv.hpp 460+ 行 / test 名单），违约静默降级 unknown | `enums.hpp` 用 X-macro 定义 method/status/field 唯一清单；`enum_conv.hpp` 与 `enum_conv_test.cpp` 均从同一清单展开；新增枚举值只改一处 |
| 6.21 ✅ | 可选功能宏曾以 `target_compile_definitions` PUBLIC 注入下游：开关选项同时改变符号有无、ABI 与下游构建要求三件事，下游必须自己记得加同名 `-D` 才能编译；漏带即头文件与库 ABI 静默分叉 | 现为 `target_compile_definitions(${MODULE} PRIVATE ${HTTPLIB_FEATURE_DEFINITIONS})`（`lib/CMakeLists.txt:57`）；公共头零宏，能力失效在 lib 侧运行期收口 |
| 6.22 ✅ | `client::lazy_request` 的 `mode { relay, chunked }` 是反代内部语义却放公共 API，与 6.4 同构；且 `write_body` 的 throw 版被实现类重写了一遍 | 公共 `write_header` 删除 `mode` 参数固定 chunked；`mode` 与 `relay` 收进 `lazy_request_impl`，反代改走内部 `write_header_relay()`（`reverse_proxy_impl.cpp` 内部向下转型）；`write_body` throw 版上移基类内联，派生类只留 ec 版 |
| 6.23 ✅ | `read_some_raw` 把未解压字节暴露给用户，是 relay 的读端却放公共 API（与 6.4 / 6.22 同一处语义泄漏）；用户容易按明文处理压缩体或原样转发漏改 `Content-Encoding` | 两侧公共接口删除 `read_some_raw`，只留 `read_some_body`（无 `Content-Encoding` 时 `codec.cpp` 透传，普通场景行为不变）；反代改走 `get_impl(...).read_some_raw`，raw 仅 `body_reader` 内部可达 |
| 6.24 ✅ | `client::response` 的错误处理与 `server::request` 不一致：typed read 返回 `result<T>`、`read_body`/`drain`/`read_to_file` 返回 `error_code`，同一类读取三套风格 | 统一为 `server::request` 的「抛异常 + `ec` 重载」：typed read 返回 `awaitable<T>`、其余返回 `awaitable<void>`，均新增 `ec&` 重载；`ec` 版落 lib、抛异常版头内联 |
| 6.25 ✅ | 动态条件与 `IN` / `VALUES` 展开散落调用点：手写 ` AND ` 前缀、命名参数与限定名片段，容易漏空值处理或把值拼进 SQL；`fragment` 只有 `+=` / `join` 两种组合方式 | 新增 `eq` / `in_clause` / `values_clause` 静态工厂与 `and_` / `or_` / `&&` / `||`；值在前、列名段在后与既有 `bind_ident` 形态一致；唯一占位符生成收归私有 static 成员；`values_clause` 每列一个 `identifier_parts` 支持限定名，三后端端到端测试覆盖批量插入 |
| 6.26 ✅ | 自由 `bind_ident` 直接聚合构造 `identifier_arg`，绕过 `make_identifier_arg`：成员绑定构造期校验，自由函数拖到渲染期才校验，同一非法标识符的错误时机不一致 | `is_identifier_text` / `validate_identifier` / `make_identifier_arg` 上移到 `binder.hpp` detail，`make_identifier_arg` 同时公开到 `db` 命名空间；自由与成员 `bind_ident` 改走同一工厂并去掉 `_named` 后缀，改用 `bind_ident(parts)` / `bind_ident(name, parts)` 重载，构造时逐段校验；所有入口只接 `identifier_parts`；错误码仍为 `invalid_identifier`，点号不是分隔符、必须按列表传参 |
| 6.27 ✅ | `identifier_arg::parts` 是裸 `std::vector<std::string>`，`values_clause` 又靠字符串实参个数除以 tuple 列数推断列边界，列与段混在同一变参里，调用点难读且容易传错个数 | 以 `db::identifier_parts` 统一标识符段列表，统一由 `db::make_identifier_parts()` 构造以便后续替换内部结构；`identifier_arg::parts` 与 `values_clause` 列参数都用它，每列恰好一个参数，编译期断言列数与 tuple 大小一致；旧均分写法移除 |

> **✅ 6.8 已随 §3.7 修复（2026-10）**：`download_single` 不再重试 `too_many_redirects` /
> 取消等结论性错误，并移除 `errc::timed_out` 兜底，直接返回真实错误。

> **✅ 6.2 已修复（2026-10）**：`ws_client::close` / `async_close` 增加 reason 重载，
> 不再写死 `"normal"`；旧的无参接口保留并等价于 `reason = "normal"`。reason 在
> `co_spawn` 前复制为 `std::string`，避免 `string_view` 悬空。

> **✅ 6.7 已修复（2026-12）**：`set_websocket_idle_timeout()` 默认 `0`（禁用），
> 不替业务定义“空闲”策略；启用后由独立监控协程计时，数据帧和 Beast 自动处理的
> ping/pong 控制帧都会重置 deadline，超时才中止连接并触发 `close_handler`。
> 这样半开连接不会永久留在 `sessions_` 中阻塞 `async_run()` drain，也不会误杀
> 只发心跳不业务数据的连接。

> **✅ 6.16 已修复（2026-12）**：`websocket_stream::close(ec)` 收敛硬关闭语义，
> 客户端和服务端 abort 都不再直接摸 `socket()`。保留现有 `shutdown_both` 行为，
> 没有顺手改成 `http_stream::close()` 的 send-only 策略，避免把行为变化混进抽象收口。

> **✅ 6.1 已修复（2026-12）**：服务端与客户端 close handler 同步改为单一
> 带错误码签名：服务端 `(weak_ptr, ec)`，客户端 `(ec)`。这是源码级破坏性改动，
> 没有做双签名适配。读循环 ec 原样传出，服务端 open handler 异常传
> `operation_aborted`；握手失败仍只由 open handler 报告，不触发 close handler。

> **✅ 6.12 已修复（2026-12）**：`middleware::data.hpp` 的 `store<MW>()` 直接接收
> `MW::value_type`，去掉调用方手动 `std::any` 包装和运行期 `any_cast`；
> 类型不符现在是编译期错误。

> **✅ 6.13 已修复（2026-12）**：body 侧 `as_query_params()` /
> `read_query_params()` 改名为 `as_form_urlencoded()` /
> `read_form_urlencoded()`，`body_type::query_params` 改名为
> `body_type::form_urlencoded`，内部 sink 同步为 `form_urlencoded_sink`；
> URL query 侧保留 `query_params()`。源码级破坏性改动，不加兼容别名。

> **✅ 6.18b 已修复（2026-12）**：`url_decode()` 保持 `std::string` 返回值，
> 遇到非法 `%` 转义时整串原样返回，且不再做“前面合法部分先解码、非法部分留下”
> 的部分解码。错误在最底层函数内消化，调用方无需处理 error/result。

> **状态校准（2026-12）**：6.9 的 FNV 重复已收敛，base64 当前仅 `auth.cpp`
> 一份本地实现、JWT 走 jwt-cpp，“三处重复”已不成立；6.21 的可选宏已是
> `PRIVATE` 编译定义，公共头零宏，表内状态同步更新。

> **✅ 已修正（2026-10）**：统一为「**常在接口 + 运行期失效**」：
> 公共头（含 `jwt*` / `middleware/jwt_auth.hpp`）
> 恒定声明 API、零宏；选项经根 `CMakeLists.txt` 汇总后以 `PRIVATE` 编译定义只
> 注入库自身（测试/示例镜像同一组），宏不进任何导出接口。未启用能力的运行期收口：SSL 抛
> `protocol_not_supported`；JWT 在各自实现文件内以 `#ifdef/#else` 双段定义，
> 失效桩段兜底全部公共入口——对象构造/移动正常（空壳），查询接口静默返回默认值，
> 带 `error_code&` 的入口置 `jwt::error::not_enabled`，`sign()` 返回该错误的 result，
> `jwt_auth_middleware::before()` 抛 `not_enabled` 拒绝请求（fail-closed）；
> DB 基座常编、注册表返回 `unknown backend` 错误码；COMPRESS 无公共 API。

---

## 七、勘误

复核过程中修正了初步分析的 1 条误报：

- **「set_ws_handler 接收 aspects 并静默丢弃」→ 已清理的 API 整洁问题。**
  原代码声明了尾部参数包 `typename... Aspects` 但函数签名未接收任何 aspect 形参；
  传入额外实参会**在编译期失败**（推导无绑定位置），并非静默丢失。
  2026-12 已从 `router.hpp` / `router.inl` 删除该死参数包。

另：§2.1 的 `stop()` future 丢弃、§2.2 的死代码、§1.1 的 fail-open 已逐一对照源码确认为实。

---

## 八、优先级总表

### P0（安全，立即修）

| # | 条目 | 一句话修复 |
|---|---|---|
| §1.1 ✅ | JWT verifier 默认不验签 | `if (!alg_) ec = not_initialized; return;` |
| §1.2 ✅ | `sign()` 丢 header claims | `header_.emplace(algorithm, ...)` 而非整体赋值 |
| §1.3 ✅ | WS 升级 404 不回响应 | 未命中走 HTTP 404 |
| §1.4 ✅ | 流式响应失败不标脏连接（协议 desync） | header 上线闩锁 + 上线后拒绝改写；`response::impl::stream_incomplete()` 内部收口，session 调用；反代上游读失败显式标脏 |
| §1.5 ✅ | CORS 多 origin 静默失效 | 回显请求 Origin + 白名单 + Vary |
| §1.6 ✅ | session id MT19937 | boost UUID 随机生成器（id 整体不透明化） |

### P1（正确性）

| # | 条目 |
|---|---|
| §2.1 ✅ | 析构不等待 stop（文档与实现矛盾） |
| §2.2 ✅ | proxy_client 读失败死代码 |
| §2.3 ✅（契约化） | pool 归还 detached spawn（Asio 语义，文档化停止顺序） |
| §2.4 ✅ | writer 存活即占用连接（必要语义）/ create_lazy_request 工厂化 + 单飞裁决 |
| §2.5 ✅ | 默认构造 response 半数 UB |
| §2.6 ✅ | per-route aspects 所有权 |
| §2.10 ✅（文档） | reverse_proxy / ws_forward location 的 `/*` 契约已在头文件与 README 明确 |
| §2.11a ✅ | `%2F` 逐段解码；`path()` raw + `decoded_segments()` / `decoded_path()` |
| §2.11b ✅ | allows 单遍收集 + 回溯步数上界；优先级为 static→regex→param→wildcard 契约 |
| §2.12 ✅ | 上游健康机制已接入：失败标脏 + 被动半开探测；ticket 替代字符串配对 |

### P2（契约整理）

| 类别 | 内容 |
|---|---|
| §三 ✅ | §3.1 / §3.2 / §3.3 / §3.4 / §3.5 / §3.6 / §3.7 / §3.8 / §3.9 / §3.10 全部完成 |
| §2.7 ✅ | const 收口为 `headers_view` 只读视图 |
| §2.8 / §6.5 ✅ | writer 所有权统一（shared_ptr + weak response） |
| §5.5 ✅ | EOF 哨兵歧义（改用 no_message 错误码） |
| §2.9 ✅（文档） | request/response 使用窗口已文档化；运行期失效断言留作后续 |

### P3（性能 / 基建）

| # | 条目 |
|---|---|
| §4.1 ✅ | 客户端 ssl::context 按 verify/CA 缓存 |
| §4.2 ✅ | rate_limit 分片 + session store LRU 索引 |
| §4.3 ✅ | when_all 去 function 化 + fail-fast |
| §4.4 ✅ | request_data 去锁 + 编译期类型哈希键 |
| §4.5 ✅ | allows 收集并入单遍匹配 + 回溯步数上界（与 §2.11.b 同批） |
| §4.6 ✅ | header 视图内联指针，零堆分配 |
| §六 全部 ✅ | API 一致性顺手收敛 |

---

## 附：建议整改顺序总结

技术上最值得先做的三件事：

1. **在 thread-model.md 同级新增 ERROR_MODEL.md，先给出全库错误模型契约**
   （§三）—— 一次决策解掉十几个分散问题，收益最大；
2. **修 §1.1 / §1.2 两处 JWT fail-open**—— 改动量小、无 API 破坏、价值最高；
3. **给流式响应补 keep-alive 标脏（§1.4）** —— 这是唯一会跨连接产生协议错乱的问题。
   2026-12 由 `response::impl::stream_incomplete()` 内部收口，session 调用，零新增状态成员与公共 API；
   SSE/NDJSON、用户 `stream_writer` 的正常返回未收尾路径也已覆盖。
