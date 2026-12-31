# AGENTS.md

## Build

```bash
mkdir build && cd build
cmake .. -DHTTPLIB_ENABLED_TESTS=ON
cmake --build .
```

- Build output goes to `bin/x64/[Debug|Release]/` on 64-bit, `bin/x86/` on 32-bit.
- Precompiled headers are ON by default (`-DHTTPLIB_ENABLED_PCH=OFF` to disable). The PCH
  (`cmake/httplib_pch.hpp`) holds only Boost.Asio, which is the single largest chunk of
  per-TU parse time; tests add Catch2 on top (`cmake/httplib_pch_tests.hpp`). Every target gets
  its own copy (~370 MB under Debug), so disk usage grows; turn it off when the PCH files
  dominate a small checkout. Never add `lib/` or `include/httplib/` headers to the PCH — editing
  them would force a full rebuild.
- **`<boost/asio/ssl.hpp>` is not in the shared PCH.** `cmake/httplib_pch_ssl.hpp` is attached to
  the library target only, from `lib/CMakeLists.txt`. Its inline `ssl_category::message()`
  references libcrypto's `ERR_lib_error_string` / `ERR_reason_error_string`, so a PCH that
  contains it makes *every* target using that PCH link OpenSSL. OpenSSL is a `PRIVATE` dependency
  of `httplib`, and `PRIVATE` link items do not propagate through a `SHARED` library — the
  examples then fail to link with `LNK2019`. A header belongs in the shared PCH only if every
  consumer links all of its transitive libraries.
- Add `-DHTTPLIB_ENABLED_SSL=ON` for HTTPS/WSS (requires OpenSSL).
- Add `-DHTTPLIB_ENABLED_COMPRESS=ON` for Brotli (requires Boost.Iostreams + unofficial-brotli).
- The DB core (`session`/pool/binding) is always built. Enable backends individually:
  `-DHTTPLIB_ENABLED_DATABASE_SQLITE=ON` (SQLite3), `-DHTTPLIB_ENABLED_DATABASE_MYSQL=ON`
  (Boost.MySQL 1.85+ / Boost.Charconv), `-DHTTPLIB_ENABLED_DATABASE_ODBC=ON` (unixODBC / `odbc32`).
  Disabled backends are not registered; `connect()` fails with `unknown_backend`.
- JWT is ON by default (`-DHTTPLIB_ENABLED_JWT=OFF` to disable); delegates to jwt-cpp + OpenSSL.
- Add `-DHTTPLIB_ENABLED_HTTP2=ON` for the HTTP/2 server frontend (requires nghttp2; TLS ALPN h2 needs SSL). `nghttp2` is a `PRIVATE` dependency; when OFF, `lib/server/http2/` files are excluded from the build. Server-side only (h2c prior-knowledge + TLS ALPN h2), no client HTTP/2.

## Test

```bash
ctest --test-dir build -C Debug   # add -L core|http|client|proxy|jwt|db|http2 to filter
```

Tests use Catch2 via `Catch2::Catch2WithMain` (auto-generated main). The server/client/proxy tests spin up a real server on `127.0.0.1:0` and hit it over TCP — no mocks. Tests are split into 6 executables/targets (`httplib_test_core`, `_http`, `_client`, `_proxy`, `_jwt`, `_db`) plus the feature-gated `httplib_test_http2` (label `http2`, only built when `HTTPLIB_ENABLED_HTTP2=ON`), each registered with a ctest label. New tests link the shared `httplib_test_support` INTERFACE target (carries `httplib`, `Catch2::Catch2WithMain`, OpenSSL, `/bigobj`, and the internal `${HTTPLIB_LIB_DIR}` include) via the `add_httplib_test(<target> <label> <sources...>)` helper, so no per-target boilerplate is needed.

### Feature-gated tests

All four feature combinations build and pass. Two mechanisms, pick per situation:

- **Whole target needs a feature** — gate the target in `tests/CMakeLists.txt` (see `httplib_test_jwt` on `HTTPLIB_ENABLED_SSL`). `jwt_test.cpp` is entirely SSL-dependent, so per-test guards there would be noise. `httplib_test_db` is always built: each backend suite is compiled only when its backend macro is on, with a visible `SKIP` case otherwise.
- **A single test case needs a feature** — put `SKIP_WITHOUT_COMPRESS()` / `SKIP_WITHOUT_SSL()` (from `tests/feature_flags.hpp`, re-exported by `tests/common.hpp`) as the first statement in the `TEST_CASE`. Use this over `#ifdef`/`#endif`: `SKIP` keeps the case registered so the run reports *"skipped: requires HTTPLIB_ENABLED_COMPRESS"*, whereas `#ifdef` makes it vanish and a vanished test is indistinguishable from a passing one.

### Shared-library builds test the public API only

`HTTPLIB_API` is declared on `include/httplib/` and nothing else, so `HTTPLIB_SHARED_LIBRARY=ON` exports the public API and only that. A test file that `#include`s a `lib/` internal header (`body/`, `compress/`, `db/`, `server/`, `client/`, `http/`, `stream/`, `util/`) calls symbols the DLL does not export and fails to link with `LNK2019`. `add_httplib_test()` detects those files and drops them under a shared build (it prints a `skipping white-box <file>` line at configure time); they still run in the static configuration. That is also why a **public** header declaring a function must carry `HTTPLIB_API` — a declaration without it links in a static build and fails only once someone builds a DLL.

### Shared output directory

Every build tree writes to the same `bin/x64/[Debug|Release]/`, so **only one configuration's binaries can exist at a time**. Building config B clobbers config A's exes. Consequences:

- Don't keep several build dirs expecting to ctest them independently — rebuild before each run.
- A failed link deletes the previous good exe, so a later `ctest` reports `***Not Run` (a missing binary), not a test failure. Rebuild that target before investigating.
- An ASan build is not interchangeable with a normal one: the instrumented `httplib.lib` overwrites the normal one and the next normal build fails with `LNK2038` on `annotate_string` / `annotate_vector`. Delete `bin/` when switching between sanitized and normal builds.
- With a vcpkg toolchain, pass `-DVCPKG_APPLOCAL_DEPS=ON`, otherwise `spdlog.dll` / `fmt.dll` / the shared Boost DLLs are not copied next to the exes and every test dies at startup with `0xC0000135` (DLL not found).


## Sanitizers

`-DHTTPLIB_SANITIZER=address|undefined|thread` instruments the build. `none` is the default.

```bash
cmake -B build-asan -S . -DCMAKE_PREFIX_PATH=<deps> \
      -DHTTPLIB_ENABLED_TESTS=ON -DHTTPLIB_SANITIZER=address
cmake --build build-asan --config Debug
```

- Forces `CMAKE_UNITY_BUILD OFF` (a unity TU merges unrelated TUs and hides reports).
- **MSVC**: `address` only, x64 only, and adds `/Zi /Od`. The ASan runtime DLL is not copied next to the binary — prepend the MSVC `bin/Hostx64/x64` dir holding `clang_rt.asan_dbg_dynamic-x86_64.dll` to `PATH` before running. MSVC has **no** UBSan and **no** TSan; use clang for those.
- **Clang/GCC**: `address`, `undefined`, or `thread`. TSan is mutually exclusive with ASan and must be requested on its own.
- **Catch2 caveat**: a prebuilt Catch2 (e.g. vcpkg's `Catch2d.lib`) is not ASan-instrumented, so instrumented test targets fail to link with `LNK2038` on Catch2's `annotate_string` / `annotate_vector`. The library itself and the examples link fine — to get a signal today, run the instrumented `demo` server against the instrumented `stress_test`.


## Architecture

- **Public API**: `include/httplib/` — classes with PIMPL, designed to hide Boost types from callers.
- **Include layout**: the top level holds only two kinds of files. *Base headers* — `export.hpp` (`HTTPLIB_API`), `forward.hpp` (`net`/`ssl`/`tcp` aliases + third-party forward declarations, pulls no heavyweight std header), `fs.hpp` (`fs` alias, the only base header that pulls `<filesystem>`), `error.hpp` (the generic `httplib::error` codes) — and *module facades* (`server.hpp`, `client.hpp`, `url.hpp`, `util.hpp`, `db.hpp`, `dto.hpp`, `json.hpp`, `jwt.hpp`, `query.hpp`), each forwarding to its same-named subdirectory. `version.hpp.in` is generated. Subdirectory headers are named after the capability, not the type; a forward-declaration header is always `fwd.hpp` (`db/` `client/` `server/`), a module's error codes live in `error.hpp`, and `.inl` is reserved for template implementations that must follow the class definition (`server/router.inl`). Every `include/httplib/<x>/` directory holds the module's real types; `http/` holds the vocabulary both sides share (`enums.hpp` method/status/field, `headers.hpp`, `body.hpp` = `body_type` + `body_error`, `form_data.hpp`, `websocket_message.hpp`). Rule of thumb for a public header: needs `HTTPLIB_API` → `export.hpp`; needs `net`/`ssl`/`tcp` → `forward.hpp`; needs `fs::` → `fs.hpp`. Never include `fs.hpp` just to get the export macro — that puts `<filesystem>` in every user's TU. Full table in `docs/zh/include-layout.md`.
- **Implementation**: `lib/` — `*_impl.h`/`*_impl.cpp` files. They include the public headers + Boost internals. Suffix rule inside `lib/`: `.h` is a class declaration defined in the same-named `.cpp`, `.hpp` is header-only (templates / `inline`) — with three known exceptions: `client/request_impl.h` and `client/response_impl.h` are implemented in `request.cpp` / `response.cpp`, and `server/websocket_conn_impl.hpp` has its own `.cpp`. Directory names there describe content only and do not by themselves create a namespace (see **Namespaces**); the self-contained wire-protocol subsystems `lib/http/` (`httplib::http`), `lib/websocket/` (`httplib::websocket`), `lib/compress/` (`httplib::compress`) and `lib/db/` (`httplib::db`) own their own namespaces.
- **Database backends**: each backend owns a directory under `lib/db/backend/` — `lib/db/backend/mysql/`, `lib/db/backend/odbc/`, `lib/db/backend/sqlite/` — holding its `*_backend.*`, dialect lexer and driver-error classification. 共享层与公共头同构地分在 `lib/db/{dialect,value,sql,runtime}/`：`dialect/`（后端抽象 + 占位符词法 + 注册表，被 `sql/` 与 `runtime/` 共同依赖）、`value/`、`sql/`（`fragment` / `dsl` / `render` / `split`）、`runtime/`（`session` / `statement` / `pool`）。两层都不许嵌入后端方言知识；后端以 `db/<层>/<文件>.hpp` 引用共享层。
- **db public headers**: `include/httplib/db/` 与 `lib/db/` 共用同一套目录骨架 —— 根目录 `fwd.hpp` / `error.hpp`（错误码 + `db_exception`）/ `options.hpp` / `retry.hpp` / `config.hpp`（三后端配置的聚合门面，单份在 `config/{mysql,odbc,sqlite}.hpp`）/ `conversion.hpp`（DTO 转换原语：`db::dto_row`、`detail::require_dto` / `member_name` / `col_name_of` / `table_name_of` / `for_each_key`、按 `httplib::db::column_operation` 过滤的 `for_each_member`，以及数据库作用域的枚举辅助 `enum_numeric_db_v` / `enum_name_of_db` / `enum_from_*_db`；`row::to` / `db::into` / 各 builder 的 DTO 形态共用，也是数据库公共头中唯一取 `httplib::dto::alias_scope::db` 的地方；`sql/` 可以包含它，但 `sql/` 不得包含 `value/`）；通用的列参与声明机制 `HTTPLIB_DTO_COLUMN`（ADL 元数据与宏）在 `include/httplib/dto/column.hpp`，各适配器的标志枚举（`httplib::{db,json,query}::column`）、`httplib::{db,json,query}::skip_*` 常量与按操作/方向的 skip 判定分别在 `include/httplib/{db,json,query}/column.hpp`（由各自转换头包含）；`value/` 是「读出来的数据」：`temporal.hpp` → `field.hpp` → `mapping.hpp`（成员指针映射：`column_mapping` / `map_column` / `map_columns`，`row::to` 与 `into` 共用的映射描述，不依赖 `BOOST_DESCRIBE` 与登记）→ `row.hpp` / `result.hpp`，外加提取器 `into.hpp`；`sql/` 是「写出去的语句」：`identifier.hpp` / `param.hpp` → `bind.hpp` → `fragment.hpp`（值语义：文本 + 绑定）→ `dsl.hpp`（片段拼装：排序 / 批量 VALUES / 占位符）与 `expr.hpp`（表达式构造聚合入口，声明按能力拆在 `expr/{core,functions,bitwise,condition,like}.hpp`）→ `reflect.hpp`（DTO 反射 SQL 唯一公共入口：`col_name` / `table_name` / `col<&T::member>` / `dto_columns` / `dto_key_columns` / `make_values` / `values_clause` / `dto_assign` / `dto_eq` / `dto_key_eq` 与 `dto_null_mode`；元数据读取统一经 `conversion.hpp`）→ `statement.hpp`（不透明句柄 `statement` / `cte_parts` / `insert_values` 与 `sql::cte` 工厂；结构化子句含共享的 `where_parts` / `tail_parts`）与 `builder.hpp`（五个语句组装器的聚合入口，声明按能力拆在 `builder/{select,insert,update,delete,compound}.hpp`；只持有各自的 `*_parts`，子句追加规则在 `lib/db/sql/builder/` 里实现一次）；`runtime/` 是「连上之后」：`statement.hpp` / `session.hpp` / `pool.hpp`；`httplib/db.hpp` 是「一次拿全」门面。`fragment` 只依赖公开的 `bind` / `bind_ident` / `+=`，是手写 SQL 的值类型；**条件只有 `expr` 一种模型** —— `eq` / `cmp` / `in_` / `between` / `is_null` / `like` / `and_` / `or_` / `&&` / `||` 全部收、返回 `expr`，声明在 `sql/expr/condition.hpp` 与 `sql/expr/like.hpp`（经聚合入口 `sql/expr.hpp` 全量可见），不要新增返回 `fragment` 的条件入口。（`order_by` / `values_clause` 这类子句拼装仍是 `sql/dsl.hpp` 的自由函数。）db 公共头取 `HTTPLIB_API` 只 include `httplib/export.hpp`，**不得** include `httplib/fs.hpp`（会带进 `<filesystem>`）或 `util/misc.hpp`（会带进 Asio 协程）；纯字符串工具走 `util/string_util.hpp`。需要 Asio/spdlog 前向声明时用 `httplib/forward.hpp`（它同时提供 `net` / `ssl` / `tcp` 别名，且不含 `<filesystem>`）。
- **db 命名约定**: 目录用单数名词描述内容（`value` / `sql` / `runtime` / `config`）；头文件名是「能力名」而非类型名，不强制与主要类型同名 —— `value/into.hpp` 里没有 `into` 类型（只有 `row::get` 的提取器）、`sql/dsl.hpp` 里是片段拼装工具（含 `order_keys` 这类值类型）、`runtime/pool.hpp` 里是 `connection_pool`、`runtime/statement.hpp` 里是 `prepared_statement`。命名空间基本保持扁平 `httplib::db`，不随目录分层；子命名空间只留给真正的子语言：`db::literals`（SQL 字面量）与 `db::sql`（表达式与条件、片段拼装及拼接用的 `join`，见 `sql/expr.hpp` / `sql/dsl.hpp` / `sql/fragment.hpp`）。`detail` 只放实现辅助（`collect` / `append_or_replace` / `validate_identifier` / `is_identifier_text` / `enrich_error` / `render_query`），公共类型（`param` / `param_arg` / `identifier_parts` / `identifier_arg` / `fragment` / `session` / `connection_pool` …）直接定义在 `db::`，不要再定义在 `detail` 再 `using` 出来。
- **Namespace aliases**: split across the base headers — `forward.hpp` provides `net = boost::asio`, `ssl = boost::asio::ssl`, `tcp = net::ip::tcp` without pulling `<filesystem>`; `fs.hpp` adds `fs = std::filesystem` (and includes `forward.hpp`). The public surface must not name third-party protocol types. The library no longer depends on Boost.Beast (HTTP uses bundled picohttpparser + private message/serializer, WebSocket has its own RFC 6455 stream under `lib/websocket/` (`httplib::websocket`)); do not reintroduce `boost/beast/*` includes. Use `net::`, never `boost::asio`, in public headers.
- **Namespaces**: a namespace is decided by who owns the types, never by the directory. Public types live in `httplib::client` / `server` (+ `server::middleware`) / `db` / `json` / `query` / `dto` / `jwt` / `url` / `util`; the shared wire vocabulary (`method` / `status` / `field` / `header` / `body_type` / `form_data` / `websocket_message`), `error` and the DTO macros sit at the root `httplib::`. Sub-namespaces are reserved for real sub-languages (`db::sql`, `db::literals`). A module's internal *helpers* go into `<that namespace>::detail` — `db::detail`, `server::detail`, `client::detail`, `dto::detail`, `jwt::detail`, `util::detail`, and `httplib::detail` for helpers of the root namespace (body readers/writers and codecs, logging, enum/field conversion, mime lookup). A module's own implementation class stays in the module namespace (`server::router_impl`, `client::impl`, `util::get_mime_type`); `detail` is for helpers shared across types, not a dumping ground. Directory names under `lib/` do not create namespaces by themselves (`lib/html/` directory listing, `lib/body/`, `lib/stream/` are `httplib::detail`); self-contained subsystems keep their own — `httplib::http` (`lib/http/`: message, fields, parser, serializer, cookies, ranges, content negotiation, HTTP-date), `httplib::compress` and `httplib::websocket` (protocol helpers in `httplib::websocket::detail`). Never name a namespace after a feature (`http_header_util`, `redirect`, `enum_conv`, `helper` are gone for that reason). Because `client` and `server` both own a `detail`, root-level helpers must be spelled `httplib::detail::` inside `httplib`.
- **Query module**: `include/httplib/query.hpp` is the facade; `query/params.hpp` holds `query::params` (light — no Boost.Describe; iteration is `entries()`, since the class name now owns `params`) and `query/conversion.hpp` adds the DTO adapter (`httplib::query::{from,try_from,to}`, pulls in Boost.Describe). Same shape as `db`/`dto`/`jwt`: facade + same-named subdirectory, the module's types live in the same-named namespace (`httplib::query::params`, mirroring `client::http_client` / `server::http_server`; there is no root `query_params.hpp` or `httplib::query_params`). `httplib::query::scalar` / `query::scalar_or_view` are the single definition of "what counts as a query value", shared by `params`' accessors and the adapter; the adapter excludes `std::string_view` because it would dangle.
- **Router**: `server::router` is the root-scope handle and publicly inherits `server::sub_router`, the copyable value-semantics scoped handle (supports `group()` prefixes + group middleware scopes). `sub_router` carries all scoped registration methods; `group()` returns a `sub_router` child handle directly; the root-only hooks (`set_http_not_found_handler` / `set_exception_handler` / `set_post_routing_handler`) live only on `router`, so child misuse is a compile-time error. The PIMPL state (`sub_router::impl`) is defined in `lib/server/router_handle.h`: the root handle carries no scope, while a `group()` child holds a `group_scope` (full prefix + local middleware + parent scope); every handle weakly references the route table `server::router_impl` in `lib/server/router_impl.h` (strongly owned by `http_server::impl`). Template methods live in `include/httplib/server/router.inl`; non-template handle methods live in `lib/server/router.cpp`. Library code accesses handle state through the repo-standard `friend impl& get_impl(sub_router&)` / `friend impl const& get_impl(sub_router const&)`.
- **Server**: `server::http_server` holds a shared_ptr to `http_server::impl` (PIMPL). Start with `listen()` + `run()`/`async_run(ec)`.
- **HTTP/1 and HTTP/2 frontends** (HTTP/2 optional, `HTTPLIB_ENABLED_HTTP2`): the two frontends are siblings, never one wrapping the other. `lib/server/core/connection.hpp` holds the protocol-neutral `server_connection` base (`run()` / `abort()` / `check_read_idle()` + `sessions_hook_`), and `protocol_detector` in `lib/server/core/protocol_detector.*` owns transport negotiation only (mixed-listener TLS probe, TLS handshake + ALPN `h2`, h2c preface sniff); it hands the already-registered connection to either `lib/server/http1/http1_session.*` or `lib/server/http2/http2_session.*` via `server_impl::handoff_connection()`, keeping the `active_sessions` count unchanged. HTTP/1 lives in `lib/server/http1/` (`http1_session`, `http1_exchange`), HTTP/2 in `lib/server/http2/` (`http2_session`, `http2_exchange`, `http2_bridge`); both exchanges implement the same `http_exchange` seam and call `dispatcher::dispatch()`. `http1_exchange` talks to `http1_session` only through its public transport/submit methods (mirroring `http2_exchange` -> `http2_session`). `lib/server/core/content_negotiation.hpp` is the shared compression/Range helper for both frontends. `lib/server/core/` also owns the protocol-neutral shared infrastructure: `timeout_scheduler.*` (time wheel), `trusted_proxies.*` (client-address trust matcher), `read_idle.hpp` (read-idle tracker), and `debug_timer.hpp`; `read_buffer.hpp` lives in `lib/stream/` because the client's HTTP/1 frontend uses the same fixed read buffer. Listener protocol selection is explicit via the public `server::http_protocol` bit enum (`http1` / `http2` TLS ALPN / `h2c` cleartext prior knowledge) passed to `listen` / `listen_tls` (`none` or omitted keeps the compatibility defaults). `nghttp2` types stay inside `http2_bridge.cpp`; all types live in `httplib::server` (no sub-namespace). See `docs/en/http2.md`.
- **Middleware**: Per-route aspects, passed as trailing variadic args to `set_http_handler`, globally via `router::use()`, or scoped to a prefix/subtree via `router::group()` + `use()` on the child handle. Each aspect may provide `before(request&, response&)` and/or `after(request&, response&)`, returning `bool` or `net::awaitable<bool>`. Return `false` from `before` to short-circuit remaining middleware and the handler; `after` still runs. WebSocket handlers take open/message/close callbacks and do not accept aspects.
- **Controller**: Header-only `server::controller<Controller>` (`include/httplib/server/controller.hpp`) binds a `sub_router` scope to a controller instance and forwards member-function handlers (`get`/`post`/... plus generic `set_http_handler`/`set_lazy_http_handler`). It owns no controller lifetime and adds no core routing logic; `server.hpp` re-exports the header.
- **Body types**: a runtime `body_state` (a `std::variant` of the body kinds, replaced the old `any_body::value_type`) selected by `Content-Type`. Public access is via typed accessors `as_string()` / `as_json()` / `as_form_data()` / `as_form_urlencoded()`; `type()` returns the `httplib::body_type` enum (`none`, `empty`, `string`, `json`, `form_urlencoded`, `form_data`).
- **Examples**: `examples/demo/` (server + client + ws), `examples/db_dto_demo/` (result rows into structs), `examples/download_demo/` (downloader/scheduler) and `examples/stress_test/` (wrk-like benchmark). All auto-built via `GLOB_RECURSE` within their own `CMakeLists.txt` when `HTTPLIB_ENABLED_EXAMPLES=ON`; stress test additionally links `Boost::program_options`.
- **Threading**: full strand/mutex topology is documented in `docs/zh/thread-model.md` (English: `docs/en/thread-model.md`). Read it before touching socket I/O, session lifetime, or the client connection pool.

## Docs layout

- The repo root holds only entry points and standard files: `README.md` (Chinese entry point), `README.en.md` (English entry point), `CHANGELOG.md`, `SECURITY.md`, `LICENSE`, `CMakeLists.txt`, and the dotfiles. Long-form docs do not live at the root; the two READMEs keep features, platform, dependencies, quick start and usage, then a table indexing their language folder.
- `docs/zh/` and `docs/en/` hold the same topic docs split out of the READMEs, with identical file names: `routing.md` (routing + response kinds), `body.md`, `websocket.md`, `middleware.md`, `reverse-proxy.md`, `server-config.md`, `tls.md`, `static-files.md`, `client.md`, `db.md`, `json.md`, `query.md`, `url.md`, `thread-model.md` (full concurrency contract), `http2.md` (optional HTTP/2 server), plus `include-layout.md` (contributor doc: what belongs at the top of `include/httplib/` and which base header to include). Each doc starts with a `> 返回 [README]` / `> Back to [README]` breadcrumb and is indexed from the READMEs' doc tables.
- Chinese-only long forms live in `docs/zh/` only: `design-review.md` (archived early review, cited by test comments via section numbers). When touching it, keep the English README's one-line pointers valid rather than duplicating the text.
- Moving or renaming a doc means updating every reference: `git grep -n "docs/zh/\|docs/en/"` covers source/test comments, `AGENTS.md`, `SECURITY.md` and both READMEs; every relative markdown link must still resolve. A new topic doc needs both languages or an explicit "Chinese only" note in the English table.

## Threading invariants

Violating any of these introduces a data race or undefined behavior. `docs/zh/thread-model.md` / `docs/en/thread-model.md` have the full picture; these are the ones that are easy to break by accident:

- **strand serializes, it does not sequence.** Two coroutines on the same strand still interleave at every `co_await`. Anything that must hold across an `co_await` needs a mutex or atomic — not just a strand.
- **Socket I/O takes no mutex.** Client read/write entry points hop onto the target strand via `co_spawn`; server frontends' read/write helpers run directly and require the caller to already be on the connection strand. Neither holds a mutex during the operation. Never add a lock around a socket op; fix ordering with the strand instead.
- **Re-snapshot the stream before every operation.** Read `stream_->load()` immediately before use. A concurrent `async_close()` exchanging it to nullptr is legal and only makes the in-flight op fail with an error code.
- **Never touch another object's socket from the calling thread.** `http_client::async_close()` `post`/`dispatch`es back to the owning strand first; `http1_session::abort()` / `protocol_detector::abort()` are only called by the per-core stop handler, which already runs on that core's thread. Copy that pattern.
- **Session registration must precede `co_spawn`.** `install_session()` inserts into `sessions_` synchronously on the core thread before spawning `conn->run()`. Reordering breaks the shutdown drain, which is what makes `router_.reset()` safe without a lock.
- **Tear down state before closing handles.** In pool `on_stop()`, move connections out and clear pool bookkeeping *first*, then `close()` them — otherwise close-time callbacks re-enter live pool state.
- **Router has no internal locking.** Registration is configuration-time only (before `run()`). Do not add a lock; document the contract instead. `reset()` runs on the strand after all sessions drain.
- **Single-flight per client.** At most one request in flight per `http_client`; not enforced at runtime. The pool checks `has_active_session()` before reuse.
- **APIs needing an idle connection**: `is_alive()`/`async_is_alive()` (sync `MSG_PEEK`), `is_open()`, and the rate-limit setters. These are documented as such in the public headers — keep those notes accurate if the implementation changes.

## Style

- `.clang-format` exists — Microsoft base, `BreakBeforeBraces: Allman` (with `AfterClass: false`), `NamespaceIndentation: All`, `PointerAlignment: Left`, IndentWidth 4 (default). ColumnLimit is not overridden (Microsoft default 120).
- No `.github` CI (gitignored). Format manually or via clang-format before commit.
- **Run `clang-format` with the repository `.clang-format` on every file you create or edit (`clang-format -i <files>`) after finishing the code change; do not hand-format.**
- **Write comments in Boost.Asio Doxygen style**: use `/** ... */` blocks with `@brief`, `@param`, `@return`, `@par`, `@note`, `@warning` for public declarations and documented types; use brief `//` comments for non-public implementation rationale (explain intent, invariants and concurrency contracts rather than restating the code).
- MSVC requires `/bigobj` (set in CMake for the library, tests and every example).
- **Commit messages** follow `type(scope): 描述`（如 `fix(server): 修复长连接 arena 重置时的悬垂引用`、`perf(http): ...`、`refactor(server): ...`、`docs(style): ...`、`feat(server): ...`）——类型与 scope 必填，描述用中文，不省略 scope。

## Optional features

- 统一模型「**常在接口 + 运行期失效**」：所有可选能力（SSL / COMPRESS / DATABASE / JWT）的公共 API 在 `<httplib/>` 公共头中**恒定声明、零宏**；能力开关经根 `CMakeLists.txt` 汇总成 `HTTPLIB_FEATURE_DEFINITIONS`，以 `PRIVATE` 编译定义只注入库自身（测试与仓库内示例镜像同一组），宏不进导出接口、不进 ABI。数据库核心模块常编，只有后端（`HTTPLIB_ENABLED_DATABASE_MYSQL/SQLITE/ODBC`）由开关裁剪。
- 编译新代码时**不要**在公共头上加 `#ifdef HTTPLIB_ENABLED_*`——开关由 CMake 选项表达；lib 侧未启用时以运行期错误收口（见下）。这些宏由 `HTTPLIB_FEATURE_DEFINITIONS` 以 `PRIVATE` 编译定义注入库自身，lib 内部 TU 直接 `#ifdef` 即可，不需要额外包含任何头。
- 各能力未启用时的运行期行为：
  - **SSL**：`use_ssl` / `http_stream::create` 等抛/返回 `protocol_not_supported`（`server_impl.cpp`、`http_stream.hpp` 的 `#else` 分支）。
  - **JWT**：`lib/jwt/*.cpp` 与 `server/middleware/jwt_auth.cpp` 各自以 `#ifdef/#else` 双段编译，失效桩段兜底定义全部公共入口——对象构造/移动正常（空壳），纯查询接口静默返回默认值，带 `error_code&` 的入口置 `jwt::error::not_enabled`，`sign()` 返回该错误的 result；`jwt_auth_middleware::before()` 抛 `not_enabled` 拒绝请求（不可静默放行）。
  - **DATABASE**：核心模块常编；未启用的后端不注册，`connect` / `make_pool` 经注册表返回 `db: unknown backend '...'` 错误码。
  - **COMPRESS**：无公共 API，仅 lib 内部 TU 门控。`compress/compressor_error.hpp` 只放 `error` 与 `make_error_code`——四套编解码头（gzip/zlib/zstd/brotli）和把异常收敛成 `error_code` 的 `map_*_error` 只属于 `compressor.cpp`，**不要**把它们挪回头文件：这条包含链经 `body_writer.hpp` 进了十多个 TU，是单 TU 前端时间的大头。
- `HTTPLIB_ENABLED_UNITY_BUILD` turns on CMAKE_UNITY_BUILD for the library; tests stay TU-isolated. `HTTPLIB_ENABLED_PCH` (default ON) adds a precompiled header of Boost.Asio to the library, tests and examples. `HTTPLIB_ENABLED_SIMD` (default ON) enables the internal SSE2/NEON scan primitives in `lib/util/simd.hpp`; turn it OFF to force the scalar fallback. It is a PRIVATE build definition and does not affect the public headers or ABI. `HTTPLIB_ENABLED_EXAMPLES` / `HTTPLIB_ENABLED_TESTS` default ON for root builds.
- `HTTPLIB_SHARED_LIBRARY` switches library type; `HTTPLIB_API` controls dllimport/dllexport on Windows.

## Stress Test

```bash
cmake --build . --target stress_test
# Run against a server:
./bin/x64/Debug/stress_test.exe --url http://127.0.0.1:8080/api/echo-json -X POST --body '{"msg":"test"}' -c 100 -d 10
```

- Built as part of examples (requires `-DHTTPLIB_ENABLED_EXAMPLES=ON`, the default for root builds).
- Uses `net::thread_pool` + per-connection `co_spawn` for concurrent async requests.
- Reports wrk-style: Thread Stats (avg/stdev/max), Latency Distribution (p50/p75/p90/p99), Status Codes, Req/Sec, Transfer/Sec.
- `--url` is the only target option; `--host`/`--port`/`--path` are replaced.
- Default method is GET. Use `-X POST --body '...'` for POST.
