# 头文件布局

> 返回 [README](../../README.md)

`include/httplib/` 的顶层只放两类文件：**底座头**（宏、命名空间别名与通用错误码）和**模块门面**（一个 `#include` 拿全一个模块）。真正的类型都在子目录里。

## 底座头

| 头 | 提供 | 代价 |
| --- | --- | --- |
| `export.hpp` | `HTTPLIB_API` | 无 |
| `forward.hpp` | `net` / `ssl` / `tcp` 别名、`spdlog::logger` 前向声明 | 不含重量级标准头 |
| `fs.hpp` | 上述别名 + `fs = std::filesystem` | 引入 `<filesystem>` |
| `error.hpp` | 通用错误码 `httplib::error`（`not_found` / `invalid_value`） | 只带 `<boost/system/error_code.hpp>` |

新公共头按「要什么取什么」选择：

- 只用到 `HTTPLIB_API` → `#include "httplib/export.hpp"`
- 用到 `net::` / `ssl::` / `tcp` → `#include "httplib/forward.hpp"`
- 用到 `fs::path` 之类 → `#include "httplib/fs.hpp"`（它已带上 `forward.hpp`）
- 用到 `httplib::error`（值提取失败）→ `#include "httplib/error.hpp"`

不要为了拿 `HTTPLIB_API` 去包含 `fs.hpp`：那会把 `<filesystem>` 塞进每个使用者的 TU。`db/` 的公共头是这条规则的样板——它们只包含 `export.hpp`。

## 模块门面

| 门面 | 展开到 |
| --- | --- |
| `server.hpp` | `server/` 与 `server/middleware/`（含 `jwt_auth.hpp`，会连带 `jwt.hpp`） |
| `client.hpp` | `client/` |
| `url.hpp` | `url/` |
| `util.hpp` | `util/` 全部 12 个头 |
| `db.hpp` | `db/{value,sql,runtime}` |
| `dto.hpp` | `dto/` |
| `json.hpp` | `json/` + `dto.hpp` |
| `jwt.hpp` | `jwt/` |
| `query.hpp` | `query/` |

门面是便利头，不是默认包含方式——生产代码里按需包含子目录中的单个头更省。`version.hpp.in` 由 CMake 生成，不属于上面两类。

## 子目录

| 目录 | 内容 |
| --- | --- |
| `http/` | 服务端与客户端共用的线上词汇：`enums.hpp`（method / status / field，X-macro 是唯一事实来源）、`headers.hpp`（`header` / `headers`）、`body.hpp`（`body_type` + `body_error`）、`form_data.hpp`、`websocket_message.hpp` |
| `server/` | `http_server` / `router` / `controller` / `request` / `response` / `websocket_conn` / 流式写出器 / 代理策略；中间件在 `server/middleware/` |
| `client/` | `http_client` / 请求与响应 / 连接池 / 下载器 / 磁盘缓存 / 代理隧道 / WebSocket 客户端 |
| `db/` | 分层见 [数据库](db.md) |
| `dto/` `json/` `query/` `jwt/` `url/` `util/` | 各自模块 |

## 命名空间

一句话：**命名空间由「这些类型归谁」决定，目录不产生命名空间；模块的内部辅助设施挂到 `<那个命名空间>::detail` 下。**

| 层 | 命名空间 |
| --- | --- |
| 公共类型 | `httplib::client` / `server` / `db` / `json` / `query` / `jwt` / `url` / `util`；中间件是 `server::middleware` |
| 根 `httplib::` | 线上共享词汇（`method` / `status` / `field` / `header` / `headers` / `body_type` / `form_data` / `websocket_message`）、`error`、DTO 宏与 `dto_*` 辅助 |
| 真正的子语言 | `db::sql`（表达式与片段拼装）、`db::literals`（SQL 字面量） |
| 内部辅助 | `db::detail` / `server::detail` / `client::detail` / `jwt::detail` / `util::detail`；根命名空间的内部辅助集中在 `httplib::detail` |

由此推出四条约束：

- `lib/` 的目录名**不**产生命名空间。`lib/http/`（cookie、内容协商、Range、HTTP Date）、`lib/html/`（目录列表渲染）、`lib/body/`（body 读写、编解码、multipart 边界）、`lib/stream/`（socket 流层）里的代码全在 `httplib::detail`，不是 `httplib::html` / `httplib::body` / `httplib::stream`。保留自己命名空间的是自洽子系统：`httplib::compress`（压缩后端抽象）与 `httplib::websocket`（`lib/websocket/`，协议细节辅助在 `httplib::websocket::detail`）。
- 不要拿「功能」当命名空间。`http_header_util` / `redirect` / `enum_conv` / `helper` 这类函数袋一律并入所属模块的 `detail`（`client::detail` / `httplib::detail` / `server::detail`）。
- `detail` 只装**跨类型共用的辅助**；一个模块自己的实现类留在模块命名空间里：`server::router_impl`（`lib/server/router_impl.h`）、`client::impl`、`util::get_mime_type`（`lib/util/mime_types.hpp`）。不是「只要不在公共头里就往 `detail` 塞」。
- 根命名空间的内部辅助在 `httplib` 内部引用时必须写全 `httplib::detail::`，因为 `client` / `server` 里也有同名的 `detail`，短写会被解析到 `client::detail` / `server::detail`。

## 命名约定

子目录内的头按内容命名，不强制与主要类型同名：`value/into.hpp` 里没有 `into` 类型、`runtime/pool.hpp` 里是 `connection_pool`。四条固定下来的规则：

- 前向声明头一律叫 `fwd.hpp`（`db/fwd.hpp` / `client/fwd.hpp` / `server/fwd.hpp`），不叫 `xxx_fwd.hpp`。
- 模块的错误码头一律叫 `error.hpp`（`db/`、`client/`、`jwt/`），不叫 `errors.hpp`。
- 扩展名只用 `.hpp`；`.inl` 只给必须包含在类定义之后的模板实现（`server/router.inl`），`.h` 只出现在 `lib/` 内部。
- `lib/` 内部的后缀有分工：`.h` 是类声明、定义在同名 `.cpp` 里，`.hpp` 是 header-only（模板 / `inline`）。三个例外：`client/request_impl.h` 与 `client/response_impl.h` 的实现在 `request.cpp` / `response.cpp`；`server/websocket_conn_impl.hpp` 另有一个 `.cpp`。

## 新增头文件放哪

1. 只被一个模块用 → 放该模块目录，不要放顶层。
2. 服务端与客户端都要用 → 放 `http/`（前提是它确实是 HTTP 概念），否则放对应的共享层。
3. 需要新的命名空间别名或第三方前向声明 → 加进 `forward.hpp`；只有会引入 `<filesystem>` 的东西才加进 `fs.hpp`。
4. 顶层新增门面之前先问：这个模块值得「一次拿全」吗？只有一个头文件的目录不需要门面。

## 为什么这样分

旧布局把五类东西堆在顶层：门面（`db.hpp`）、底座（`export.hpp` / `forward.hpp` / `config.hpp`）、消息部件（`enums.hpp` / `headers.hpp` / `form_data.hpp` / `websocket_message.hpp`）、零散枚举（`body_type.hpp` / `body_error.hpp`）与生成头。后果有三个：23 个公共头为了拿 `HTTPLIB_API` 包含了 `config.hpp`，把 `<filesystem>` 带进每一个使用者；门面只有 5 个模块有，另外 4 个模块的用户得自己记路径；`body_type.hpp` 与 `body_error.hpp` 加起来不到 50 行的两个头分散在顶层。现在顶层只剩底座与门面，规则收敛成「要什么取什么」。
