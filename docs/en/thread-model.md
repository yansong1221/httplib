# Thread and Strand Model

> Back to [README](../../README.en.md)

This document collects the concurrency constraints of the server, client, connection pool,
WebSocket, and download scheduler. Its purpose is to have one place that answers "which executor
does this code run on, who exclusively owns this state, and which operations must be serialized",
instead of scattering the answers across header comments.

Suggested reading order: start with [1. The Three Basic Rules](#1-the-three-basic-rules), then
jump to the relevant component.

---

## 1. The Three Basic Rules

### 1.1 Coroutines are not serialized

`co_await` yields execution. **Two coroutines spawned with `co_spawn`, even on the same strand,
interleave**: they alternate at `co_await` points. A strand guarantees "never simultaneously",
not "never interleaved".

Therefore any state that must be updated contiguously without interruption is protected by a
mutex or an atomic, not by relying on the strand. Conversely, state that may interleave but must
not run simultaneously (such as socket reads and writes) only needs a strand or a single-threaded
executor.

### 1.2 Socket operations are serialized by executor ordering, not by a mutex

Every `async_read` / `async_write` / `async_read_some` / `async_write_some` operation runs on
the target executor and holds **no mutex** during the underlying socket operation. The client's
HTTP/1 exchange `co_spawn`s each semantic read/write entry point onto the connection strand; the
the server's `http1_session` / `http2_session` and their exchange asynchronous read/write helpers require the caller to
already be on the executor of the core owning the connection (that core's `io_context` is driven
by a single thread, so connections on the same core are naturally serialized) and directly
`co_await` the underlying I/O without an extra `co_spawn` layer. The benefit is no lock contention
on the I/O path, and a `close()` posted from any thread is queued behind the in-flight I/O by the
owning executor rather than tearing it apart.

The matching hard rule: **re-snapshot `stream_->load()` before every socket operation**. A
concurrent `async_close()` that nulls `stream_` only makes in-flight operations return an error
code; it never dereferences a null pointer.

### 1.3 Configuration time vs. runtime

- **Configuration time** (before `run()`, single-threaded): lock-free structures such as route
  registration. See the thread-safety notes on `httplib::server::router` — the router has **no**
  synchronization internally, and registering routes at runtime is undefined behavior.
- **Mutable at runtime**: scalar configuration is always `std::atomic`; `compress_predicate`,
  `form_data_config`, and `logger` are unrelated, so each has its own immutable snapshot slot
  (`detail::snapshot_store<T>`). A setter copies the current value under a mutex, mutates it,
  appends the new version to a grow-only `deque`, and atomically publishes its raw pointer (old
  versions are retained until the server is destroyed). Readers do a single lock-free acquire
  load of the raw pointer where needed and never see a torn value, without the libstdc++ spinlock
  and refcount contention of `std::atomic<std::shared_ptr<T>>`.
- **Configuration time only**: `trusted_proxies` and `ssl_context` are replaced before `run()` and
  read directly as a raw pointer or shared_ptr reference on the request/connection path, with no
  runtime synchronization.

---

## 2. Server `http_server`

### 2.1 Listening acceptor and accept loop

```
Owned mode:
core 0: io_context (1 thread) ── acceptor / accept loop / sessions / timeout_scheduler
core 1: io_context (1 thread) ── acceptor / accept loop / sessions / timeout_scheduler
...

Borrowed mode (external executor ex, possibly driven by several threads):
strand 0 ── acceptor / accept loop / sessions / timeout_scheduler
strand 1 ── acceptor / accept loop / sessions / timeout_scheduler
```

`http_server(std::size_t io_threads = 1)` creates and owns one worker `io_context` and thread per
core; `0` auto-detects the available CPU count. `http_server(net::io_context&)` and
`http_server(net::any_io_executor const&, std::size_t concurrency = 1)` borrow a caller-owned
executor instead: no threads are created, and each logical core is one `make_strand(ex)` over
that executor, driven by the caller. On non-Windows platforms both modes share one per-core
topology: one listening acceptor per core and no dedicated accept thread. In owned mode each
worker `io_context` is driven by exactly one thread; in borrowed mode core state is only touched
inside that core's strand, so reads, writes and `abort()` for connections on the same core are
serialized with no per-connection strand, while different cores run in parallel.
`executor()` / `executors()` return the per-core executors (owned by the server in owned mode,
strands over the external executor in borrowed mode).

On non-Windows platforms `listen()` creates one acceptor per core bound to the same address/port
(`port == 0`: the first core binds to obtain the port, the rest bind to that port). `async_run()`
starts an accept loop per core: a core executor only `async_accept`s on its own acceptor, then
calls `install_session()` to `assign()` the socket, construct the connection frontend (`protocol_detector`, or `http1_session` for direct plaintext HTTP/1) and
`co_spawn(conn->run())` locally, with no cross-core handoff. Control coroutines (`run()` /
`stop()`) and `stop_event_` / `session_event_` are attached to core 0's executor, sharing it
with core 0's accept loop.

On Windows only core 0 creates a listening acceptor (no more binding the same port on every
socket): the accept loop runs `async_accept` on core 0, releases the native fd and round-robin
posts it to the target core's strand, where `install_session()` does the `assign()` (which
reassociates the socket handle with the target core's IOCP), constructs the connection frontend and
spawns `conn->run()`. A connection stays bound to its target core once registered. Borrowed
mode uses the same dispatch, with accept and core strands sharing the external executor.

In borrowed mode the server does not own the external executor: stopping only closes its own
acceptors, stops its time wheels and aborts sessions, never calling `io_context::stop()` on the
external context. `~http_server()` only posts the stop request and returns; the caller must wait
for the future returned by `stop()` and destroy the external executor afterwards.

Platform differences are limited to the listening mode and CPU pinning:

- **Linux / BSD / macOS**: set `SO_REUSEPORT`, so the kernel hashes new connections to the
  acceptors by 4-tuple. On Linux, worker threads in owned mode are also pinned to distinct CPUs
  from the process affinity mask at startup (failures are ignored).
- **Windows**: there is no `SO_REUSEPORT`, and multiple listeners on one port do not load
  balance, so a single acceptor is created and core 0 accepts then round-robin posts accepted
  sockets to the target core; the socket handle is reassociated with that core's IOCP when the
  target `assign()`s it.

### 2.2 `sessions` belongs only to its core thread

Each core owns an intrusive `session_list` and a `stopping` flag, both accessed only on that
core's thread without locking. Registration happens **before** `co_spawn(conn->run())`, which
makes the shutdown drain reliable; the completion handler of `conn->run()` calls
`unlink_session()` to unregister and decrements the global atomic `active_sessions_`, notifying
`session_event_` when it reaches zero. `async_run()` / `async_stop()` observe drain state
cross-thread only through that atomic counter and `util::async_event` (concurrent channel +
internal mutex).

### 2.3 Shutdown sequence

`http_server::stop()` / `async_stop()` can be called from any thread; internally they `co_spawn`
onto the control executor (core 0's thread):

1. `post` to every core: on its own thread it cancels and closes that core's acceptor (waking a
   pending `async_accept`), sets `stopping` and aborts in-flight sessions; a connection not yet
   registered is closed directly when it sees `stopping` — no new connections afterwards
2. `co_await stop_event_.wait()` — closed when `async_run()` exits

On the `async_run()` side, startup awaits `core->scheduler->async_start()` for each core in turn
(a `single_threaded` timing wheel must run lock-free shard changes, including start/stop, on its
own core's thread and wait for completion). After all accept loops return, it runs in order:

```
accept loop finished
  → while (active_sessions_ != 0) co_await session_event_.wait();  // drain
  → await core->scheduler->async_stop() for every core;            // on each core's own thread
  → router_backend_->reset();                                      // no concurrent readers
  → running_ = false;
```

`router_backend_->reset()` needs no lock because: accepting has stopped ⇒ no new sessions can
arrive; `active_sessions_` is zero ⇒ all connection coroutines have finished. That is the premise
that lets the router run without internal locking.

### 2.4 `http1_session::abort()` / `protocol_detector::abort()` never touches the socket from another thread

`http1_session::abort()` (`lib/server/http1/http1_session.cpp`) and `protocol_detector::abort()`
(`lib/server/core/protocol_detector.cpp`) first use `abort_.exchange(true)` as an idempotent
latch, then closes the resource for the current state (socket / cancel the pending operation). It
is only called on its core's thread (from the stop handler posted to that core by `async_stop`),
so it can touch the connection's resources directly.

### 2.4.1 Protocol frontend threading contract

`http1_session` (`lib/server/http1/`) and `http2_session` (`lib/server/http2/`) are sibling
frontends that share the same connection slot. The neutral `protocol_detector`
(`lib/server/core/`) handles transport negotiation (mixed TLS probe, TLS handshake + ALPN, h2c
preface) and then hands the already-registered connection to either frontend:
`handoff_connection()` unlinks the old connection and links the new one synchronously on the
owning core's thread, keeping the `active_sessions` count unchanged. Connection frontends are
linked into the per-core `session_list` through the `server_connection` base; in HTTP/2 the read
loop, write loop and every stream's handler coroutine cooperate only via `co_await` on that
core's single-threaded executor, with no locks. Each stream's `http2_exchange`
is likewise touched only on that core's thread, and its read/write timeouts return to the same
thread via the timing-wheel callback. `abort()` only submits `GOAWAY` and wakes the write loop;
the write loop flushes pending frames and then closes the socket, so the calling thread never
touches the socket directly.

### 2.5 Request / response / writer threads and usage window

`http1_session` / `http2_session` and their exchange `read_*` / `write_*` helpers run directly on the caller's current coroutine and
require the caller to already be on its core's executor. This **only serializes I/O** and does
not protect in-memory object state: the headers, the private HTTP message, and serializers of `request` /
`response`, as well as the `mode_` of `stream_writer` / `sse_writer` / `ndjson_writer`, have no
synchronization.

Contract:

- The handler runs on its core's executor; `request`, `response`, and all their writers may only
  be accessed on that executor.
- To write from another thread, the caller must `post` / `net::dispatch` back to that executor
  and must not overlap with the handler.
- Usage window: `request` / `response` and their lazy readers / writers must be finished before
  the handler coroutine returns, and must not be moved into detached / deferred coroutines that
  outlive the handler. After the handler returns, the connection moves on to the next request and
  `http1_session`'s read buffer / parser are reused; reading or writing across that window races with the
  next request on the same buffer. A writer returning `operation_aborted` after `response` is
  destroyed is only a fallback, not permission to cross the window.
- The lazy initialization cache of `response::create_stream_writer()` (`stream_writer_`) is
  bound by the same rule and does not get its own lock.

---

## 3. Client `http_client`

### 3.1 Layering and executors

The client is split into three layers:

- **Policy / business layer**: `http_client::impl` only holds the logical endpoint configuration
  (sharing `std::shared_ptr<client_config>` with the frontend) plus redirect and retry policy;
  `request` / `response` / `lazy_request` perform semantic reads and writes only through the
  protocol-agnostic `client_exchange` interface and never see the HTTP/1 serializer, HTTP parser,
  or socket.
- **Protocol frontend**: `client_frontend` (implemented by `http1_frontend`, `http2_frontend`, and
  `protocol_selector` for TLS `http1 | http2`) owns the connection, protocol negotiation, exchange
  allocation, and connection-level lifecycle. Frontends do not own the strand/resolver directly;
  they compose a shared `client_connection` (`lib/client/core/connection.*`) that carries the
  strand, resolver, host/port/scheme, the atomic `stream_` snapshot, lazy TCP/TLS connect (with
  optional ALPN), close, liveness probe, rate limits, and connect-phase timeout. Frontends delegate
  `executor()` to the connection strand. `protocol_selector` picks `h2` or falls back to HTTP/1.1
  based on ALPN on the first connect and forwards exchanges to the chosen sub-frontend.
- **Protocol exchange**: `client_exchange` (implemented by `http1_exchange`, `http2_exchange`) owns
  the wire details of a single request/response exchange. HTTP/1 serialization, parsing, and
  framing live inside the exchange, and each operation first `co_spawn`s/`dispatch`es onto the
  frontend strand. An HTTP/2 exchange only talks to `http2_frontend`'s strand-only interface to
  submit requests, read/write buffers, and return flow-control credit; all session state is
  accessed serially on the connection strand.

### 3.2 Single-flight and concurrency capability

**Concurrency is decided by the frontend.** The HTTP/1 frontend is single-flight: only one exchange
at a time. `begin_exchange()` returns `error::already_in_use` while either the write slot or the
read slot is occupied. Both eager requests (`async_send_request` and friends) and lazy
`write_header` create their exchange through `begin_exchange()`, so both have a runtime guard
rather than relying on caller discipline. The HTTP/2 and HTTP/3 frontends multiplex: every `begin_exchange()` creates a new
`http2_exchange` / `http3_exchange` with its own stream, so several exchanges may be concurrent
(e.g. with `when_all`).

Slot semantics (HTTP/1):

- **Write slot**: from `begin_exchange()` until the response header arrives (`attach_response`) or
  explicit `release_request` / write failure / `cancel`; `write_impl_` weak_ptr tracks its carrier
  (the exchange itself for eager, the writer for lazy).
- **Read slot**: registered when the response header arrives (`response::impl`) until the response
  body is fully read (`finish_response`) or the response is destroyed (`cancel`, closing the
  connection); tracked by `read_impl_` weak_ptr.

Slot identity is also recorded as a raw token pointer so slot release can match identity without
locking the weak_ptr, avoiding false matches after address reuse. `cancel_exchange()` detaches the
stream that existed **at cancel time** before posting the close — it must not simply call
`close_on_strand()`, because a deferred close that reads `stream_` would close the fresh stream
created by a reconnect.

**Lazy writer liveness** `live_writers_` is independent of exchange slots: a writer occupies the
connection from creation until destruction (even if it has not started sending or its last exchange
already completed). The connection pool uses `has_active_session()` to decide whether a connection
can be reused: `live_writers_` > 0 or either slot still occupied means occupied, because an idle
writer may call `write_header` again at any time; if the connection were lent to the next borrower,
the old writer would write onto someone else's connection.

### 3.3 `stream_mutex_` protects single-flight slots

`std::recursive_mutex stream_mutex_` (`lib/client/http1/http1_frontend.hpp`) protects only the pair
of `weak_ptr`s `write_impl_` / `read_impl_`, their raw token pointers, and the accesses made by
`has_active_session()` / `begin_exchange()` / `attach_response_slot()` / `release_*_slot()` /
`cancel_exchange()`. The **live-writer count** `live_writers_` is an atomic maintained by writer
construction/destruction. **It does not protect socket I/O** — I/O relies on the connection strand;
`cancel()` and `async_close()` can be called from any thread, slot matching happens under the
mutex, and closing is dispatched onto the strand. `client_connection` itself is lock-free: `stream_`
is a `std::atomic<std::shared_ptr<http_stream>>` and all writes/closes happen on the strand.

### 3.4 HTTP/2 client concurrency structure

All mutable state of `http2_frontend` (`bridge_`, `streams_`, `exchanges_`, `outgoing_`,
`generation_`, ...) is accessed only on the connection strand, with no locks. After session setup
two detached coroutines run the read and write loops, tagged by `generation_` + `session_active_`
so an old loop exiting never touches the new session's state. Each `http2_exchange`'s strand-only
fields (request/response buffers, state event) are updated on the connection strand, public async
entry points `co_spawn` onto the connection strand so the child coroutine is associated with it
(frontend callbacks contain no `co_await` and are invoked directly by the frontend strand loop),
and flow-control credit return after the body is consumed also happens on the strand. The frontend
records streams as `weak_ptr` while exchanges hold a `shared_ptr` to the frontend, avoiding
reference cycles. Per-stream timeouts use `util::async_event::wait_for` (`overall` starts from the
fixed request start time, `step` resets on each wait, `never` waits indefinitely); expiry only
sends `RST_STREAM(CANCEL)` for that stream and returns `timed_out` without closing the connection.
When a loop exits or `close()` runs, the session notifies all in-flight exchanges with an error and
closes the underlying stream. `http3_frontend` follows the same strand contract (a single
recv/send loop plus QUIC timers, without separate read/write coroutines); see [HTTP/3](http3.md).

### 3.5 Timeout accounting

`client_connection`'s `begin_io()` / `end_io()` / `finish_io()` start and stop the `http_stream`
steady_timer on the strand according to `client_config::timeout_policy` (`overall` / `step` /
`never`). `overall_timer_active_` is an atomic because the read side needs to observe the decision
as well. HTTP/1 starts/stops it around each operation; HTTP/2 uses it for the connect phase and
calls `finish_io()` once the session is up, switching to per-stream `async_event::wait_for`.

### 3.6 Contract: APIs that require an idle connection

The following APIs perform **synchronous** socket operations or read socket state. They require
the connection to be idle (no request in flight, no unread lazy response) and must not race with
`close()`:

| API | Notes |
| --- | --- |
| `is_alive()` / `async_is_alive()` | Synchronous `MSG_PEEK` probe for TCP-level FIN/RST; running it concurrently with in-flight async I/O on the same socket is not allowed |
| `is_open()` | Reads the socket open flag. `stream_` is an atomic snapshot, but the probe itself is not thread-safe (Asio shared socket rule); at worst it returns a stale value and does not crash |
| `set_download_rate_limit()` / `set_upload_rate_limit()` | Internally dispatched to the strand to serialize with the `plain_stream` rate-policy accounting, but changing semantics while a request is in flight is not safe |

`close()` / `async_close()` can be called from any thread (internally dispatched onto the frontend
strand), but **do not call `.get()` on the future returned by `close()` from an io-thread handler**
— it deadlocks; use `async_close()` instead.

---

## 4. Connection Pool `http_client_pool`

The pool maintains its own strand (`ticker(net::make_strand(ex))`, `lib/client/client_pool.cpp:63`),
and **each client has its own separate strand**. The pool strand only manages pool state
(buckets, counts, waiter queue, ticker) and never touches sockets.

- **Returning a connection** (`client_handle` destruction) is dispatched to the pool strand.
- **Eviction / teardown** runs in the ticker's `on_stop()` / periodic check callback, both on the
  pool strand.
- `on_stop()` tears down by first `move`-ing out all connections to close and clearing pool
  bookkeeping, **then** calling `conn->close()` one by one (`lib/client/client_pool.cpp:272`
  onwards) — at that point it no longer holds any pool state, avoiding close-time callbacks
  re-entering the pool.
- `http_client_pool::stop()` synchronously flips `is_running_` and cancels the ticker loop; it
  does **not** wait for the actual cleanup, which finishes asynchronously on the pool strand in
  `on_stop()`.

---

## 5. WebSocket

### 5.1 Server `websocket_conn`

Writes are serialized by `util::async_mutex write_mutex_` (`lib/server/websocket_conn_impl.hpp:66`).
This is **backpressure**, not an unbounded queue: concurrent writes wait on each other rather than
piling into an ever-growing queue. The underlying `httplib::websocket::stream`
(`lib/websocket/stream.cpp`) additionally uses internal `write_mutex` / `read_mutex` to serialize
frame writes and the two kinds of read operations (the read loop and `async_close()` waiting for the
peer's close frame).

### 5.2 Client `ws_client`

It has its own strand (`lib/client/ws_client_impl.h:73`); receiving, sending, and callbacks all run
on it. `async_abort()` first `co_await`s `net::dispatch(strand_)`, then does
`stream_.exchange(nullptr)` and `shutdown` + `close` (`lib/client/ws_client_impl.cpp:468`).

### 5.3 `action_queue`

The public `action_queue` offers an optional `max_pending` to cap pending actions.

---

## 6. Downloader Disk Writes `disk_writer`

The downloader's payload disk writes are centralized in `disk_writer`
(`lib/client/download/disk_writer.h`), which holds **one strand per downloader** and exclusively
owns the **single** output file of one download (`open()` opens it once; `write` never reopens it).
`write` first `net::dispatch`es to that strand and does not `co_await` inside the file body, so
writes of the same download are serialized (different downloaders still run in parallel). The
network coroutine only does `co_await disk_.write(...)` and never touches the file directly.

---

## 7. Quick Reference: Concurrency Primitives by Component

| Component | strand | mutex | atomic | Notes |
| --- | --- | --- | --- | --- |
| `server::impl` | — (control coroutines on core 0's thread) | — | timeouts / compression / form / trusted proxies | one `io_context` and timing wheel per core; session lists are lock-free and core-thread-owned; each core's accept loop shares its thread with the core 0 control coroutines |
| `http1_session` / `protocol_detector` / `http2_session` | — | — | — | runs on its core's thread; `abort()` is called by the core's stop handler |
| `websocket_conn` | — | `write_mutex_` | — | backpressure-serialized writes; idle expiry callback hops back to its core's executor |
| `http1_frontend` | `strand_` | `stream_mutex_` (single-flight slots only) | config / timeouts / `stream_` / `live_writers_` | single-flight is decided by the frontend; eager and lazy both use `begin_exchange` |
| `client_pool` | pool strand | — | counters | never touches sockets |
| `ws_client::impl` | `strand_` | — | `stream_` | send and receive share the strand |
| `disk_writer` | `strand_` (one per downloader) | — | — | payload writes serialized on the strand; single output file |
| `server::router` | **none** | **none** | — | configuration-time only |

---

## 8. Common Misconceptions

- **"Everything is `co_spawn`ed onto the strand, so the two coroutines can't interleave"** —
  wrong. They interleave at `co_await` points. Invariants spanning a `co_await` must be protected
  by mutex/atomic.
- **"`stream_` is atomic, so it can be closed freely"** — atomics only guarantee the pointer read
  is not torn. `exchange(nullptr)` concurrently with an in-flight `async_read` is **allowed by
  design** (the latter returns an error code), but synchronous operations like PEEK are not.
- **"Once `stop()` returns, all connections are closed"** — the pool's `stop()` does not
  synchronously wait for cleanup; the server's `async_stop()` waits for `stop_event_`.
- **"The router has a lock"** — it does not (any more). Registering routes at runtime is UB; see
  the class-level documentation in `router.hpp`.
