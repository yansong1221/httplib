# 更新日志

本文件记录 `httplib` 的重要变更。

格式参考 [Keep a Changelog](https://keepachangelog.com/zh-CN/1.1.0/)，版本号遵循
[语义化版本](https://semver.org/lang/zh-CN/)。

## [未发布]

### 新增

- **服务端 HTTP/2（可选）**：新增 `HTTPLIB_ENABLED_HTTP2` 开关（依赖 nghttp2），支持明文
  h2c prior-knowledge 与 TLS ALPN `h2`，同一端口可与 HTTP/1.1 共存。通过协议无关的
  `server_connection` 薄接缝接入 `lib/server/http2/` 前端，业务层与 HTTP/1 热路径不变；
  支持多路复用、请求/响应流控、单流超时与 RST_STREAM、413/431/400 协议级拒绝以及停机
  GOAWAY。客户端仍为 HTTP/1.1。

## [1.0.5] — 2026-12-30

### 新增

- **request / response 的 DTO 反射接口**：服务端 `request` 增加 `query_as<T>()` /
  `try_query_as<T>()`、`as_form_urlencoded<T>()` / `try_as_form_urlencoded<T>()`、
  `as_json<T>()` / `try_as_json<T>()` 与惰性 `read_json<T>()` / `read_form_urlencoded<T>()`
  （带 `error_code&` 重载）；`server::response` 增加 `set_json_content(dto)`；
  `client::request` 增加 query DTO 构造函数与 `set_json_body(dto)` /
  `set_form_urlencoded_body(dto)`；`client::response` 增加同样的 `as_json<T>()` /
  `try_as_json<T>()` / `as_form_urlencoded<T>()` / `try_as_form_urlencoded<T>()` 与惰性
  `read_json<T>()` / `read_form_urlencoded<T>()`。所有接口复用 `HTTPLIB_DTO` 登记、别名与
  参与标志。
- **`httplib::json::try_value_to<T>(jv)`**：与 `boost::json::try_value_to` 对齐的非抛异常
  版本，返回 `boost::system::result<T>`；`value_to` 改为调用它的抛异常薄包装。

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

- **SQLite 后端改为异步 strand 执行**：sqlite3 调用（打开/连接、prepare、绑定执行、ping、事务、
  语句 finalize 与关闭连接）统一投递到进程级共享 `net::thread_pool`，每条连接绑定到池上的
  独立 strand 串行执行。慢查询或 `busy_timeout` 忙等待不再阻塞调用方 io 线程；
  公共 `session` / `prepared_statement` API 不变。
- **`HTTPLIB_DTO_COLUMN(TYPE, MEMBER, FLAGS)` 声明成员的参与标志（db / json / query）**：通用的 ADL 声明机制在 `httplib/dto/column.hpp`，各适配器的标志枚举、常量、`|` 组合与跳过判定分别在 `httplib/db/column.hpp`、`httplib/json/column.hpp`、`httplib/query/column.hpp`；可在类型所在命名空间为登记的 DTO 成员声明三种适配器的标志（同一成员可分别声明）：
  - 数据库 `httplib::db::column`：`httplib::db::skip_insert` / `httplib::db::skip_update` / `httplib::db::skip_select`。`skip_insert` 作用于 `insert_builder::values(dto / rows)` 与 `columns<T>()`；`skip_update` 作用于 `update_builder::set(dto, mode)` 与 `on_conflict_update(dto, target...)` 推导的更新列（与 insert 列取交集）；`skip_select` 作用于 `select_builder::columns<T>()`、三类 DML builder 的 `returning<T>()`、`row::to<T>()` 与整行 `db::into(...)`（读侧不读取该成员、保留默认值、结果集无需该列）。内部 `for_each_member` 增加按 `db::column_operation` 过滤的重载；`dto_columns<T>` 改为 `dto_columns<T>(db::column_operation)`。某操作下全部成员都被跳过时抛 `std::invalid_argument`；`where_eq(dto, mode, cols...)` / `sql::dto_eq(dto, mode, cols...)` 的显式列不受影响。
  - JSON `httplib::json::column`：`httplib::json::skip_read` 让 `json::value_to` 忽略输入字段（别名与成员名都忽略、保留默认值，输入缺该字段也不报错），`httplib::json::skip_write` 让 `json::value_from` 省略该成员（含别名键）；嵌套类型、容器与别名递归生效。
  - query `httplib::query::column`：`httplib::query::skip_read` 让 `query::from` / `try_from` 忽略该 key，`httplib::query::skip_write` 让 `query::to` 不写该 key；全部跳过时返回默认 DTO / 空 `params`（不抛错）。
  - 方向语义统一为「read = 外部表示读入 DTO，write = DTO 写出到外部表示」。宏靠 ADL + 成员指针绑定，`FLAGS` 枚举类型区分作用域，写错命名空间由宏内 `static_assert` 拦下，基类声明对派生类型生效。
- **DTO 反射补齐列清单 / WHERE 等值 / 单行插入 / UPSERT**：`select_builder::columns<T>()`（可带表限定前缀）、`insert_builder::columns<T>()` 及 `insert_builder` / `update_builder` / `delete_builder` 的 `returning<T>()` 由 `dto_columns<T>()` 复用 DTO 列顺序；`where_eq(dto, mode, cols...)` 挂在 select / update / delete builder 上，仅对列出的列生成 AND 等值条件（按 DTO 列名/别名匹配标识符最后一段，`mode` 显式选择 `std::optional` 空值生成 `IS NULL` 或跳过，未知/空列或不支持绑定抛 `std::invalid_argument`），并由自由函数 `sql::dto_eq(dto, mode, cols...)` 返回 `sql::expr` 供 JOIN ON / HAVING 复用；`insert_builder::values(dto)` 直接插入单条 DTO；`insert_builder::on_conflict_update(dto, target...)` 以指定冲突键推导更新列（参与 INSERT 且未 `skip_update` 的 DTO 列去掉冲突键），空冲突键或无更新列抛 `std::invalid_argument`。
- **DTO 反射等值条件增加空值策略（`dto_null_mode`）**：`sql::dto_eq` / builder 的 `where_eq` 第二个参数必须显式传入 `db::sql::dto_null_mode`：`compare` 保持精确匹配（`nullopt` → `{col} IS NULL`），`skip` 跳过空 optional 列（有值才生成 `{col} = ?`，非 optional 成员始终参与；请求列全部被跳过时抛 `std::invalid_argument`，不放宽成无 WHERE）。列清单支持变参 / `initializer_list` / `std::span`，不受 `HTTPLIB_DTO_COLUMN` skip 标志影响；空列清单、未知列名或空标识符同样抛 `std::invalid_argument`。自由函数 `sql::dto_eq(dto, mode, cols...)` 返回 `sql::expr` 供 JOIN ON / HAVING 复用。
- **DTO 表名解析（默认类名，可选 `HTTPLIB_DTO_TABLE` 别名）**：`HTTPLIB_DTO` / `HTTPLIB_DTO_REGISTER` 登记时记录类型名，`sql::table_name<T>()` 默认返回去掉命名空间前缀的类名（如 `app::user` → `user`），无需任何额外声明；只有类名不是想要的表名时才用 `include/httplib/db/table.hpp` 的可选 `HTTPLIB_DTO_TABLE(TYPE, "app.users")` 覆盖（与别名 / 键同样靠 ADL 与类型绑定，写在类型所在命名空间，类型须先用 `HTTPLIB_DTO` 登记；可含点号表示 schema 限定名）。未登记类型在 `sql::table_name<T>()` 编译期 `static_assert` 报错。新增按类型的入口：`select_builder::from<T>(alias)`、`sql::insert_into<T>()`、`sql::update<T>(alias)`、`sql::delete_from<T>(alias)`，显式传表名的重载保留。
- **DTO 反射 SQL 入口统一收进 `sql/reflect.hpp`**：名称解析（`sql::col_name<&T::m>()` / `sql::table_name<T>()`）、成员指针列引用 `sql::col<&T::m>([qualifier])`、列 / 值推导（`sql::dto_columns<T>(op)`、DTO 行集合的 `make_values` / `values_clause`）与反射条件（`dto_eq` / `dto_key_eq` / `dto_null_mode`）统一声明在 `httplib/db/sql/reflect.hpp`；元数据读取统一经 `httplib/db/conversion.hpp`（新增 `detail::table_name_of`）。通用的 `sql/expr/*` 与 `sql/dsl.hpp` 不再依赖 DTO 元数据（只包含它们时只提供 tuple / 手写入口）；`col_name` / `table_name` 统一为编译期 `noexcept`、返回静态存储 `std::string_view`、缺少元数据由函数体内 `static_assert` 以 `httplib: col_name:` / `httplib: table_name:` 前缀报错。各 builder 头按需包含 `sql/reflect.hpp`，`httplib/db.hpp` 仍聚合全部入口。
- **`sql::values_clause(dto_rows)` DTO 重载**：行是登记过的 DTO 时，列清单与绑定值都由成员推导（别名、`skip_insert` 过滤、optional 空值落 NULL，与 `insert_builder::values(dto / rows)` 一致），生成 `({col}, ...) VALUES (...)` 片段；空集合返回空片段，可直接拼接或传给 `insert_builder::values(fragment)`。
- **DTO 键元数据（`HTTPLIB_DTO_KEY`）与 `where_key` / 默认 upsert 冲突键**：新增 `include/httplib/db/key.hpp` 的 `HTTPLIB_DTO_KEY(TYPE, MEMBER)`（与别名 / 列参与标志同样靠 ADL + 成员指针绑定，写在类型所在命名空间，类型须先用 `HTTPLIB_DTO` 登记；复合键按声明顺序写多条）；`select_builder` / `update_builder` / `delete_builder` 新增 `where_key(dto)`，自由函数 `db::sql::dto_key_eq(dto)` 返回键等值条件 `sql::expr`，键列名遵循 `httplib::dto::db` 作用域别名且不受 `HTTPLIB_DTO_COLUMN` skip 标志影响；无键声明、键类型不可绑定或可空键为 `nullopt` 时抛 `std::invalid_argument`。`insert_builder::on_conflict_update(dto)` 无显式目标时自动取键成员作冲突目标（同时新增内部 `detail::for_each_key`）；显式 `on_conflict_update(dto, target...)` 保留。
- **单成员列名与成员指针列引用**：新增 `db::sql::col_name<&T::member>()`（声明在 `sql/reflect.hpp`），返回该成员的数据库列名（`std::string_view`）；`db::sql::col<&T::member>([qualifier])` 作为 `sql::col(identifier_parts)` 的成员指针重载返回列引用 `sql::expr`（`qualifier` 作为可选前导限定段）。二者解析顺序与整行映射一致（`httplib::dto::db` 作用域别名 > 通用别名 > 成员名），成员所在类型须先用 `HTTPLIB_DTO` 登记；`col<&T::m>()` 可直接用于 `column` / `group_by` / `order_by` / `where` / `having` 等表达式入口，需要 `identifier_parts` 的入口（如 `set` / `where_eq` / `where_in`）可传 `col_name<&T::m>()`（隐式转成列标识符），无需为各 builder 增加专用成员指针重载；通用成员指针 → 字段名查找 `field_name_of_member` 收进 `httplib/dto/alias.hpp` 供各适配器共用。
- **反射更新（`update_builder::set(dto, mode)`）**：已用 `HTTPLIB_DTO` 登记并描述成员的结构体可直接传给 `set(dto, mode)`，按成员生成 `{col} = :param` 赋值（列名取 `HTTPLIB_DTO_ALIAS` 别名，否则成员名），与 insert 的 `values(rows)` 共用同一份登记与 ODR 保护；`mode` 必须显式传入 `db::sql::dto_null_mode`：`compare` 将 `std::optional` 空值落 NULL（整行写回），`skip` 跳过为 `nullopt` 的 optional 成员（PATCH 式只写有值列），非 optional 成员在两种模式下始终参与；跳过 `skip_update` 后没有可赋值成员（或 `skip` 下剩余 optional 全为 `nullopt`）时抛 `std::invalid_argument`；**移除 `set(dto, cols...)` 三个列白名单重载**，部分列更新改用类型侧的 `HTTPLIB_DTO_COLUMN(..., httplib::db::skip_update)` 声明、`set(dto, db::sql::dto_null_mode::skip)` 或手写 `set("col", v)` / `set(sql::assign(...))`，避免同一份列集合散落在调用点。
- **DTO 反射补齐键列清单 / DO NOTHING / 单条 VALUES / JOIN 表名 / 赋值推导**：`sql::dto_key_columns<T>()` 公开由 `HTTPLIB_DTO_KEY` 推导的键列清单，`insert_builder::on_conflict_do_nothing(dto)` 复用该元数据作冲突目标；`sql::make_values` / `sql::values_clause` 的 DTO 形式同时接受单条 DTO 与 DTO 行集合；`select_builder::join<T>` / `join_using<T>` 与 `delete_builder::using_<T>` 补上按 `HTTPLIB_DTO_TABLE` 表名的对称入口；新增 `sql::dto_assign(dto, mode)` 返回 `std::vector<sql::expr>` 供 `update_builder::set` / `on_conflict_set` / 自定义赋值片段复用，`on_conflict_set` 相应增加 `std::span<sql::expr const>` 重载。
- **`sql::cte` 声明移入 `statement.hpp`**：与 `cte_parts` 同头声明（实现从 `lib/db/sql/dsl.cpp` 移至 `lib/db/sql/statement.cpp`），`dsl.hpp` 只管片段拼装工具；`dsl.hpp` 仍包含 `statement.hpp`，既有包含方式不受影响。
- **行记录直接映射到结构体（`row::to<T>()` / `db::into`）**：用 `BOOST_DESCRIBE_STRUCT` /
  `BOOST_DESCRIBE_CLASS` 描述公有数据成员后，成员名默认即列名，无需手写 `db::map_columns(...)` 映射。
  `row::to<T>()` 读单行；`db::into(std::vector<T>&)` 读全部行；`db::into(std::optional<T>&)` /
  `db::into(T&)` 读第一行；`db::into(std::array<T, N>&)` / `db::into(T (&)[N])` 读入固定长度数组
  （读 `min(行数, N)` 行，行数超过 N 抛新增的 `error::too_many_rows`，不静默截断）。
  继承来的公有成员（基类需 `BOOST_DESCRIBE` 并在派生里列出）也纳入映射。成员类型必须是 `get` 支持的
  标量 / 文本 / 时间 / `boost::json::value`；JSON 列如何解释（例如转成另一个结构体）由调用方用
  Boost.JSON 自行处理，数据库层不做特殊解析。
  NULL 语义：`optional` 成员 → `nullopt`，普通成员 → 保留默认值；成员无对应列报
  `error::column_not_found`。批量读取在 resolve 阶段一次性解析列号，逐行按列号取值。
  列名与成员名不一致时仍可用 `row::to<T>(db::map_columns(...))` /
  `db::into(vector<T>&, db::map_columns(...))` 显式覆盖。
- **成员指针映射独立成 `db/value/mapping.hpp` 并更名**：映射项类型 `db::member_column`
  更名 `db::column_mapping`，构造入口 `db::column` / `db::columns` 更名 `db::map_column` /
  `db::map_columns`，避免与 `row::column(name)`（取行内列下标）和 SQL 构造器的
  `.columns(...)`（SELECT 列清单）撞名。新头不依赖 `BOOST_DESCRIBE` 与登记，`row.hpp`
  继续传递包含它；映射语义与用法不变。
- **`HTTPLIB_DTO_ALIAS` 给成员绑定字段名（数据库列名 / JSON 字段名 / query key 共用）**：`HTTPLIB_DTO_ALIAS(user, id, "user_id")`
  展开为一个 `constexpr` 的 `httplib_dto_alias(...)` 重载（ADL + 成员指针绑定），之后
  `row::to<T>()` / `db::into(...)` 自动按别名取列，免去每个调用点重复写 `db::map_columns(...)`；
  同一个名字也是 `httplib::json::value_from` / `value_to` 用的 JSON 字段名（不写作用域时三个场景
  共用一个名字，也可按作用域分别绑定，见下）。
  宏与 `HTTPLIB_DTO` 一样写在类型所在命名空间、紧跟类型定义；写错作用域时宏里的 `static_assert`
  直接报错，不会静默回退成员名。名字须为字符串字面量；未绑定的成员仍用成员名，显式
  `db::map_columns(...)` 优先于别名。基类别名自动作用于派生类型（别名以「声明该成员的类 + 成员指针」为键）。
  别名与同层其它成员名/别名重名（两个成员会解析到同一列/同一键）时编译期报错，诊断里带出冲突成员。
- **一个成员可按作用域分别绑定字段名（`httplib::dto::db` / `httplib::dto::json` / `httplib::dto::query`）**：
  `HTTPLIB_DTO_ALIAS(TYPE, MEMBER, NAME[, SCOPE])` 新增可选第四个参数，只覆盖该作用域，于是
  数据库列名、JSON 字段名与 query key 可以各叫各的；不写作用域仍是通用别名
  （`httplib::dto::alias_scope::all`），旧的三参写法与行为都不变。取名顺序固定为
  「该作用域的别名 > 通用别名 > 成员名」，三个适配器各自只看自己的作用域（数据库侧看不到
  JSON / query 的别名）。重名检查也按作用域分开（`httplib::dto::names_unique_v<T, Scope>`），
  只在某个作用域撞名的别名不影响其它场景。别名键扩展为「声明该成员的类 + 成员指针 + 作用域」，
  基类别名照旧作用于派生类型，派生类型可补一个基类没绑过的作用域别名。
- **DTO 转换原语集中到 `include/httplib/db/conversion.hpp`**：`row::to`、`db::into`、
  `dto_columns` / `make_values` 与各 builder 的 DTO 形态（`values(dto)` / `set(dto, mode)` /
  `where_eq` / upsert / `columns<T>` / `returning<T>`）不再各写一遍 `describe_members` 展开
  与列名解析，统一走该头的四个原语：`db::dto_row` 概念、`detail::require_dto`（登记检查 +
  数据库侧重名检查，诊断文案只此一份）、`detail::member_name`（全项目唯一取
  `httplib::dto::alias_scope::db` 的地方）与 `detail::for_each_member`（`fn(Md, name)`）。行为与公共 API
  不变；内部概念 `sql::dto_row` 随之更名为 `db::dto_row`，供 `value/` 与 `sql/` 两层共用。
- **`sql::dto_eq` 从 `sql/builder/reflect.hpp` 移到 `sql/reflect.hpp`**：它是自由函数而不是
  组装器声明，`builder/` 现在与 `AGENTS.md` 的定位一致——只放五类 builder。包含路径改为
  `httplib/db/sql/reflect.hpp`；四个用 `where_eq` 的 builder 头与 `db.hpp` 已同步。
  `builder.hpp` 不再转出 `dto_eq`（只聚合 builder），直接用它时包含 `sql/reflect.hpp`。
- **整行映射要求类型先登记（`HTTPLIB_DTO`）**：`HTTPLIB_DTO(user, (), (id, name))` 同时展开
  `BOOST_DESCRIBE_STRUCT` 与登记（ADL 找到的 `httplib_dto_register` 重载，数据库与 JSON 共用），
  也可用 `HTTPLIB_DTO_REGISTER(user)` 只为已描述过的类型登记。`row::to<T>()`（无显式列映射）与
  `db::into(...)` 的整行重载要求 T 已登记，否则编译期 `static_assert`，不再静默回退成员名。
  登记必须写在类型所在命名空间，且与字段别名一起放在对所用 TU 都可见的头文件里，从而把
  「别名只在部分 TU 可见」的 ODR 事故变成编译错误；`HTTPLIB_DTO_ALIAS` 会检查该类型是否已登记。
  显式 `db::map_columns(...)` 不按成员名推导，无需登记。
- **语句组装器 `select_builder` / `insert_builder` / `update_builder` / `delete_builder`**
  （`include/httplib/db/sql/builder.hpp`）：分别由 `db::sql::select()` /
  `insert_into()` / `update()` / `delete_from()` 构造，`build()` 返回 `db::statement`，
  直接交给 `session::query` / `stmt`。SELECT 支持列（含表达式与别名）、FROM 别名、
  JOIN / JOIN USING、动态 WHERE / HAVING（`where` / `where_if` / `having` / `having_if`，
  其中 `*_if` 另有 lambda 工厂重载，条件为假时不求值，可安全解引用 `optional`）、
  GROUP BY、ORDER BY，以及分页。表 / 列 / 别名都走 `{name}` 占位按后端方言引用，
  值走 `:name`。UPDATE / DELETE 复用 `where_if`，INSERT 接 `values_clause` 或结构化
  `values(rows, columns...)`，可用 `on_conflict_update` / `on_conflict_do_nothing`
  生成 upsert，支持 `returning(...)`，也支持 `tail` 追加原始尾部。SELECT 另有
  `where_exists` / `where_not_exists` / `where_in` / `where_not_in` 子查询条件，
  以及 `for_update` / `for_share` 行锁。派生表用 `from(statement, alias)` /
  `join(type, statement, alias, on)`；四个 builder 都支持 `with` / `with_recursive`
  （CTE），INSERT 另有 `columns(...)` + `from_select(statement)` 生成 `INSERT ... SELECT`。
- **已知约束：一条 statement / cte / fragment 实例在一次编译中只能出现一次**。占位符按
  「进程内唯一名」登记，同一次编译内把同一实例嵌入两次（如两条 CTE 指向同一 statement、
  同一子查询既作派生表又作 `EXISTS`）会在执行时抛 `duplicate_identifier`；跨不同
  `sess.query()` 复用不受影响。需要同一查询内多处使用同一段子查询时，请分别 `build()`
  出多份（拷贝 statement 不换名，仍会撞）。
- **结构化 statement + 方言 writer**：`build()` 返回的 `db::statement` 保留 select/insert/update/
  delete 的**结构化子句**（列 / FROM / WHERE / 分页 / upsert 列 / 结构化 VALUES / RETURNING /
  行锁 / 子查询……）并带 `statement_kind` 判别，而不是拼好的 SQL。`session::query(statement)` /
  `session::stmt(statement)` 在执行前，用会话后端私有的 `dialect::compile` 把子句渲染成该后端的语法：
  MySQL / SQLite 用 `LIMIT ? OFFSET ?`、ODBC（SQL Server）用 `OFFSET ? ROWS FETCH NEXT ? ROWS ONLY`
  （要求 ORDER BY）；upsert 分别为 `ON DUPLICATE KEY UPDATE` / `ON CONFLICT (target) DO UPDATE`；
  `DO NOTHING` 为 `ON CONFLICT ... DO NOTHING`（MySQL 用 `INSERT IGNORE` 模拟）；RETURNING 默认
  渲染 `RETURNING`，MySQL 抛错、SQL Server 渲染 `OUTPUT inserted/deleted.{col}`；行锁默认
  `FOR UPDATE` / `FOR SHARE`，SQLite 抛错、SQL Server 渲染 FROM/JOIN 表提示
  （`FOR UPDATE` -> `WITH (UPDLOCK, ROWLOCK)`，`FOR SHARE` -> `WITH (HOLDLOCK, ROWLOCK)`，
  `FOR UPDATE + SKIP LOCKED` -> 追加 `READPAST`；`NOWAIT` 与 `FOR SHARE + SKIP LOCKED`
  在 SQL Server 无合法对应，抛错）。upsert 意图是
  `upsert_parts { target, update, updates, action }`：冲突键可选，
  MySQL 忽略、SQLite/MERGE 使用；`update` 只是列清单便捷写法，`build()` 会把它规范成
  `assign(col, incoming(col))` 放进 `updates`，方言只渲染这一份赋值表达式 —— 与 UPDATE 的 SET
  共用同一套 `expr` 赋值模型，因此可以写 `assign(n, add(incoming(n), val(1)))` 做计数累加
  （`incoming` 由方言渲染成 `excluded.{col}` / `new.{col}` / SQL Server MERGE 的 `source.{col}`）。
  方言钩子直接接收该结构体。SQL Server 把「结构化 INSERT + 显式冲突键」整句改写成
  `MERGE INTO ... USING (VALUES ...) AS source ...`（原始 VALUES 片段或缺显式冲突键抛
  `std::invalid_argument`）；别名 / 多表 UPDATE / DELETE 也支持，
  分别渲染为 `UPDATE x ... FROM t AS x, ...` 与 `DELETE x FROM t AS x, ...`。结构化 VALUES
  让方言可以重排 VALUES（MERGE 的 `USING (VALUES ...)` 已具备输入），
  builder 也会校验 upsert 更新列确实属于插入列。派生表 / CTE / `INSERT ... SELECT` 的嵌套查询
  同样以 `std::shared_ptr<statement const>` 持有，由同一方言递归 `compile`，因此方言的引用规则
  对嵌套语句一致生效；`select_parts::from` / `joins` 改为结构化的 `table_source` / `join_parts`，
  `insert_parts::columns` 成为结构化 VALUES 与 `INSERT ... SELECT` 共用的一份列清单。
  `compile` 是单一虚入口，默认实现按标准 SQL 组装，
  方言可整体覆写以整句重写（如 MERGE），而不仅是尾部追加。方言策略只存在于 `lib/`，公共头没有
  `dialect` 概念、没有方言枚举，也不再有 `build(dialect)` / `session::sql_dialect()` /
  `dialect_mismatch`。新增后端只需在 `lib/` 内实现一个 `dialect` 子类，零公共接口改动。
- **UPDATE / DELETE 与 SELECT 对齐**：`update_builder` / `delete_builder` 新增
  `where_exists` / `where_not_exists` / `where_in` / `where_not_in` 与 `order_by` / `limit` / `offset`，
  子查询同样由方言递归编译。排序 / 限制属方言能力：新增 `dialect::update_delete_tail` 钩子，
  标准 SQL 默认抛错，MySQL 单表 DML 覆写为 `ORDER BY ... LIMIT ?`（不支持 OFFSET）。
- **构造期校验**：`insert_builder` 同时给 VALUES 与 SELECT 来源时抛 `std::invalid_argument`
  （不再静默选 VALUES）；`limit` / `offset` 负数在调用时即抛错。
- **builder 可直接当 statement 用**：五个 builder 新增隐式 `operator statement()`（等价于
  `build()`），`sess.query(builder)` / `sess.stmt(builder)` / `sess.render(builder)` 以及
  `from(builder, alias)`、`from_select(builder)` 都不必再写 `.build()`；`build()` 仍是唯一的
  显式入口与实现。
- **写入路径去掉 `val` / `identifier_parts` 噪音**：`assign("n", 1)` 与
  `update("t").set("n", 1)` 直接收值（内部自动包 `val`，右侧是 `expr` 时仍走原重载）；
  `values` / `values_clause` 的列名接受字符串（`values(rows, "id", "name")`）；
  SELECT 新增 `columns("a", "b")` 批量列与 `db::sql::star()`（`.column(star())` 渲染
  `SELECT *`）。收 `identifier_parts` 的参数本来就接受点分字符串（`from("t")`、
  `eq(7, "id")`），这次一并补进示例。
- **共享子句与 builder 分层**：select / update / delete 里逐字重复的 WHERE 与排序分页收敛成
  `where_parts { conditions, subqueries }` 与 `tail_parts { order, limit, offset }`，由各自的
  `*_parts` 直接持有；五个 builder 也只保存自己的 parts 结构，`build()` 直接交给 `statement`，
  不再另存一份字段。追加规则（条件 / 子查询 / 排序 / 分页 / RETURNING / CTE）集中在内部头
  `lib/db/sql/builder/common.hpp`，各 builder 只做「转发 + 返回 `*this`」：加一个共享
  子句时只改 parts 结构与这里的一处实现，不必在三处各写一遍。实现按类放在 `lib/db/sql/builder/`
  下（`select.cpp` / `insert.cpp` / `update.cpp` / `delete.cpp` / `compound.cpp`，共用规则在
  `common.hpp`）。`insert_parts::tail`（手写尾片段）更名为 `raw_tail`，避免与
  `tail_parts` 混淆；渲染侧相应新增 `render_where_clause` / `render_order_clause`，
  `dialect::update_delete_tail` 改为整取 `tail_parts`。
- **结构化表达式 `db::sql::expr`**（`include/httplib/db/sql/expr.hpp` / `expr_node.hpp`）：表达式只保存
  **结构**（列 / 值 / 函数 / 二元与一元运算 / CAST / CASE / 标量子查询 / 预渲染片段），执行时由会话
  后端的方言递归渲染 —— 标识符与值占位名在渲染期才生成，标量子查询也由同一方言 `compile`。
  构造入口有 `col` / `val` / `raw` / `wrap` / `func`、聚合 `count` / `sum` / `avg` / `min` / `max`、
  `coalesce` / `ifnull` / `cast` / `now` / `concat`、算术 `add` / `sub` / `mul` / `div` / `mod`、
  `neg` / `not_`、`case_when`、比较 `cmp` 与便捷写法 `eq` / `ne` / `lt` / `le` / `gt` / `ge`
  （每种都可用两个表达式，或用「值 + 列」形式 `gt(5, {"age"})` 生成 `{age} > :v`）、
  集合成员 `in_` / `not_in`、`between` / `not_between`、
  空值判定 `is_null` / `is_not_null`、`like` / `not_like`、SET 赋值 `assign` 与标量子查询 `subquery`。
  表达式可用在 SELECT 列 / GROUP BY / ORDER BY / HAVING / WHERE / JOIN ON，以及 UPDATE 的 SET
  与 WHERE。方言可用 `dialect::render_function` 改写函数拼写（SQLite 已把 `CONCAT(a, b)`
  渲染成 `(a || b)`）。`expr::to_fragment()` 仅供调试，按标准（ANSI）方言渲染，根节点不额外加括号。
- **跨方言时间加减 `db::sql::date_add(base, n, unit)`**：
  语义固定为「时间 + n 个单位」（`unit` 取 `second` / `minute` / `hour` / `day`），
  由方言 `dialect::render_date_add` 渲染成各自写法 —— MySQL `DATE_ADD(base, INTERVAL n MINUTE)`、
  SQLite `datetime(base, n || ' minutes')`、SQL Server `DATEADD(minute, n, base)`，
  ANSI 默认 `(base + n * INTERVAL '1' UNIT)`。`n` 始终是绑定参数（不内联），单位由固定枚举映射成
  关键字，无注入面。默认 ANSI 实现保证 `expr::to_fragment()` 也能渲染出合法文本。
  减时间就传负数（各后端都接受负区间，不额外生成 `DATE_SUB`），不另设 `sub_*`。
  便捷入口 `add_seconds` / `add_minutes` / `add_hours` / `add_days` 只是固定单位。
- **SELECT 允许不带 FROM**：`select().column(...).build()` 不再强制 FROM，渲染成标准写法
  `SELECT <cols>`（`WHERE` / `ORDER BY` / `LIMIT` 等照常可用），因此可直接作
  `insert_into(t).from_select(...)` 的行源，列值支持表达式（如 `now()`）。JOIN 与 `FOR UPDATE`
  之类的行锁仍要求有 FROM，缺表时提前抛 `invalid_argument`，避免渲染出非法 SQL。

- **列表形构造入口支持可变参数**：`func` / `coalesce` / `concat` / `and_` / `or_` / `in_` /
  `not_in` 新增可变参数模板重载，参数直接列出即可，不必手写
  `std::initializer_list<expr>`（`func("LOWER", col({"name"}))`、`and_(a, b, c)`、
  `in_(value, a, b)`）。原 `initializer_list` / `span` 重载保留：无参函数仍写
  `func("NOW", {})`，运行时序列仍可直接传 `vector` / `span`。
- **条件只有一个模型（`expr`）**：`eq` / `cmp` / `in_` / `not_in` / `between` / `is_null` /
  `like` / `and_` / `or_` / `&&` / `||` 全部收、返回 `db::sql::expr`，直接交给
  `where(expr)` / `having(expr)` / `where_if(bool, expr)` / `update::set(expr)`；不再有返回
  `fragment` 的条件入口（原 `dsl.hpp` 的 `eq` / `cmp` / `in_clause` / `is_null` / `like` 已移除，
  `in_clause` 由 `in_(values, parts)` 取代）。`and_` / `or_` 组合表达式：空条件跳过、单项原样返回、
  多项渲染成 `(a AND b ...)`；因为占位名在渲染期生成，同一表达式重复出现是安全的。
  `fragment` 退回它本来的角色 —— 手写 SQL 的值类型：`where(fragment)`、`_sql` 字面量、
  `values_clause`、`returning` 仍然可用，`wrap(fragment)` 可把一段手写 SQL 放进表达式。
- **字面量 LIKE 走 `like_mode`**：`like` / `not_like` 新增 `(value, target, like_mode)` 重载，
  `like_mode::contains` / `prefix` / `suffix` 分别表示 `%value%` / `value%` / `%value` ——
  `like("50% off", {"title"}, like_mode::contains)` 生成
  `{title} LIKE '%50~% off%' ESCAPE '~'`。值里的 `%` / `_` / 转义符由 `escape_like` 转义，
  通配符由函数补，转义符固定为 `like_escape`、调用方不必传；列目标（`identifier_parts`）与
  expr 目标都有重载。需要自定义转义符或原样 pattern 时仍走
  `like(pattern, target, escape)`（可配合 `escape_like`），两层模型与主流 ORM 一致。
- **子句内条件不再套冗余括号**：WHERE / HAVING / UPDATE SET 里的条件按子句整体渲染
  （`WHERE "id" = ?`、`HAVING COUNT(*) > ?`），组合由 `and_` / `or_` 自己加括号。
- **`dsl.hpp` 收窄为片段拼装**：只保留 `unique_ident` / `unique_param`、`order_by` / `order_clause`、
  `values_clause` 与 CTE 构造（`unique_bind_name` 降为 `dsl.cpp` 的内部实现）；条件、比较运算符
  （`cmp_op`）与 LIKE 转义（`like_escape` / `escape_like`）统一在 `expr.hpp`，`expr.hpp` 因此
  不再依赖 `dsl.hpp`。
- **集合运算**：新增 `statement_kind::compound` 与 `compound_builder`（`db::sql::compound(first)`），
  提供 `union_` / `union_all` / `intersect` / `intersect_all` / `except_` / `except_all`，整体可带
  `order_by` / `limit` / `offset` 与 CTE；嵌套集合运算在渲染时加括号，普通 SELECT 不加。
  INTERSECT / EXCEPT 的可用性取决于数据库（MySQL 仅支持 UNION）。
- **多表 DML**：`update_builder::from(...)` 与 `delete_builder::using_(...)`（普通表或派生表 + 别名）。
  标准形态是 `UPDATE t SET ... FROM ...` / `DELETE FROM t USING ...`；MySQL 的 UPDATE 把来源渲染成
  目标后的逗号列表且不支持排序/限制，多表 DELETE 在 MySQL / SQLite / SQL Server 上编译时报错
  （各自语法不同，暂不支持）。
- **DML 目标表统一为 `table_source`**：`insert_parts` / `update_parts` / `delete_parts` 的 `table` 由
  `fragment` 改为与 FROM / JOIN / USING 相同的 `table_source`，“表引用”只剩一种表示；方言用
  `render_source` 渲染，别名 / 派生表 / 引用规则自动一致。`update(table, alias)` /
  `delete_from(table, alias)` 因此可直接生成 `UPDATE t AS x ...` / `DELETE FROM t AS x ...`。
  别名是否合法取决于后端：MySQL / SQLite 的 UPDATE 支持，SQL Server 的 UPDATE 与三者的
  DELETE 需要 `... FROM t AS x` 形态，编译时报错；标准（ANSI / PostgreSQL）形态照常渲染。
- **`IN` / `BETWEEN` 条件**：`in_` / `not_in` / `between` / `not_between` 收 `expr`（成员可以是
  列 / 函数 / 子表达式），空 `IN` 列表退化成恒假 `1 = 0`（`NOT IN` 为恒真）；
  `in_(values, parts)` / `not_in(values, parts)` 是「值集合 + 列」的便捷写法，每个值单独绑定。
- **`session::render(statement)`**：按会话后端方言把 statement 渲染成最终 SQL 文本（标识符已引用、
  值占位符已重写成后端的 `?` 形式），只渲染不执行，便于日志 / `EXPLAIN` / 断言。
- **`and_` / `or_` 支持运行期序列**：除 `initializer_list<expr>` 外还有 `std::span<expr const>`
  重载，可直接传 `std::vector<db::sql::expr>`，便于按运行时条件拼 WHERE。
- **`{name}` 标识符占位**：新增 MyBatis 风格的标识符占位符，与值占位符 `:name` 词法隔离。
  通过 `bind_ident(parts)` / `bind_ident(name, parts)`（`fragment`、`session::query` 变参、
  `prepared_statement`）登记表名/列名，渲染时由后端按方言引用后内联，不进入参数。
  `prepared_statement` 支持「片段预置 → 默认 → 本次」三层，`reset()` 只清默认层、保留片段预置。
- **条件构造与组合运算符**：`eq` / `cmp` / `like` / `is_null` / `in_` / `and_` / `or_` 收在
  `db::sql`，全部返回 `expr`；`&&` / `||` 是 `expr` 的重载运算符（不短路，等价于 `and_` / `or_`），
  靠 ADL 解析，调用方无需 `using namespace`。`cmp` 通过 `db::sql::cmp_op` 枚举选择比较运算符，
  不接受自由字符串；标识符段在渲染期校验，非法段在执行 / 渲染时抛 `invalid_identifier`。
  `values_clause` 接受 `std::tuple` 行集合与每列一个 `identifier_parts`，
  空集合返回空片段，调用方按后端参数上限分批。
- **`db::sql` 子命名空间**：片段拼装工具（`order_clause` / `order_keys` / `order_by` /
  `values_clause` / `make_values` / `render_values` / `unique_ident` /
  `unique_param` / `bind_token`）与 `join`
  从 `db::` 迁到 `db::sql`，条件、比较运算符与 LIKE 转义（`eq` / `cmp` / `cmp_op` /
  `like` / `escape_like` / `in_` / `and_` 等）同在该命名空间但从 `expr.hpp` 引入，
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

### JSON

- **新增独立 JSON 模块 `httplib::json`（`#include <httplib/json.hpp>`）**：类型用共用的
  `HTTPLIB_DTO(user, (), (id, name))` 描述并登记（`BOOST_DESCRIBE_STRUCT` + ADL 找到的
  `httplib_dto_register` 重载，数据库整行映射共用同一份登记），`HTTPLIB_DTO_REGISTER(user)`
  只为已描述过的类型登记；`HTTPLIB_DTO_ALIAS(user, id, "user_id")`
  展开为一个 `constexpr` 的 `httplib_dto_alias(...)` 重载（ADL + 成员指针绑定；不写作用域时
  数据库列名、JSON 字段名、query key 共用同一个名字），配合
  `httplib::json::value_from(obj)` / `value_to<T>(value)`（内部仍走 Boost.JSON 的
  `value_from` / `value_to`，函数名词序与之一致）在读写 JSON 时使用别名。
  无别名的成员回退成员名；描述 + 登记宏与别名宏都写在类型所在命名空间，别名写错作用域由
  `static_assert` 拦下。基类别名自动作用于派生类型（别名以「声明该成员的类 + 成员指针」为键）。
  该模块不依赖数据库，`HTTPLIB_DTO_ALIAS` 决定数据库列名与 JSON 字段名（不写作用域时共用一个
  名字，也可用 `httplib::dto::json` 单独改名）；直接调用
  `boost::json` 的转换仍按成员名。
  `value_from` / `value_to` 要求映射中每个（含嵌套的）described 类型都已登记，否则编译期
  `static_assert`，把「别名只在部分 TU 可见」的 ODR 事故变成编译错误；`HTTPLIB_DTO_ALIAS`
  会检查该类型是否已登记。整棵类型树都没有别名时两个适配器直接透传（不复制、不遍历），
  但登记检查不会因此跳过。
  别名**递归生效**：嵌套的 described 结构体、`std::optional`、序列容器（`is_sequence_like`）、
  字符串键 map（`is_map_like`）、tuple-like（pair / tuple）里的成员同样改写（可任意嵌套组合；
  `optional` 为 `null` 时停止向内递归；map 的键是数据不改写）；`std::variant` 与自定义
  `tag_invoke` 转换不下探。类型分派、可映射性判断与「是否含别名」判定共用一处 `shape` 分类。
  顶层 T 也可以是内层为 described 类型的 optional / 容器 / map / tuple（如 `value_from(users)`）；
  别名与同层其它成员名/别名重名时编译期报错，诊断里带出冲突成员
  （如 `dto_alias_conflicts_with_another_field<&user::id>`），不会静默覆盖数据；
  `value_to` 同时接受别名与成员名且别名优先。
  另提供 `value_to<T>(boost::json::value&&)` 重载：value 归调用方所有时就地改写，省掉
  别名还原所需的整棵树深拷贝（1 MB 级含别名的 payload 实测额外开销从约 3.8 倍降到约 1.7 倍）。

### 查询参数

- **`query::params::try_all<T>(key)`**：`all<T>(key)` 的不抛版本（与 `try_at` 对称），返回
  `result<std::vector<T>>`；缺 key 仍是空列表而非错误，任一值无法转换时携带 `invalid_value`。
  `all<T>` 内联为 `value_or_throw(try_all<T>(key))`，两条路径只剩一份转换逻辑。
- **新增查询参数 ↔ 结构体适配器 `httplib::query`**（一次拿全用 `#include <httplib/query.hpp>`，
  也可以只包含 `httplib/query/conversion.hpp`）：
  `query::from<T>(params)` / `query::try_from<T>(params)` 按成员名（或 `HTTPLIB_DTO_ALIAS` 别名）
  把 `httplib::query::params` 整行读成结构体，`query::to(obj)` 反向写出。URL 查询串与
  `application/x-www-form-urlencoded` 表单体是同一种类型，同一套映射对两者都适用。
  与数据库整行映射、JSON 适配器共用同一份描述、登记与别名（不写作用域时别名同时决定列名、
  JSON 字段名与 query key，写 `httplib::dto::query` 则只改 query key）。
  - 缺 key 不是错误：`std::optional` 成员 → `nullopt`，其它成员保留结构体默认值；多出来的 key
    忽略；同名多值由 `std::vector<T>` 成员收下并保持顺序，标量成员取第一个。
  - 值无法转换时 `try_from` 返回、`from` 抛出 `httplib::error::invalid_value`
    （`boost::system::system_error`，与 `params::at` 一致）。
  - 成员形状只支持标量（整数 / 浮点 / `bool` / `std::string`）、`std::optional<标量>`、
    `std::vector<标量>`，其余编译期 `static_assert`：嵌套 described 结构体（query 是扁平
    键值表）与 `std::string_view`（会指向 `params` 内部存储）都不支持。
  - 类型必须先用 `HTTPLIB_DTO` 描述并登记，漏写是编译期 `static_assert`（同一条 ODR 保护，
    防止别名只在部分 TU 可见）。
  - 反向写入：`optional` 为空与 `vector` 为空时不写键，`bool` 写 `true` / `false`，整数与浮点
    交给 `std::to_string`；不做百分号编码（由 `params::encoded()` 负责）。
  - 头文件布局与 `db` / `dto` / `jwt` 同构（门面 + 同名子目录，类型在同名命名空间里）：
    `httplib/query.hpp` 是门面，`query/params.hpp` 是容器（不拉进 Boost.Describe），
    `query/conversion.hpp` 是 DTO 适配（会带上容器）。容器类型由 `httplib::query_params`
    移入 `httplib::query::params`（与 `client::http_client` / `server::http_server` 一致），
    遍历接口 `params()` 随类名一起改名为 `entries()`；实现移到 `lib/query/params.cpp`，
    原 `httplib/query_params.hpp` 与根命名空间里的 `query_params` 都不再存在。
    `request::query_params()` 这个访问器名字保留（它说的是「请求里的查询参数」，用来和
    `as_form_urlencoded()` 区分）。
  - 「什么算 query 标量」收敛成 `httplib::query::scalar`（`scalar_or_view` 另有只读视图版），
    `params` 的取值接口与适配器共用这一个定义。

### 文档与仓库治理

- 中英 README 都从单文件（1439 / 1259 行）拆成入口 + 语言目录：根目录只保留两个入口，
  `docs/zh/` 与 `docs/en/` 各放同名主题文档——路由与响应、Body、WebSocket、中间件、
  反向代理、服务端配置、SSL/TLS、静态文件、客户端、数据库、JSON、查询参数、URL 工具。
  入口只保留特性、平台、依赖、快速开始与用法，并各带一张「文档」索引表。
- `THREAD_MODEL.md` → `docs/zh/thread-model.md`，`DESIGN_REVIEW.md` →
  `docs/zh/design-review.md`（存档）；两者目前只有中文，英文入口保留摘要并注明
  「Chinese only」。源码与测试注释、中英 README、`SECURITY.md`、`AGENTS.md` 里的引用
  同步更新。
- `.gitignore` 删掉 `AGENTS.md` 一行：该文件一直接在版本库里，忽略规则既无效又容易误导。
- `CHANGELOG.md` 底部第二个 `## [1.0.5]` 标题改为 `## 链接`，不再复用版本号。

### 公共头布局（include/httplib）

- 顶层从 16 个文件收敛到 14 个：只剩四个底座头（`export.hpp` / `forward.hpp` / `fs.hpp` / `error.hpp`）、
  生成头 `version.hpp.in`，以及 9 个模块门面 —— 新增 `server.hpp` / `client.hpp` / `url.hpp` / `util.hpp`，
  补齐原本缺失的 `db.hpp` / `dto.hpp` / `json.hpp` / `jwt.hpp` / `query.hpp`。至此每个模块都有同名门面。
- `config.hpp` 更名 `fs.hpp`：它只提供 `fs = std::filesystem`，原名既名不副实，又与 `db/config.hpp`
  （三后端配置）语义冲突。底座按「要什么取什么」拆开：`export.hpp`（只有 `HTTPLIB_API`）、
  `forward.hpp`（`net` / `ssl` / `tcp` 别名与前向声明，不含 `<filesystem>`）、`fs.hpp`（唯一会引入
  `<filesystem>` 的底座）。
- 需要 `HTTPLIB_API` 的公共头改为直接包含 `export.hpp`：101 个公共头中 59 个包含它，其中 29 个只包含
  它，不再为拿一个导出宏而连带 `<filesystem>`；`websocket_message.hpp` 与 `version.hpp.in` 的冗余包含直接删除。
- 服务端与客户端共用的线上词汇下沉到 `http/`：`enums.hpp`、`headers.hpp`、`form_data.hpp`、
  `websocket_message.hpp`；`body_type.hpp` 与 `body_error.hpp` 合并为 `http/body.hpp`（两者总是一起出现）。
- 子目录命名统一：`client/client_fwd.hpp` / `server/server_fwd.hpp` 更名 `client/fwd.hpp` /
  `server/fwd.hpp`（与 `db/fwd.hpp` 一致），`util/type_traits.h` 更名 `util/type_traits.hpp`（公共头不再有
  `.h`）；约定写进 include-layout 文档。
- 新增 `docs/zh/include-layout.md` 与 `docs/en/include-layout.md`，把「顶层放什么、新头该包含哪个底座头、
  一个模块值不值得加门面」写成可执行规则。**升级注意**：`httplib/config.hpp`、`httplib/enums.hpp`、
  `httplib/headers.hpp`、`httplib/body_type.hpp`、`httplib/body_error.hpp`、`httplib/form_data.hpp`、
  `httplib/websocket_message.hpp`、`httplib/client/client_fwd.hpp`、`httplib/server/server_fwd.hpp`、
  `httplib/util/type_traits.h` 这几条包含路径已不存在，按上表替换。

### 命名空间

- 统一规则：**命名空间由公开类型的归属模块决定，`lib/` 的目录名不产生命名空间；实现代码一律挂在
  `<该模块>::detail` 下。** 子命名空间只留给真正的子语言（`db::sql` / `db::literals`）。
- 7 处以「功能」为名的命名空间并入所属模块，全部是 `lib/` 内部实现（`server/router.inl` 的
  `helper` 是唯一随公共头下发的模板实现，但它同样只服务 `router`）：

  | 原命名空间 | 现命名空间 | 位置 |
  | --- | --- | --- |
  | `server::helper` | `server::detail` | `include/httplib/server/router.inl` |
  | `httplib::body` | `httplib::detail` | `lib/body/`（reader / writer / sink / source / codec / multipart） |
  | `httplib::html` | `httplib::detail` | `lib/http/` 与 `lib/html/`（cookie / 内容协商 / range / HTTP Date、目录列表） |
  | `httplib::enum_conv` | `httplib::detail` | `lib/enum_conv.hpp`（原内层 `::detail` 一并展平） |
  | `httplib::mime` | `httplib::util` | `lib/util/mime_types.hpp`（`mime::get_mime_type` → `util::get_mime_type`） |
  | `client::http_header_util` | `client::detail` | `lib/client/download/http_header_util.hpp` |
  | `client::redirect` | `client::detail` | `lib/client/redirect_util.hpp` |

- `httplib::compress` 保留自有命名空间：它是一整套自洽的压缩后端抽象，不属于任何公开模块的 detail。
- 根命名空间的内部实现在 `httplib` 内部一律写全 `httplib::detail::`：`client` / `server` 各有一个
  `detail`，短写会被解析到 `client::detail` / `server::detail`。
- 内部类型不再占用根命名空间：`lib/stream/` 的 `http_stream` / `ssl_stream` / `websocket_stream`
  没有公共头、只被 client 与 server 共用，改为 `httplib::detail`。根 `httplib::` 现在只剩公共词汇、
  `error`、DTO 宏，以及它们的实现（`enums.cpp` / `error.cpp` / `form_data.cpp` / `headers.cpp`）。

### 内部结构

- **移除 Boost.Beast 依赖**：HTTP 请求/响应分别由 llhttp 与私有 message/serializer 承担，
  连接层自写 `plain_stream` / `http_stream` / `ssl_stream` 与 TLS 探测；WebSocket 改为自写
  RFC 6455 实现（`lib/websocket/`，命名空间 `httplib::websocket`，协议工具在
  `httplib::websocket::detail`），错误码与 error_condition 复刻 Beast 语义。删除
  `lib/beast_alias.hpp`、`lib/stream/plain_stream_ws.hpp`，PCH 与 CMake 不再包含/查找
  Beast。WebSocket 暂不支持 permessage-deflate 扩展（不协商，`rsv1` 置位按协议错误拒绝）。
- **`lib/html/` 按语义拆开**：其余内容与 HTML 无关 —— `cookie.hpp`、`accept_content.*`、
  `http_ranges.*` 移到新增的 `lib/http/`（纯 HTTP 语义），`format_http_gmt_date` /
  `parse_http_gmt_date` 拆到 `lib/http/http_date.{hpp,cpp}`；`lib/html/` 只剩
  `format_dir_to_html` / `format_dir_to_json` / `file_last_write_time`。
- **`generate_boundary()` 移到 `lib/body/boundary.hpp`**：调用方是 multipart 的读写与 server 的
  multipart 响应，原先 `lib/body/` 与 `lib/server/` 反向依赖 `lib/html/`。
- **`mime_types.hpp` 的表改为 `inline std::unordered_map`**：原先是头文件里的 `static std::map`，
  486 条目被 8 个 TU 各建一份、静态初始化期插入 8×486 个节点；现在跨 TU 共用一份，查找也从
  O(log n) 次字符串比较变成均摊 O(1)。
- 平台时间包装（`localtime_r` / `gmtime_r` 的 Windows 分支）收进 `lib/util/time_compat.hpp`，
  不再在目录列表与 HTTP Date 两处各写一遍。
- 清理：去掉 `lib/client/download/http_header_util.hpp`、`lib/server/response.cpp` 的无用 include；
  删掉 `include/httplib/server/fwd.hpp` 里指向内部 TCP 会话的 `class session;`（公共头不再替
  内部类型做前向声明）。
- 文档：`AGENTS.md` 与 `docs/{zh,en}/include-layout.md` 补上 `lib/` 内部 `.h` / `.hpp` 的分工
  （`.h` = 声明 + 同名 `.cpp`，`.hpp` = header-only，含 3 个例外）；`AGENTS.md` 的 Examples
  列表补上 `examples/db_dto_demo`。

### 构建

- **新增预编译头（`HTTPLIB_ENABLED_PCH`，默认 ON）**：`cmake/httplib_pch.hpp` 只装
  Boost.Asio / Beast（含 SSL 头），测试另加 `cmake/httplib_pch_tests.hpp`（再叠加 Catch2）。
  单 TU 前端时间里约一半花在这些头的包含树上——`boost/beast/http.hpp` 一家就约 2s，而它经
  `lib/beast_alias.hpp` 进了 50 多个 TU。实测（8 核 Debug，全特性）：
  clean 全量构建 254s → 209s（-18%），`lib/client/client_impl.cpp` 单 TU 前端 10.33s → 7.18s
  （-31%），改一个 `.cpp` 重编约 11.7s → 9.1s。
- PCH 刻意**不**收 STL、`boost::json`、spdlog、fmt：它们只被部分 TU 用到，塞进来只会让
  每份 PCH 更大（Debug 下各 target 一份，约 370 MB）、读取更慢。也**不要**把 `lib/` 或
  `include/httplib/` 下会经常改动的头放进去——改了会触发全量重编。
- 关闭方式：`-DHTTPLIB_ENABLED_PCH=OFF`（例如需要逐 TU 验证头文件自包含时）。
- **`compressor_error.hpp` 只留错误码**：`map_*_error`（把 gzip/zlib/zstd/brotli 的异常收敛成
  `error_code`）只被 `compressor.cpp` 使用，定义随之搬进该 `.cpp`，头文件不再包含四套编解码头。
  这条包含链原本经 `body_writer.hpp` → `compressor.hpp` 进了十多个 TU，是 PCH 之后单 TU 前端
  时间的最大残余项。单 TU 前端实测：`lib/server/response.cpp` 8.01s → 2.57s、
  `lib/server/reverse_proxy_impl.cpp` 9.66s → 6.36s、`lib/server/websocket_conn_impl.cpp`
  13.98s → 11.37s、`lib/client/client_impl.cpp` 7.73s → 6.37s；8 个最重 TU 合计 62.8s → 48.7s
  （-22%）。副作用是改这个头现在只重编 `compressor.cpp` 一个 TU。
- **`session::http_task` 的读写原语改为非模板**：参数类型本就固定（header 用 `empty_body`、
  body 用 `buffer_body`、写用 `serializer<false, buffer_body>`），实现从 `session.hpp` 移到
  `session.cpp`，Beast 的 async read/write 操作链不必在每个调用方 TU 里各实例化一遍。
- **需要说明的是，这两项都不改变 clean 全量构建的墙钟时间**（209s → 210s，在噪声内）：
  81 个库 TU 已经能并行，构建受限于最长的单个 TU、11 份 PCH 的生成与链接这些固定成本，
  而不是总 CPU 量。收益体现在「改一个头之后的重编」上——`touch lib/compress/compressor.hpp`
  的重编 58s → 52s，`touch lib/body/body_writer.hpp` 50s → 46s。全量构建里真正的下一个大头
  已不在库：库目标只占 76s/207s，测试与示例（6 份带 Catch2 的 PCH + 50 个测试 TU + 11 次
  Debug 链接）占 131s。
- **`<boost/asio/ssl.hpp>` 只挂给库自身的 PCH**（`cmake/httplib_pch_ssl.hpp`，由
  `lib/CMakeLists.txt` 在 `HTTPLIB_ENABLED_SSL` 下追加）：它的 inline
  `ssl_category::message()` 引用 libcrypto 的 `ERR_lib_error_string` /
  `ERR_reason_error_string`，放进公共 PCH 会让每个挂 PCH 的 target 都产生一份对 OpenSSL
  的硬依赖。静态库下 CMake 把 PRIVATE 依赖以 `LINK_ONLY` 传播给消费者，所以没暴露；改用
  `HTTPLIB_SHARED_LIBRARY=ON` 后，4 个 example 立刻以这两个符号的 `LNK2019` 失败。
- **shared 构建下的测试只跑公共 API 黑盒用例**：`HTTPLIB_API` 只标注在
  `include/httplib/` 上，DLL 不导出 `lib/` 的内部类型（`detail::stream_decoder`、
  `compress::compressor_factory`、`db::dialect` 的实现、`server::upstream_group` 等）。
  `tests/CMakeLists.txt` 的 `add_httplib_test()` 在 `HTTPLIB_SHARED_LIBRARY=ON` 时
  自动剔除直接 include `lib/` 内部头的 17 个白盒文件（configure 阶段打印
  `skipping white-box <file>`），它们仍完整跑在静态配置里。shared 全量构建 219s、
  ctest 6/6（100.33s）。
- **补齐 `db::date` / `db::datetime` 运算符的导出**：
  `include/httplib/db/value/temporal.hpp` 里 `operator+(date, days)`、
  `operator-(date, days)`、`operator-(date, date)`、`operator-(datetime, datetime)`
  一直缺 `HTTPLIB_API`，静态库下看不见，shared 构建的 `mysql_test` 立刻以 `LNK2019`
  失败。公共头里声明却不标 `HTTPLIB_API` 的函数，在 DLL 模式下不可用。

### 已知问题

- **路由正则的 ReDoS 检查是启发式的。** 注册期会拦截嵌套量词（`(a+)+`）与被量词作用且含交替的
  分组（`(a|aa)+`），但不覆盖不带分组的连续无界量词（`a*a*a*b`）。这些情况由
  `regex_subject_max`（单路径段 1024 字符）限制最坏输入规模兜底，不保证线性时间匹配。
  彻底解决需改用 RE2 或自建 NFA 引擎。pattern 属于部署者代码而非外部输入，故此项为自伤风险
  而非可远程利用的漏洞。
- **按 IP 的限流无法约束跨 IP 的请求总量。** 任何按来源 IP 限流的方案都有这个固有上限；
  需要总量保护时应在服务端之前加一层网关。

## [1.0.5 基线]

首个正式发布版本 `v1.0.5` 的基线变更（相对仓库初始状态累积）；`CMakeLists.txt` 中的
`project(httplib VERSION 1.0.5)` 与发布标签 `v1.0.5` 对应。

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

- `docs/zh/thread-model.md`：完整 strand / mutex 拓扑与并发契约。
- `README.md`（中文）与 `README.en.md`（英文）互链。
- `SECURITY.md`：漏洞报告渠道与部署者责任清单。

### 已知不兼容变更

从早期版本迁移时需注意（此处记录以固定 `v1.0.5` 的当前 API）：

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

## 链接

- 许可证：[BSL-1.0](LICENSE)
