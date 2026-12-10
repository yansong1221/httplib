# 更新日志

本文件记录 `httplib` 的重要变更。

格式参考 [Keep a Changelog](https://keepachangelog.com/zh-CN/1.1.0/)，版本号遵循
[语义化版本](https://semver.org/lang/zh-CN/)。

## [未发布]

### 行为

- `session::query(...)` 的所有重载共用渲染/占位符校验路径，但**不进入语句缓存**：参数化查询每次
  都是 prepare → execute → close。需要复用 prepared statement 请用 `sess.stmt(...)` 后重复
  `execute()`；只有 `stmt()/execute()` 使用 session 的 LRU 缓存。
- **`set_http_not_found_handler()` 覆盖所有 404 响应**：不再只对「未命中路由」生效，路由 handler
  自己产出的 404（静态挂载文件缺失、handler 显式返回 `status::not_found` 等）同样会执行，
  且在 `global_after` 之前运行；405 等非 404 响应不触发。
- **请求读取接口统一 `error_code` 重载**：`read_string` / `read_json` / `read_form_data` /
  `read_form_urlencoded` / `read_some_body` / `read_body` 都提供带
  `error_code&` 的不抛异常版本，无 `ec` 版本内联为抛 `system_error` 的薄包装。
  **`read_body()` 的返回类型由 `awaitable<error_code>` 改为 `awaitable<void>`**。
- **`read_some_raw` 收进库内**：`server::request` / `client::response` 不再暴露读取
  未解压原始字节的入口，公共流式读只剩 `read_some_body`（无 `Content-Encoding`
  时即原样透传）。原始字节读取只服务反向代理的内部 relay（`get_impl(...).read_some_raw`），
  避免用户拿到压缩字节后按明文处理或原样转发却漏改 `Content-Encoding`。
- **`read_some_decoded` 更名为 `read_some_body`**：`read_some_body(buffer, ec)` 每次返回一段
  已解压的 body 字节、读到结尾返回 0；名字描述「读一段 body」而非解压实现细节，
  与 `read_body()`（一次性读完整 body）配对。
- **`client::response` 的读取接口与 `server::request` 统一为「抛异常 + `ec` 重载」**：
  `read_string` / `read_json` / `read_form_data` / `read_form_urlencoded` 的返回类型由
  `awaitable<result<T>>` 改为 `awaitable<T>`，`read_body` / `drain` / `read_to_file` 由
  `awaitable<error_code>` 改为 `awaitable<void>`；均新增带 `error_code&` 的不抛异常重载，
  无 `ec` 版本头内联为抛 `system_error` 的薄包装。
- **const 消息的 `base()` / `headers()` 返回只读视图 `headers_view`**：不再返回可写的
  `headers` 借用；需要在旧接口里传 `headers const&` 时用 `as_headers()`。
  `httplib::headers h = resp.base();` 这类隐式转换不再成立。
- **`url_encode` / `url_decode` 改为 RFC 3986 语义**：空格编码为 `%20`、`+` 编码为 `%2B`，
  解码时 `+` 保持原样；query / form 场景改用新增的 `form_urlencode` / `form_urldecode`。
- **SSE / NDJSON 读取器用 `errc::no_message` 表示流结束**：空 `sse_event`（retry-only）与
  JSON `null` 现在是合法记录，不再充当 EOF 哨兵；循环条件应使用 `is_done()`。SSE 流结束时
  会补发最后一个没有空行结尾的事件。
- **`request_data` 改为会话 strand 独占**：去掉内部 mutex，跨线程访问需自行
  `post` / `dispatch` 回该请求的 strand；单次调用的原子性不再保证。
- **JWT `get_payload_claim<T>(key, ec)` 错误码与其余 getter 对齐**：token 解析失败报
  `invalid_token`、JWT 未启用报 `not_enabled`，只有缺 claim / 类型不符才是
  `claim_mismatch`；`std::bad_alloc` 原样透出。无 `ec` 重载仍抛
  `boost::system::system_error`（此前文档误写为抛 boost::json 异常）。

### 数据库

- **`{name}` 标识符占位**：新增 MyBatis 风格的标识符占位符，与值占位符 `:name` 词法隔离。
  通过 `bind_ident(parts)` / `bind_ident(name, parts)`（`fragment`、`session::query` 变参、
  `prepared_statement`）登记表名/列名，渲染时由后端按方言引用后内联，不进入参数。
  `prepared_statement` 支持「片段预置 → 默认 → 本次」三层，`reset()` 只清默认层、保留片段预置。
- **`fragment` 静态工厂与组合运算符**：新增 `eq` / `cmp` / `in_clause` / `values_clause` /
  `and_()` / `or_()`，以及自由 inline `&&` / `||`（不短路，等价于 `and_` / `or_`）。
  条件构造函数收在 `db::sql` 子命名空间（如 `db::sql::eq`）；`&&` / `||` 与 `fragment`
  同在 `db::`，靠 ADL 解析，调用方无需 `using namespace`。
  标识符与值均用进程内唯一名字登记，空片段跳过、冲突时按既有合并规则抛错；
  `cmp` 通过 `db::sql::cmp_op` 枚举选择比较运算符，不接受自由字符串；
  `eq` / `in_clause` 的列参数与 `values_clause` 一样使用 `identifier_parts`。
  `values_clause` 接受 `std::tuple` 行集合与每列一个 `identifier_parts`，
  空集合返回空片段，调用方按后端参数上限分批。
- **`db::sql` 子命名空间**：条件 DSL（`eq` / `cmp` / `like` / `in_clause` / `is_null` /
  `is_not_null` / `order_clause` / `order_keys` / `order_by` / `values_clause` /
  `and_` / `or_` / `escape_like` / `unique_bind_name` / `unique_ident` / `unique_param` /
  `bind_token` / `cmp_op` / `like_escape`）与 `join` 从 `db::` 迁到 `db::sql`，
  避免 `eq` / `like` / `join` 这类短名在 ADL 或 `using namespace` 时与调用方重名；
  `fragment` / `identifier_parts` / `param` / `bind` 等类型与入口仍留在 `db::`。
- **`identifier_parts` 与构造入口统一**：标识符段列表统一为 `db::identifier_parts`
  （`std::vector<std::string>` 别名），
  `identifier_arg::parts` 与 `values_clause` 的列参数都用它；自由、片段成员与
  `prepared_statement` 的 `bind_ident()` 都只接 `identifier_parts`，段列表直接由
  `db::identifier_parts{"a", "b"}` 构造，不再提供 `make_identifier_parts()` 工厂；
  标识符绑定由 `db::identifier_arg` 构造——构造时即逐段按白名单校验，也不再另设工厂；
  非法段（含点号、空格、数字开头）由原来的渲染期提前到构造期抛
  `error::invalid_identifier`。
- **绑定声明类型化**：`param_arg` / `identifier_arg` 从聚合 struct 改为带构造的完整类型，
  位置绑定与命名绑定各由构造重载表达，`make_param_arg()` / `make_identifier_arg()`
  两个纯转发工厂随之删除；`is_named()` 显式表达「name 非空 = 命名绑定」，不再到处写
  `!name.empty()`。
- **`{...}` 兼容 ODBC 转义**：只有 `{}` 内是标识符形态（字母/下划线开头，仅含字母/数字/下划线）
  才当占位符；`{fn NOW()}`、`{call p(?)}`、`{d '...'}` 等含空格/引号的花括号原样交给驱动。
  标识符形态但未绑定会抛 `unbound_identifier`。
- **新增错误码 `duplicate_identifier`**：合并多个 `fragment` 时同名命名标识符不再静默
  后者覆盖，改为与命名值参数一致（`duplicate_parameter`）抛错。
- 合并只含标识符、无文本的片段时不再丢弃其标识符绑定。
- **ODBC SQL Server 时间类型读取加校验**：`TIME` / `DATETIMEOFFSET` 仍按 `SQL_C_BINARY` 读取本地
  复刻的结构体，但尺寸钉在编译期 `static_assert`，读取后校验返回字节数与各字段范围，驱动布局
  变更时以 `type_mismatch` 报错，不再静默解出错误时间。
- **新增调用点显式重试**：库默认**一次都不重试**，只有把 `retry_policy`（如 `db::retry_deadlock()`）
  和 `db::bind(...)` 一起传进 `query()` / `prepared_statement::execute()`，或传给
  `with_transaction(f, db::retry_deadlock())` 时才重试。预设 `retry_deadlock()` / `retry_transient()` /
  `no_retry()`；退避为指数 + 总耗时预算，`retry_event` 观测回调随调用点走（不是会话级配置）。
- **驱动错误归一化**：MySQL 1213 / SQL Server 1205 / ODBC SQLSTATE `40001` / SQLite `BUSY`·`LOCKED`
  归类为 `error::deadlock`；MySQL 1205 / SQL Server 1222 归类为 `error::lock_timeout`；连接断开类
  （MySQL 传输错误、ODBC SQLSTATE `08xxx` 与 Azure 瞬态码）归类为 `error::connection_lost`。
  死锁不再被当成断连，语句缓存不会被清空。
- **重试安全规则**：事务内给单条语句加重试会抛 `error::invalid_retry_scope`（整事务重跑请用
  `with_transaction(f, ...)`）；多语句文本 SQL 永不重跑；`operation_aborted` 永不重试；
  `retry_connection_lost` 需显式打开（语义是 at-least-once）；COMMIT 阶段断连改抛
  `error::outcome_unknown` 且不自动重试。
- **失败的回滚也会复位 `in_transaction`**：服务端已因死锁回滚后再 `ROLLBACK` 会报错，此时事务
  实际已结束，标志位不再停留在 true。
- **错误消息里的 SQL / 参数只保留短预览**：`db_exception::what()` 附加的原始 SQL 与每个参数
  最多 256 字符（超出以 `...` 标示），避免大 SQL / BLOB 把异常消息和日志撑到数 MB；驱动诊断
  文本仍按各自缓冲钳制（ODBC 1024 字节）。

### 已知问题

- **路由正则的 ReDoS 检查是启发式的。** 注册期会拦截嵌套量词（`(a+)+`）与被量词作用且含交替的
  分组（`(a|aa)+`），但不覆盖不带分组的连续无界量词（`a*a*a*b`）。这些情况由
  `regex_subject_max`（单路径段 1024 字符）限制最坏输入规模兜底，不保证线性时间匹配。
  彻底解决需改用 RE2 或自建 NFA 引擎。pattern 属于部署者代码而非外部输入，故此项为自伤风险
  而非可远程利用的漏洞。
- **按 IP 的限流无法约束跨 IP 的请求总量。** 任何按来源 IP 限流的方案都有这个固有上限；
  需要总量保护时应在服务端之前加一层网关。

## [1.0.5] — 未发布

首个计划发布的版本。`CMakeLists.txt` 中的 `project(httplib VERSION 1.0.5)` 已就位，但尚未打
tag；以下变更相对仓库初始状态累积。

### 安全

以下问题经 `ANALYSIS_REPORT.md` 审计发现并修复，每项均含回归测试或代码复核。

- **上传路径逃逸**：multipart 落盘文件名改为 basename + 随机前缀，并做目录 containment 校验
  （防止同名上传互相覆盖与 `../` 逃逸）。
- **JWT 校验**：强制算法白名单（拒绝 `alg` 混淆/降级），校验 `exp` / `nbf` 并支持 clock skew，
  签名比较改为常量时间（消除 timing side channel）。
- **URL 解码越界**：`%xx` 解码的边界与非法输入处理。
- **Range 边界**：畸形 `Range` 头不再越界读。
- **目录列表注入**：目录 HTML 输出做 escaping，并对符号链接做 containment 约束。
- **静态目录边界**：mount point 改用 `decoded_segments()` 做前缀匹配与逐段校验；目录存在但
  URL 无尾 `/` 时 301 补齐；段内 `%2F` 不再变成文件系统目录层级。
- **CONNECT 开放代理**：默认拒绝 CONNECT（405），启用时走完整 pre/post-routing 管线。
- **资源上限（DoS）**：统一 header / body / 解压后大小 / multipart 字段数与单 part 大小 /
  Range 段数上限；解压限额只约束**解压产出**，不会被压缩长度预检绕过。
- **长期容器淘汰**：限流桶与会话存储增加容量上限、空闲清扫与最久未访问淘汰（默认策略为
  淘汰最旧，可选拒绝新客户端）。
- **客户端 IP 伪造**：`get_client_ip()` 默认不再采信 `X-Forwarded-For`；新增
  `set_trusted_proxies()`，仅对声明的可信代理网段从右向左解析 XFF。
- **跨域重定向**：删除敏感 header，禁止向未授权协议降级；下载器校验完整性并修复重定向连接复用。
- **异常详情泄漏**：错误响应不再回传内部异常细节。
- **下载缓存污染**：cache key 纳入 scheme/host/port 与认证上下文，校验最终 URL，尊重
  `no-store` / `Vary: *`。
- **客户端部分写入**：仅在零字节写入时允许重试。
- **路由路径混淆**：请求路径改为先按原始 `/` 分段、再逐段百分号解码，`%2F` 不再
  变成段分隔符；`/api%2Fsecret` 不再命中 `/api/secret` 或 `/api/*`。新增
  `request::decoded_segments()` 提供保留段边界的精确值；`request::decoded_path()`
  提供完整解码字符串（有损，仅供展示/兼容）；`request::path()` 改为返回原始编码路径。

### 修复

- **并发**：session 绑定 per-connection strand 并串行化 I/O 与 abort；连接池 teardown 改为
  先清空池状态再关连接；修复流式读取的连接级并发竞争。
- **路由**：移除 `router_impl` 的 `shared_mutex`——该锁保护不完整（not-found/post handler
  读写皆无锁、派发时无锁遍历中间件、`pre_routing` 返回的裸指针在锁释放后仍被解引用），
  改为明确「仅启动前配置」契约。
- **路由分段**：路径段严格按原始 `/` 切分，不再 trim 段内空格或合并连续 `/`；`/a`、
  `/a/`、`/a//b` 互不相等，根路径 `/` 只产生一个空段。通配符余量保留空段
  （`/files//x` 的 `*` 为 `/x`）。
- **正则准入**：注册期拦截灾难性回溯形态，限制 pattern（256 字符）与路径段（1024 字符）长度。
- **WebSocket**：写入由背压式 mutex 串行化，不再使用无界队列。
- **流式读取**：NDJSON reader 不再丢末条记录；压缩 SSE / NDJSON 尾部不再被截断；HEAD 保留
  `Content-Length`；零长缓冲读空 body 不再空转。
- **下载器**：修复多段续传、Range 回退与进度计数。
- **上游健康与租约**：反代/WS 的上游传输失败现在会标脏对应 backend；`upstream_group` 采用
  `healthy / unhealthy / half_open` 三态，失败冷却 5s 后由下一个真实请求做单飞半开探测，
  成功恢复、失败或取消重新计时。provider 新增 ticket 生命周期
  （`acquire_ticket` / `release_ticket` / `report_success` / `report_failure`），
  `upstream_group` 按 ticket 配对，不再依赖 URL 字符串精确匹配；旧
  `on_acquired` / `on_released` 作为默认路径保留。
- **反向代理流式转发被整体超时掐断**：反代内部上游连接池此前沿用默认的
  `timeout_policy::overall`（30s，从建连起固定计时），流式响应（SSE、分块大文件）与慢
  上传在交换满 30s 时被中途取消，客户端表现为 body 未传完即断连。现改为按空闲计时
  （`step`，60s）：只要求相邻两次读/写之间的停顿不超过 60s，等价 nginx 的
  `proxy_read_timeout` / `proxy_send_timeout`，只要上游还在出数据就持续转发。
- **反向代理上游中途失败后复用下游连接**：响应头（以及可能的 body 前缀）已发出、上游
  读 body 却失败时，反代此前直接 `return` 并保持 keep-alive，半截 chunked body /
  短于 `Content-Length` 的连接会被继续复用，客户端把下一条响应当成本响应 body 的延续。
  现在该路径显式置 `keep_alive(false)`，由 session 关闭下游连接（上游连接由 response
  析构时的未读完校验关闭）。
- **流式响应未收尾导致跨请求协议错乱**：handler 写出响应头后正常返回却未用
  `more=false` 收尾（SSE / NDJSON / 用户 `stream_writer` 均可能）时，连接此前仍被复用，
  客户端把下一条响应头当作上一条 body 的延续。现由内部接口 `response::impl::stream_incomplete()`
  收口判断（复用 serializer 完成态与已有的 `stream_writer_`，零新增状态成员，不新增公共 API），
  `session::http_task::async_write` 据此决定是否标脏。`body_done()` 保持
  纯 serializer 完成态；反代在转发前先用上游 `is_body_done()` 判断是否无 body
  （204/304/CL:0），无 body 时直接写空收尾块驱动 serializer 到 done。
- **404/405 绕过全局中间件**：未命中路由此前直接写错误响应，global before/after 只绑在
  已注册 handler 上，限流/CORS/审计覆盖不到 404/405。现删除注册期 `wrap_global`，
  由 `router_impl::dispatch` 在请求级统一执行全局切面、路由处理器、not-found /
  post-routing handler；`post_routing_handler` 明确为最后一个全局钩子，在 `global_after` 之后执行。
- **正则路由段缺参数名**：`{\d+}` / `{:\d+}` 此前会静默把整个正则（或空串）当参数名，
  命中后在 `path_param` 里产生畸形键。现在注册期即抛 `std::invalid_argument`，要求
  `{name:pattern}` 格式。
- **`http_stream::is_peer_alive` 泄漏 non_blocking 状态**：探测后 socket 永久保持非阻塞，
  后续同步 I/O 会得到 `would_block`，且该状态随连接池复用跨请求泄漏。现在探测前读回原值，
  用局部 `ec` 完成 peek 并立即恢复；`close()` 也不再让 `close()` 的错误覆盖 `shutdown()` 的错误。
- **WebSocket open handler 异常路径不对称**：open 抛异常时此前直接 `co_return`，既不 abort
  连接也不触发 `close_handler`。现在 open 失败直接跳出读循环，`run()` 末尾统一
  `async_abort()` 后调用一次 `close_handler`；`close_handler` 自身抛异常仍只记日志。

### 变更

- **新增 `router::set_exception_handler`**：路由 handler 抛出的异常不再只能回默认 500，
  可注册同步或协程处理器，按异常类型自定义状态码与响应体；aspect 与 pre/post-routing
  阶段的异常仍由框架兜底 500。
- **`response` 新增 `keep_alive()` / `keep_alive(bool)`**：handler 可读取或设置连接是否复用；
  设置会同步写入 `Connection` 头，框架据此决定响应后是否关闭连接。
- **公共 API 不再暴露 Boost.Beast 类型**（`880f686`），Beast 别名移入私有
  `lib/beast_alias.hpp`。
- **Body 子系统重构**：`body_state` 取代原 `any_body::value_type`，按 `Content-Type` 选择
  body 类型，提供 `as_string()` / `as_json()` / `as_form_data()` / `as_form_urlencoded()`
  类型化访问器。
- **枚举转换**改为 X-macro 名字表；`fields()` 改为生成器，header 改为 PIMPL 借用视图。
- **`upstream_provider` 扩展**：新增带默认实现的 `acquire_ticket()` /
  `release_ticket()` / `report_success()` / `report_failure()`；默认返回 0 时继续使用
  legacy `on_acquired()` / `on_released()`，现有自定义 provider 源兼容。新增虚函数会改变
  vtable，二进制接口需重新编译。
- **反向代理 location 文档**：明确 `set_reverse_proxy` / `set_ws_forward` 的 location
  是路由模式；`"/api"` 只匹配精确路径，子树用 `"/api/*"`，且只支持静态前缀。
- **削减公共头的 Boost 传递依赖**；`ticker` 改用 PIMPL。
- **新增中间件**：限流、Session、JWT 认证、DB 等。中间件改为「切面」形态：作为
  `set_http_handler` 的尾随可变参数传入，或经 `router::use()` 全局注册，可提供
  `before()` / `after()`。
- **`client::lazy_request` 收敛分帧模式**：`write_header` 去掉 `mode` 形参，固定 chunked；
  反代需要的 relay（保上游分帧透传）下沉到 `lazy_request_impl` 的内部 `write_header_relay()`。
  同时把不抛异常的 `write_header(..., ec)` 定为唯一虚函数，抛异常版本改为基类内联包装；
  `write_body` 同理，异常版本由派生类实现上移到基类内联。
- **`request::path()` 语义明确化**：返回 target 中 `?` 之前的原始路径（保留
  percent-encoding）；新增 `request::decoded_segments()` 返回逐段解码结果，
  `request::decoded_path()` 返回完整解码值。路由注册 key 按解码后的字面文本匹配。

### 文档

- `THREAD_MODEL.md`：完整 strand / mutex 拓扑与并发契约。
- `README.md`（中文）与 `README.en.md`（英文）互链。
- `SECURITY.md`：漏洞报告渠道与部署者责任清单。

### 已知不兼容变更

从早期版本迁移时需注意（项目此前未发布正式版本，此处记录以固定当前 API）：

- `request::merge()` 更名为 `request::replace()`。
- `router::use()` 的中间件改为「切面」形态，不再是简单的请求处理器。
- `any_body::value_type` 移除，改用 `body_state` 与类型化访问器。
- 公共头不再包含 `boost/beast/*`。
- `request::path()` 不再返回百分号解码后的路径；需要保留段边界的解码值时改用
  `request::decoded_segments()`，仅需展示字符串时用 `request::decoded_path()`
  （注意 `%2F` 与真实分隔符不可区分）。
- `client::lazy_request::mode` 枚举移除，`write_header` 不再接受 `mode` 参数：普通调用直接
  `write_header(method, target, headers)` 即为 chunked；relay 只供反向代理内部使用。
- `server::request::read_some_raw()` / `client::response::read_some_raw()` 移除；需要字节级
  透传请走内置 `set_reverse_proxy`，不要再手写 relay。
- `server::request::read_some_decoded()` / `client::response::read_some_decoded()` 更名为
  `read_some_body()`，签名与语义不变（返回一段已解压 body，0 表示读完）。
- `client::response::read_string/read_json/read_form_data/read_form_urlencoded` 由返回
  `result<T>` 改为返回 `T`（失败抛 `system_error`），并新增带 `error_code&` 的重载；
  `read_body` / `drain` / `read_to_file` 由返回 `error_code` 改为返回 `void`，同样新增
  `ec` 重载。原来判断 `result` / `error_code` 的调用点需改用 `ec` 重载或捕获异常。

## [1.0.5] — 链接

- 许可证：[BSL-1.0](LICENSE)
