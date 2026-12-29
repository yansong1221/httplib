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
read/write templates `co_spawn` onto the connection strand internally; the server's `session`
read/write helpers require the caller to already be on the connection's strand and directly
`co_await` the underlying I/O without an extra `co_spawn` layer. The benefit is no lock contention
on the I/O path, and a `close()` posted from any thread is queued behind the in-flight I/O by the
owning strand rather than tearing it apart.

The matching hard rule: **re-snapshot `stream_->load()` before every socket operation**. A
concurrent `async_close()` that nulls `stream_` only makes in-flight operations return an error
code; it never dereferences a null pointer.

### 1.3 Configuration time vs. runtime

- **Configuration time** (before `run()`, single-threaded): lock-free structures such as route
  registration. See the thread-safety notes on `httplib::server::router` — the router has **no**
  synchronization internally, and registering routes at runtime is undefined behavior.
- **Mutable at runtime**: scalar configuration is always `std::atomic`; `compress_predicate`,
  `form_data_config`, and `logger` are grouped into an immutable `server::runtime_config`
  snapshot published by `runtime_config_store`. Setters copy the current snapshot under a mutex,
  mutate one field, append the new snapshot to a grow-only `deque`, and publish its raw pointer
  atomically (old versions are retained until the server is destroyed). Each request captures the
  snapshot pointer once and reuses it throughout, so readers perform one lock-free atomic
  raw-pointer load and never see a torn value, without the libstdc++ spinlock and refcount
  contention of `std::atomic<std::shared_ptr<T>>`.
- **Configuration time only**: `trusted_proxies` and `ssl_context` are replaced before `run()` and
  read directly as a raw pointer or shared_ptr reference on the request/connection path, with no
  runtime synchronization.

---

## 2. Server `http_server`

### 2.1 Single acceptor, one strand per connection

```
caller's executor (io_context / thread_pool, driven by the caller)
  ├── control strand (run() / stop() / stop_event_ / session_event_)
  ├── 32 prearmed accept loops ── one tcp::acceptor (accept_mutex_ serializes initiation)
  └── one make_strand(executor) per connection ── socket / session / handler / timeout callbacks
```

`http_server(net::io_context&)` / `http_server(net::any_io_executor const&)` only binds
to the caller's executor; it creates no internal threads and never drives the executor.
`listen()` creates **one** `tcp::acceptor` on that executor; `async_run()` prearms 32
`co_accept()` loops to accept concurrently, with `accept_mutex_` serializing
`async_accept` initiation and `cancel()`/`close()`. On each accepted connection
`net::make_strand(executor_)` creates a dedicated strand; the socket, `session` and
`co_spawn(conn->run())` all bind to it: all I/O, handlers, abort and timeout callbacks
for that connection are serialized, while different connections run in parallel across
threads. Accepted sockets are always non-blocking so the optimistic synchronous response
write falls back to an async write instead of blocking the thread driving that connection's
strand when the send buffer is full. `executor()` returns the executor passed at
construction, still owned by the caller.

### 2.2 Active session list and timeout scheduling

Each `impl` owns one intrusive `session_list`, a `stopping_` flag, and `accept_mutex_` /
`sessions_mutex_`: accept completions and connection teardown happen on different
threads, so the list is protected by `sessions_mutex_`. Registration happens **before**
`co_spawn(conn->run())`, which makes the shutdown drain reliable; the completion
handler of `conn->run()` calls `unlink_session()` to unregister and notifies
`session_event_` when the list becomes empty. `async_run()` / `async_stop()` observe
drain and shutdown status only through `session_event_` and `stop_event_`.

Read/write timeouts are scheduled on one shared `timeout_scheduler` (16-shard hashed
timing wheel with per-shard mutex + strand): each I/O schedules its embedded `entry`
and cancels it on exit. Expiration callbacks run on the shard strand, then `net::post`
back to the connection's strand before calling `handle_timeout()`, so `session::state_`
is never accessed across threads.

### 2.3 Shutdown sequence

`http_server::stop()` / `async_stop()` can be called from any thread; internally they
`co_spawn` onto the control strand:

1. Under `accept_mutex_`, cancel and close the acceptor (waking all pending
   `async_accept` calls)
2. Under `sessions_mutex_`, set `stopping_` and snapshot active sessions, then call
   `abort()` on each (which `net::post`s back to each connection's strand to close its
   socket); a connection not yet registered is closed directly when it sees `stopping_`
3. `co_await stop_event_.wait()` — closed when `async_run()` exits

`async_run()` calls `timeout_scheduler_->start()` on startup, waits for all 32 accept
loops to return, then drains active sessions and runs:

```
accept loops finished
  → while (sessions_ not empty) co_await session_event_.wait();  // drain
  → timeout_scheduler_->stop();
  → router_backend_->reset();                                   // no concurrent readers now
  → running_ = false;
```

`router_backend_->reset()` needs no lock: accepts have stopped, so there are no new
sessions, and `sessions_` is empty, so all connection coroutines have finished. That is
the premise allowing the router to run lock-free.

Destruction only issues `stop()` and **does not wait**: waiting would self-deadlock if
destruction occurs on an I/O thread, or never complete if the caller stopped driving the
executor. For deterministic cleanup, wait for the `stop()` / `run()` future before
destroying the server and its executor.

### 2.4 `session::abort()` never touches a socket from another thread

`session::abort()` first flips `abort_.exchange(true)` as an idempotent latch, then
`net::post`s back to the connection's strand to close the socket / cancel pending work.
It never touches connection objects directly from the shutdown caller's thread.

### 2.5 request / response / writer thread and lifetime window

`session` `read_*` / `write_*` run directly on the caller's coroutine, which must
already be on the connection's strand; this **only serializes I/O** and does not protect
object state: `request` / `response` headers, private HTTP message, serializer, and
`stream_writer` / `sse_writer` / `ndjson_writer` `mode_` have no synchronization.

Contract:

- Handlers run on the connection's strand; `request`, `response` and all their writers
  may only be accessed on that strand.
- Cross-thread writes require the caller to `post` / `net::dispatch` back to that
  strand, without overlapping the handler.
- Lifetime window: `request` / `response` and their lazy readers / writers must be
  consumed before the handler coroutine returns and must not be moved into detached /
  deferred coroutines. After the handler returns the connection proceeds to the next
  request and reuses `session`'s `buffer_` / parser; accessing across windows races
  with the next request. `operation_aborted` after `response` destruction is only a
  fallback, not permission for cross-window use.
- `response::create_stream_writer()`'s lazy cache (`stream_writer_`) follows the same
  rule and has no separate lock.

---

## 3. Client `http_client`

### 3.1 One strand wraps the whole connection

`http_client::impl` holds a `net::strand<net::any_io_executor> strand_`
(`lib/client/client_impl.h:287`), which is also what `get_executor()` returns. The read/write
templates (`async_write` / `async_write_some` / `async_read` / `async_read_some`) uniformly
`co_spawn(strand_, ...)` and take a snapshot of `stream_.load()` before each operation.

### 3.2 Single-flight constraint

**At most one request may be in flight on the same client at a time.** An eager request is done
when it returns; a lazy request's writer occupies the connection once created until the writer is
destroyed (even if the request has not been sent yet or the previous exchange has completed).

The lazy path has a runtime guard: the writer returned by `create_lazy_request()` registers in
`begin_write()` when `write_header` runs. If a request is already in flight (including when the
previous response of the same writer has not been read yet) or the previous response body has not
been consumed, it returns `error::already_in_use` instead of silently interleaving reads/writes or
pipelining a second request. The eager path (`async_send_request` and friends) is still a caller
contract with no runtime guard.

The connection pool uses `has_active_session()` to decide whether a connection can be reused
(`lib/client/client_impl.h:83`): a live-writer count (`live_writers_`) > 0 means occupied, because
an idle writer may call `write_header` again at any time; if the connection were lent to the next
borrower, the old writer would write onto someone else's connection. Therefore when a handle
holding a writer is returned, the connection is not put back into the pool but is closed when the
writer is destroyed.

### 3.3 `stream_mutex_` protects lazy session pairing

`std::recursive_mutex stream_mutex_` (`lib/client/client_impl.h:303`) protects only two things:
the pair of `weak_ptr`s `write_impl_` and `read_impl_` (the **in-flight markers** of the write
and read sides: `write_impl_` is registered when `write_header` starts and cleared when the
response header arrives; `read_impl_` is registered when the response is created and cleared when
the body has been read), used by `has_active_session()`, `begin_write()`, and
`read_response_lazy()`. The **live-writer count** `live_writers_` is an atomic maintained by
writer construction/destruction. **It does not protect socket I/O** — I/O relies on the strand.

### 3.4 Timeout accounting

`begin_io()` / `end_io()` start and stop a steady_timer on the strand according to
`timeout_policy_` (`overall` / `step` / `never`). `overall_timer_active_` is an atomic because the
read side needs to observe the decision as well.

### 3.5 Contract: APIs that require an idle connection

The following APIs perform **synchronous** socket operations or read socket state. They require
the connection to be idle (no request in flight, no unread lazy response) and must not race with
`close()`:

| API | Notes |
| --- | --- |
| `is_alive()` / `async_is_alive()` | Synchronous `MSG_PEEK` probe for TCP-level FIN/RST; running it concurrently with in-flight async I/O on the same socket is not allowed |
| `is_open()` | Reads the socket open flag. `stream_` is an atomic snapshot, but the probe itself is not thread-safe (Asio shared socket rule); at worst it returns a stale value and does not crash |
| `set_download_rate_limit()` / `set_upload_rate_limit()` | Internally dispatched to the strand to serialize with the `plain_stream` rate-policy accounting, but changing semantics while a request is in flight is not safe |

`close()` / `async_close()` can be called from any thread (internally dispatched to the strand),
but **do not call `.get()` on the future returned by `close()` from an io-thread handler** — it
deadlocks; use `async_close()` instead.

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
| `server::impl` | control strand | `accept_mutex_` / `sessions_mutex_` | timeouts / compression / form / trusted proxies | single acceptor with 32 prearmed accept loops; one strand per connection; shared sharded timing wheel |
| `session` | dedicated per-connection strand | — | `abort_` | `abort()` / timeout callbacks post back to the connection's strand |
| `websocket_conn` | — | `write_mutex_` | — | backpressure-serialized writes; idle expiry callback hops back to the connection's strand |
| `client::impl` | `strand_` | `stream_mutex_` (lazy pairing only) | timeouts / limits / SSL / `stream_` | single-flight is a hard contract |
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
