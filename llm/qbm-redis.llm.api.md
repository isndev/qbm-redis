<!-- Verified-against: qbm-redis @ qb 3.3.0. Source of truth: the headers under qbm/redis/src/qbm/redis/. -->
# qbm-redis — Deterministic API Reference

Asynchronous Redis client for the **qb C++ Actor Framework**. Namespace: `qb::redis`.
Headers under `qbm/redis/`. RESP2/RESP3 protocol runs on `qb-io`; this module links transitively against `qb-io` / `qb-core`. C++20 by default (C++23-capable).

Integration: add the submodule, then `qb_load_modules(...)` + link `qbm::redis`.

```cpp
#include <qbm/redis/redis.h>
using namespace qb::redis;
```

Every signature in this file is confirmed against the headers. For prose/concepts see `llm/qbm-redis.llm.md` and `qbm/redis/README.md`. For referenced qb-core/qb-io types (`qb::io::uri`, `qb::io::async::task<T>`, `qb::duration`, `qb::unordered_map`, `qb::json`) see qb's own agent reference `qb.llm.api.md` in the isndev/qb repository — not restated here.

---

## Conventions

- **Two API styles per command.** Every command mixin exposes (1) a **coroutine** form `cmd(args...)` returning a `redis_awaiter` you `co_await` to get `Reply<T>`, and (2) a **callback** form `cmd(Func&& func, args...)` (callback first) that invokes `func(Reply<T>&&)` and returns `Derived&` for chaining. Signatures below show the coroutine form; the callback overload is implied unless noted "callback-only" / "coroutine-only". The callback form writes its arguments inside the call; the awaitable keeps them until it is awaited, and copies the text of a literal, a `const char *` or a `std::string_view` (inside a pair, tuple, optional or container too), so the text it was given need not outlive the call. `std::ref` keeps a reference. The callback is owned by the call: a temporary or a `std::move(cb)` is moved in, a name is copied, and `std::ref` shares the caller's object. A name whose copy may not be the same callback -- its call changes it, it does not copy, it may be a base -- does not compile, and the message says what to write: see `llm/qbm-redis.llm.md`.
- **`Reply<T>`** is the universal result wrapper: `ok()` / `operator bool` = no Redis error; `result()` / `value()` = parsed `T`; `raw()` = owning `parser::Value`; `error()` = owned error string. `result()`, `value()`, `error()`, `raw()` and `attributes()` are ref-qualified (3.4): `T& result() &`, `T const& result() const &`, `T result() &&`, `T result() const &&` (the same for `value()`), `std::string& error() & noexcept`, `std::string const& error() const & noexcept`, `std::string error() && noexcept`, `std::string error() const &&`; so are `raw()` (`reply_ptr& raw() & noexcept`, `reply_ptr const& raw() const & noexcept`, `reply_ptr raw() && noexcept`) and `attributes()` (`parser::Map const* attributes() const & noexcept`, `std::optional<parser::Map> attributes() && noexcept`), both deleted on a const temporary -- a NAMED reply lends references; a TEMPORARY one (`(co_await c.get(k)).result()`) gives the value itself, moved out, so `auto const& v = (co_await ...).result();` and a range-for over it are safe. A non-const reference cannot bind to a temporary's.
- **`awaiter<Reply<T>>`** below is shorthand for the `redis_awaiter<T, ...>` returned by the coroutine form.
- **`qb::json` replies** keep the shape of the RESP reply with two exceptions: an even-sized array whose keys are all strings, with at least one non-string value, becomes an object, and a bulk string that is itself a JSON object or array is parsed. `XREAD` is `[{"stream": [{"id": ["f", "v"]}]}]` under RESP2, `{"stream": [{"id": ["f", "v"]}]}` under RESP3, `null` when there is nothing to read.
- **Empty-argument guard.** A required-variadic / required-collection command called with nothing to act on (`del`/`exists`/`touch`/`unlink` with no keys, `lpush`/`rpush(x)`, `sadd`/`srem`/`smismember`, `sdiff(store)`/`sinter(card/store)`/`sunion(store)`, `hdel`/`hmget`/`hmset`, `zmpop`/`bzmpop`, `lmpop`/`blmpop`, `geoadd`/`geohash`/`geopos`, `pfcount`/`pfmerge`, `cluster addslots`/`delslots`, `script exists`) does **not** send a frame: it resolves the callback / awaiter with a **failed `Reply`** (`ok()==false`, reason in `error()`) via `fail_client` (`reply.h:1770-1774`). So do `hscan`/`zscan` on an empty key, `lpos` on an empty key or element, and the single-key set commands on an empty key or member. Any other command -- `mget`, `mset`, `zadd`, `zrem`, `zunionstore`, `xdel`, `xack`, `blpop`, ... -- sends what it was given: the server answers its own error, and inside MULTI that error aborts the EXEC.

### TIME / UNITS — the boundary you must get right

| Surface | Type | Unit |
|---|---|---|
| `connect(...)` timeouts, `RetryPolicy` delays, `set_command_timeout` | **`qb::duration`** | std::chrono canonical |
| `debug_sleep(delay)` | **`qb::duration`** | converted to double-seconds on the wire |
| `EXPIRE` / `EXPIREAT` / `SETEX` / `expiretime` / `ttl` / `OBJECT IDLETIME` | seconds | **native Redis seconds** |
| `PEXPIRE` / `PEXPIREAT` / `PSETEX` / `pexpiretime` / `pttl` / `RESTORE` / `WAIT` / `MIGRATE` / `client_pause` | milliseconds | **native Redis milliseconds** |
| `GETEX` | `long long`→EX **seconds**, `std::chrono::milliseconds`→PX **ms** | asymmetric, see note |
| `BLPOP`/`BRPOP`/`BZPOPMAX`/`BZPOPMIN`/`BLMOVE`/`BLMPOP`/`BZMPOP`/`BRPOPLPUSH` block timeout | seconds | **native Redis seconds** |
| TTL **reply** values (`ttl`, `pttl`, `expiretime`, `pexpiretime`) | `long long` | plain integer, NOT a chrono type |

The Redis command argument units (EXPIRE seconds vs PEXPIRE milliseconds) are a **documented native boundary** — std::chrono-unit overloads (`std::chrono::seconds` for EXPIRE, `std::chrono::milliseconds` for PEXPIRE) exist purely as ergonomic wrappers that forward `.count()`. They are **NOT** `qb::duration`.

**NEVER write** (forbidden as usage anywhere): `qb::Timestamp`, `qb::Duration`, `qb::TimePoint`, `to_timestamp(`, `to_time_point(`.

---

## Client, transport, retry

### `qb::redis::detail::Redis<QB_IO_>` — the client
The `Redis` class template (`redis.h:2822-2843`) inherits from `connector` and the command mixins. Callback + coroutine command APIs, callback pipelining, `await()` drain, opt-in command-deadline watchdog. **Not thread-safe** (single I/O thread/strand).

```cpp
Redis<QB_IO_>();
explicit Redis<QB_IO_>(qb::io::uri uri);
```

| Method | Signature | Purpose / reply | Usage |
|---|---|---|---|
| `command` (callback) | `template<class Ret,class Func,class...A> requires invocable<Func,Reply<Ret>&&> Redis& command(Func&&, std::string const& name, A&&...)` | Low-level callback command; registers handler before sending bytes (pipeline-safe). Returns `*this`. | `c.command<long long>(cb,"INCR","k");` |
| `command` (coro) | `template<class Ret,class...A> auto command(std::string const& name, A&&...)` | co_awaitable; returns `redis_awaiter<Ret>`. | `auto r = co_await c.command<long long>("INCR","k");` |
| `await` | `Redis& await()` | Drain pending replies via non-blocking `run(EVRUN_NOWAIT)` poll. I/O thread only; for the callback API, not `co_await`: from a coroutine, a command HELD until the client is ready never leaves, and a Debug build stops there (3.4) -- `co_await` the command. Relays a break of the loop asked while it spins (qb's `qb::io::async::break_parent`, since 3.4): the run it was asked of ends when the caller returns to it. From a reply handler that called `disconnect()`, a failure callback or `on_disconnected`, ends the old link first (in-flight failures, the hook, each once), then serves the next one until done (3.4). | `c.get(cb,"k"); c.await();` |
| `pending_reply_count` | `std::size_t pending_reply_count() const noexcept` | In-flight commands awaiting a reply (pipeline debugging). | `c.pending_reply_count();` |
| `set_command_timeout` | `void set_command_timeout(qb::duration timeout) noexcept` | Opt-in per-connection command deadline (**qb::duration**; `<=0`/zero disables = default). On timeout the connection drops and pending commands fail. A connection-health watchdog, not a per-command timer. | `c.set_command_timeout(5s);` |
| `command_timeout` | `qb::duration command_timeout() const noexcept` | Current deadline (`qb::duration::zero()` = disabled). | `auto t = c.command_timeout();` |
| `make_coro_command` | `template<class T,class Func> auto make_coro_command(Func&&)` | Builds a `redis_awaiter<T>` from a callback op (mixin hook). | internal |
| `set_latency_stats` / `latency_stats` | `void set_latency_stats(bool enabled); bool latency_stats() const noexcept` | Per-family latency histograms, opt-in (Huly QB-134): on, each command is timed send to completion; off (default), no clock and no histogram. Off drops what was recorded. | `c.set_latency_stats(true);` |
| `latency` | `qb::redis::latency_histogram latency(qb::redis::command_family) const noexcept` | One family's histogram, by value; empty while off. p50/p95/p99 = `percentile(0.50/0.95/0.99)`. | `c.latency(qb::redis::command_family::string).percentile(0.99)` |
| `retrying` (`redis.h:4163-4167`) | `RetryingClient<Redis<QB_IO_>> retrying(qb::redis::command_retry retry = {})` | A view whose eligible commands are retried (Huly QB-133): the whole command surface but the transaction commands, coroutine and callback. One outcome per command, the last, unchanged. Must not outlive the client; an awaitable made through it keeps a copy of the view and may be awaited once the view is gone. | `co_await c.retrying().get("k");` |
| `following_redirects` (`redis.h:4185-4201`) | `RedirectingClient<Redis<QB_IO_>> following_redirects(qb::redis::node_pool<Redis<QB_IO_>>& nodes, qb::redis::redirect_policy policy = {})`; `following_redirects(std::function<Redis<QB_IO_>*(std::string const& host, std::uint16_t port)> resolve, qb::redis::redirect_policy policy = {})` | A view that follows MOVED and ASK (Huly QB-129): the whole command surface but the transaction commands, coroutine and callback. One outcome per command, the last. Must not outlive the client or the pool; an awaitable made through it keeps a copy of the view (resolver, policy) and may be awaited once the view is gone. | `co_await c.following_redirects(nodes).get("k");` |
| `on_command_complete` | `Redis& on_command_complete(std::function<void(qb::redis::command_info const&)>)` | Told of every completed command, before its callback: verb, family, outcome, error text, duration (latency on). Must not drive the client; views valid during the call; throws contained. Empty (default): one branch per completion. | `c.on_command_complete([](auto const& i){ /* push a copy */ });` |

Inherited connector methods: see **connector** below.

### `qb::redis::detail::connector<QB_IO_,Derived>` — connection base
`redis.h:523-696` · `class template` : `qb::io::async::tcp::client<...>`. Owns uri, `RetryPolicy`, the connection state (`state()`, `down_reason()`), the handshake configuration, the observability hooks, TLS settings, liveness token. Handles connect, the handshake, auto-reconnect, protocol switching.

| Method | Signature | Purpose / reply | Usage |
|---|---|---|---|
| `connect` (coro) | `[[nodiscard]] connect_awaiter connect(); connect_awaiter connect(qb::io::uri); connect_awaiter connect(qb::duration timeout); connect_awaiter connect(qb::io::uri, qb::duration timeout)` | co_awaitable connect then handshake; `await_resume()` returns `bool`: `true` once the client is ready -- at once, starting nothing, on a client that is ALREADY ready (3.4; it answered `false`). `false` at once while a connection, a handshake or a run is in progress. A form given an address answers `true` on a ready client only when it is the session's own (host, whatever its case, and port, or the Unix socket; not the scheme), else `false`, logged, the session left as it is; on a client idle or down it dials that address, which becomes `uri()` when the attempt begins, not at the call; MADE while an attempt is in progress, `false` until an await finds the client ready. Each await of a NAMED connect answers of the client as it is then, and dials the address it was given. One attempt: when it fails the client is `down` for the link's cause (`peer`, `protocol`), held and later work failing with `connect failed -- the attempt: <how it ended>` (Huly QB-1283; `setup_connection()`'s handshake the same). **timeout is qb::duration** (default 3s), and bounds the attempt WHOLE, from the moment it is accepted to ready: the transport, the wait for the previous link's end and the handshake share one clock (3.4; the transport and the handshake each had the whole). | `bool ok = co_await c.connect(uri, 3s);` |
| `connect` (callback) | `template<std::invocable<bool> Func> void connect(Func&&, qb::io::uri, qb::duration timeout=3s); void connect(Func&&, qb::duration timeout=3s)` | Callback connect; invokes `func(bool ready)` from the loop, never inside the call: what the awaitable forms answer -- `true` on a client already ready (with a `uri`, only the session's own), and only if that session is still there when `func` is called. **qb::duration** (default 3s). | `c.connect([](bool ok){...}, uri);` |
| `connect_with_retry` | `qb::io::async::task<bool> connect_with_retry(RetryPolicy policy={}); qb::io::async::task<bool> connect_with_retry(qb::io::uri, RetryPolicy policy={})` | The policy's attempts, each a transport connect and a handshake; a refused handshake ends it (`handshake_refused`), a spent policy too (`retries_exhausted`: held and later work fail with `reconnection attempts exhausted -- the last attempt: <how it ended>`, Huly QB-1283). `true` with no run on a client already ready (with a `uri`, only the session's own, as `connect(uri)`); `false` at once while an attempt is in progress. | `bool ok = co_await c.connect_with_retry(pol);` |
| `set_uri` | `void set_uri(qb::io::uri) noexcept` | Set endpoint URI for subsequent connects. | `c.set_uri(uri);` |
| `uri` | `qb::io::uri const& uri() const noexcept` | Current endpoint URI. | `auto& u = c.uri();` |
| `set_verify_peer` / `verify_peer` | `void set_verify_peer(bool) noexcept; bool verify_peer() const noexcept` | TLS server cert + hostname verification for `rediss://` (stcp). Default true; set before `connect()`. | `c.set_verify_peer(false);` |
| `set_ssl_root_cert` | `void set_ssl_root_cert(std::string ca_file_or_dir)` | `rediss://`: trust a private CA (PEM file/dir) IN ADDITION to the system store, so `verify_peer(true)` validates an internal cert. Set before `connect()`. | `c.set_ssl_root_cert("ca.pem");` |
| `set_ssl_client_certificate` | `void set_ssl_client_certificate(std::string cert, std::string key)` | `rediss://`: present a client certificate + key (PEM) for mutual TLS (both required). Set before `connect()`. | `c.set_ssl_client_certificate("cl.pem","cl.key");` |
| `setup_connection` | `bool setup_connection(qb::io::uri, typename QB_IO_::transport_io_type&&)` | Adopt a freshly-opened raw transport, switch to redis protocol, start I/O and run the handshake on it: the link is installed when it returns (`handshaking`). One exception (3.4): called while the previous link's teardown is owed or running -- from a reply handler that has just called `disconnect()`, from a failure callback of a lost link -- it keeps the socket, the client reads `connecting`, and the link is installed from the loop once that teardown is over (when that handler returns, or in the `await()` it makes); a `disconnect()` made meanwhile closes the socket. A socket that is no link -- closed, never connected, refused, its peer gone -- is a failed attempt, told from the loop: `down`, `down_reason::peer`, `connect failed -- the attempt: ...`. The adoption has 3 s whole, from the call: the wait for that teardown and the handshake share it. False while a connection, a handshake or a run is in progress. | advanced |
| `enable_auto_reconnect` / `disable_auto_reconnect` | `void enable_auto_reconnect(RetryPolicy policy={}) noexcept; void disable_auto_reconnect() noexcept` | Arm/disarm the reconnection run of a peer's loss (closed or reset link, a parser refusal, the command watchdog); an explicit `disconnect()` never starts one. Both `noexcept` as in 3.3.0, and neither asks for memory: nothing in them is refused. The policy replaced or disarmed ends with the call, or once the client's read is over when the call is made under it (its `on_retry` may own the client). A throwing `on_disconnected` is logged before the current policy is checked. | `c.enable_auto_reconnect(pol);` |
| `is_reconnecting` / `is_connected` | `bool is_reconnecting() const noexcept; bool is_connected() const noexcept` | A reconnection run in progress / the client is ready (the handshake ran). | `if (c.is_connected())...` |
| `state` / `down_reason` | `qb::io::connection_state state() const noexcept; qb::io::down_reason down_reason() const noexcept` | `idle`, `connecting`, `handshaking`, `ready`, `reconnecting`, `down`; why it is down (`user`, `peer`, `protocol`, `retries_exhausted`, `handshake_refused`). | `if (c.state() == qb::io::connection_state::down)...` |
| `stats` | `qb::redis::stats stats() const noexcept` | A snapshot, by value, of monotonic counts since construction (Huly QB-134): the client's commands (`commands`, `errors`, `failed`, `held`, `by_family`), `retries`, `redirects`, `reconnects`, a consumer's `gaps`, `messages_received`, `messages_dropped`. | `auto s = c.stats();` |
| `on_connected` / `on_disconnected` / `on_down` | `auto& on_connected(std::function<void()>); auto& on_disconnected(std::function<void(qb::io::down_reason)>); auto& on_down(std::function<void(qb::io::down_reason)>)` | Each time ready; once per ready connection lost, with its cause, before the reconnection decision (the two alternate); each time the client settles down, after held work failed -- not for a loss whose failure callback or `on_disconnected` hook began another connection: that call owns the state. Chainable. | `c.on_connected([]{...});` |
| `set_handshake` | `auto& set_handshake(std::function<qb::io::async::task<bool>(handshake_client&)>)` | The user's step of every connection's handshake, after the protocol's; `false` or a throw refuses (terminal). Writes only through its `handshake_client&`. | `c.set_handshake([](auto &hs) -> task<bool> {...});` |
| `with_auth` / `with_select` / `with_resp3` | `auto& with_auth(std::string pw); auto& with_auth(std::string user, std::string pw); auto& with_select(long long db); auto& with_resp3(bool = true)` | The protocol's handshake of every connection: HELLO 3 (carrying the credentials) or AUTH, then SELECT. | `c.with_resp3().with_auth("u","p");` |
| `disconnect` | `void disconnect() noexcept` | Terminal: `down`, `down_reason::user`, no run whatever the policy. Fails what was in flight and what was held, completing the teardown before returning; the descriptor leaves the object for the thread's loop, which sends the FIN -- the server reads EOF and drops the client at once -- and closes it after the server, within qb-io's close bound, 2 s by default (Huly QB-1060, QB-1270). From inside a MONITOR callback, the stream stops before the next parsed line and its terminal callback follows that line callback. | `c.disconnect();` |

`connect_awaiter` (`redis.h:2136-2250`): coroutine awaiter for async connect; default timeout **3s (qb::duration)**; `await_resume()` → `bool`, `true` once the client is ready. On a NAMED awaiter, after a `false` (3.4): `std::error_code error() const noexcept` -- the transport's own error when the transport is what failed (a refusal, ETIMEDOUT, TLS's, the resolver's: what `qb::io::async::tcp::connect`'s `error()` answers), EMPTY for a handshake refused or timed out, a `disconnect()`, a refusal of the call itself -- and `std::string const& message() const noexcept` -- never empty then: `connect failed -- the attempt: <how it ended>`, `handshake refused: <answer>`, `disconnected`, with OpenSSL's or the resolver's reason behind it when there is one, or `a connection, a handshake or a run is already in progress` / `the client is ready for another address (<part> differs): ...`. Both empty after `true`. Neither copyable nor movable (Huly QB-1000): a prvalue to `co_await`, or a named one awaited where it was named, again if need be; `error()` and `message()` are of its last await.

`handshake_client` (`redis.h:541`): the hook's write handle -- the client's command surface (a consumer's: the connection and subscription commands) writing on the link only while that handshake runs; any other time a command through it fails with `"handshake over"`. Copyable; `live()` says whether it still writes.

### `qb::redis::RetryPolicy`
`redis.h:253` · `using RetryPolicy = qb::io::reconnect_policy;` — qb-io's shared reconnection backoff (`<qb/io/reconnect.h>`, `qb/src/qb/io/reconnect.h:218`), the same type as `qb::http::RetryPolicy`. **All time fields are `qb::duration`.**

```cpp
struct qb::io::reconnect_policy {
  int           max_attempts    = -1;      // -1 = unlimited
  qb::duration  initial_delay   = 100ms;
  qb::duration  max_delay       = 30s;
  double        multiplier      = 2.0;     // below 1 reads as 1
  bool          jitter          = true;
  qb::duration  connect_timeout = {};      // one attempt whole, up to ready; zero or less = the 3 s of a plain connect()
  std::function<void(int attempt, qb::duration next_delay)> on_retry;
};
```
Fluent setters (each returns `reconnect_policy&`): `with_max_attempts(int)`, `with_initial_delay(qb::duration)`, `with_max_delay(qb::duration)`, `with_multiplier(double)`, `with_jitter(bool)`, `with_connect_timeout(qb::duration)`, `with_on_retry(std::function<void(int,qb::duration)>)`. Pure: `next_delay(int attempt, std::mt19937 *rng = nullptr) const` — the wait after `attempt` failed attempts (`connect_with_retry` sleeps exactly that); `constexpr bool allows_attempt(int attempts) const noexcept`.

```cpp
auto pol = RetryPolicy{}.with_max_attempts(5).with_initial_delay(200ms).with_max_delay(10s);
```

### Transport aliases — `qb::redis::tcp`
`redis.h:6335` · `struct`. Plaintext-TCP aliases the build always provides:

```cpp
qb::redis::tcp::client       // detail::Redis<qb::io::transport::tcp>
qb::redis::tcp::pipeline     // detail::RedisPipeline<...>
qb::redis::tcp::cb_consumer  // detail::RedisCallbackConsumer<...>
qb::redis::tcp::co_consumer  // detail::RedisCoroConsumer<...>
template<class D> tcp::consumer = detail::RedisConsumer<..., D>;
```
`qb::redis::tcp::ssl::{client,pipeline,cb_consumer,co_consumer}` (`redis.h:6347`) — TLS variants, compiled **ONLY** when `QB_HAS_SSL` is defined (OpenSSL found). The whole `ssl` struct is `#ifdef`-gated; on a TCP-only build these names do not exist.

`qb::redis::database<QB_IO_>` (`redis.h:6329`) · `alias template` = `detail::Redis<QB_IO_>`. Default-transport client alias.
`qb::redis::no_check` (`redis.h:6465`) · `inline constexpr auto no_check = [](auto&&){}` — no-op reply callback for fire-and-forget commands.

### Pipelining & consumers
- `qb::redis::detail::RedisPipeline<QB_IO_>` (`redis.h:4255`) — callback-pipelining wrapper around a `Redis&`: chains `command<Ret>(cb,name,args...)` and `flush()` (== `client().await()`). `flush()` is **unrelated** to FLUSHDB/FLUSHALL.
- `qb::redis::detail::RedisConsumer<QB_IO_,Derived>` (`redis.h:4318`) — pub/sub consumer base (CRTP); tracks `(P)SUBSCRIBE/(P)UNSUBSCRIBE` confirmation counts; routes message/pmessage out-of-band; `await()` / `pending_reply_count()` like `Redis`. Keeps the subscriptions the server CONFIRMED (a successful RESET forgets them) and replays them in the handshake of every reconnection; marks the hole with ONE gap marker before the new connection's first message. `on_gap(std::function<void(qb::io::gap_info const&)>)` → `Derived&`: told each time a marker enters the stream (just before `on_message` is given it, or once the queue has taken it); a `disconnect()` made there leaves the message behind it untold, and the marker of a `cb_consumer`; a `co_consumer` still receives the marker.
- `qb::redis::detail::RedisCallbackConsumer<QB_IO_>` (`redis.h:5145`) — set `on_message()` / `on_error()` / `on_disconnected()` (each returns `*this`) before subscribing; `on_disconnected` is the connector's `void(qb::io::down_reason)` hook; `on_message` also receives the gap marker (`msg.is_gap()`). Ctor: `uri` + optional callbacks.
- `qb::redis::detail::RedisCoroConsumer<QB_IO_>` (`redis.h:5281`) — coroutine consumer; internal `qb::io::async::channel` buffers `DEFAULT_MSG_CAPACITY=8192`; `on_message_dropped()` fires for each message a full queue drops, and one coalesced gap marker carries the count (`gap.reason` overflow, `gap.lost`); `message_channel_capacity()` reports capacity. A stream that ends (the consumer is down) on a hole no marker told -- messages dropped and none received after, or a reconnection the full queue had no room to tell -- gives that marker ONCE from `receive()`, after what was queued and before the first `std::nullopt`, with no place in the queue (3.4; it ended on a clean `nullopt`); `on_gap` is told and `stats().gaps` counts it then. The loss the stream ended on is not such a hole: it is told at the next connection's ready.
  - `receive()` (`redis.h:5475`): `auto receive() -> qb::io::async::task<std::optional<qb::redis::message>>` — pull next item; suspends until one arrives. An item is a message or a gap marker (`is_gap()`). `nullopt` only once the consumer is DOWN and what it queued is read (`down_reason()` says why); a loss an armed run recovers from keeps the stream open.

```cpp
auto m = co_await consumer.receive(); if (!m) co_return;  // down: consumer.down_reason() says why
if (m->is_gap()) { /* resynchronise: m->gap.reason, m->gap.lost */ }
```

---

### Observability — `qbm/redis/stats.h` (Huly QB-134)
The mirror of qbm-pgsql's `qb::pg::stats` / `qb::pg::query_info`. Counts are plain increments on paths the client already runs; latency and the hook cost one predictable branch while off.

- `enum class qb::redis::command_family : std::uint8_t` (`stats.h:37-59`) — the command group that issues a verb: `acl`, `bitmap`, `cluster`, `connection`, `function`, `geo`, `hash`, `hyperloglog`, `key`, `list`, `module`, `publish`, `scripting`, `server`, `set`, `sorted_set`, `stream`, `string`, `subscription`, `transaction`, `other` (a verb the client does not issue: a module command). `command_families = 21`; `command_family_name(f)`.
- `struct qb::redis::command_traits` (`stats.h:122-127`) — `{command_family family; bool blocking; bool read_only; bool idempotent;}`; `command_traits_of(std::string_view verb)` (`stats.h:469-475`), any letter case, `other`/all-false for an unknown verb. One hand-maintained table (`detail::command_table`), checked against the command groups' sources by `tests/unit/stats/command-traits.cpp`; `blocking` is the command watchdog's set. A command group passes its verb resolved at compile time (`detail::verb<"GET">`, `stats.h:432-434`): no lookup on that path; a verb with no row does not compile.
- `enum class qb::redis::command_outcome : std::uint8_t { ok, error, failed }` (`stats.h:478-482`) — a value, the server's error reply, no answer (refused locally, the link lost, a timeout, the client down).
- `struct qb::redis::command_info` (`stats.h:489-503`) — `{command_family family; std::string_view name; qb::duration duration; bool ok; command_outcome outcome; std::string_view error;}`; views valid during the call only; arguments never reported.
- `struct qb::redis::latency_histogram` (`stats.h:509-553`) — 32 log2 buckets in microseconds; `record(span)`, `count()`, `percentile(p)` (the upper bound of the bucket holding the p-th quantile).
- `struct qb::redis::stats` (`stats.h:562-576`) — `commands`, `errors` (of them, not ok), `failed` (of the errors, no answer), `held`, `std::array<std::uint64_t, 21> by_family`, `retries` (a retrying view's re-issues), `reconnects` (ready connections reached after a lost one; `disconnect()` ends the session), `gaps`, `messages_received`, `messages_dropped`, then the counts new since 3.3.0: `redirects` (a redirect-following view's redirections followed, Huly QB-129), `oneway` (the commands of the one-way batches the server confirmed, Huly QB-902). On a client every command is counted once, when it completes: `commands` equals the callbacks called.

### Metrics adapters (`<qbm/redis/metrics.h>`, Huly QB-154)

- `void qb::metrics::describe(qb::metrics::snapshot&, qb::redis::stats const&, qb::metrics::label_set labels)`:
  eleven `qb_redis_<field>_total` counters plus `qb_redis_commands_by_family_total{family}`
  (21 bounded family names). Counters preserve uint64 precision. _(metrics.h:21)_
- `void qb::metrics::describe(qb::metrics::snapshot&, qb::redis::latency_histogram const&, qb::redis::command_family, qb::metrics::label_set labels)`:
  `qb_redis_command_duration_seconds{family}` histogram, 31 finite inclusive bounds
  `(2^(i+1)*1000 - 1)` ns converted to seconds for i=0..30; 32 raw buckets, last `+Inf`.
  `_count` is exact and `_sum` absent (not stored). Invalid family/duplicate labels throw
  `std::invalid_argument`; caller labels must not contain `family` or histogram `le`.
  Call only when `latency_stats()` is enabled; turning it off resets the distribution.
  _(metrics.h:31)_

Explicit include, out-of-line definitions in `qbm::redis`, no HTTP dependency, hook or
clock activation. Neither adapter accesses a client: read its snapshot on its owner thread.
Use stable connection/core labels; canonicalize sums sources with equal label sets.

### Per-command retry — `Redis::retrying()` (Huly QB-133)
`qb::redis::command_retry` (`redis.h:269-279`) · `struct { qb::io::reconnect_policy backoff /* 3 attempts, 50 ms then 100 ms */; bool idempotent_writes = false; }`. `redis.retrying(retry)` returns `qb::redis::detail::RetryingClient<Redis<QB_IO_>>` (`redis.h:5757`), a view of the client: each command through it is retried when its verb is read-only (`command_traits_of(verb).read_only`), or an idempotent write with `idempotent_writes` on, AND it failed with no answer ("disconnected", "command timed out") while the client can still carry it (ready or reconnecting -- a retry during a run is held behind the handshake), or the server answered LOADING, BUSY, TRYAGAIN or MASTERDOWN (the first word: BUSYGROUP is not BUSY). **Never retried**: non-idempotent writes (INCR and DECR families, APPEND, list pushes, pops and moves, SPOP, XADD, a relative EXPIRE, PUBLISH, EVAL, FCALL, ...), SET with NX, XX or GET, ZADD with INCR, blocking commands, anything inside MULTI, and anything on a client that is down or idle. Attempts and waits are `backoff`'s (the first attempt included; `on_retry` told before each wait); every re-issue counts in `stats().retries`. The callback or awaiter sees one outcome, the last, unchanged -- no exception (not `qb::io::async::with_retry`, which throws `retry_exhausted` and loses the last `Reply`). A command the view retries is serialized once, at submission; an ineligible one passes through. "Inside MULTI" is the submitted marker (a command behind a `multi()` not yet answered is inside). During its backoff a retry is still the client's: `await()` waits for it, `pending_reply_count()` counts it (fixed in 3.4). The view holds a pointer and the client's liveness token: it must not outlive the client (asserted in debug); a retry pending when the client is destroyed is dropped, never called. An awaitable made through the view -- a command group's, `command<T>(name, ...)` -- keeps its own copy of the view (`detail::awaited_on`): `auto get = c.retrying().get("k"); co_await get;` is well defined while the client lives.

### Following cluster redirections — `Redis::following_redirects()` (Huly QB-129)
`qb::redis::redirect_policy` (`redis.h:289-293`) · `struct { int max_redirects = 5; }`. `redis.following_redirects(nodes, policy)` returns `qb::redis::detail::RedirectingClient<Redis<QB_IO_>>` (`redis.h:6041-6319`), a view of the client: a command answered `MOVED <slot> <host>:<port>` is sent again to that node; one answered `ASK` is sent there preceded by `ASKING`, back to back on the node's connection. **Every command is followed** -- a non-idempotent write and a blocking command included: a redirection means the node did not run it -- at most `max_redirects` times, after which the last redirection reaches the caller as its error. **Not followed**: a command inside MULTI (passes through), an ordinary error, a failure without an answer, a `?` endpoint, a node the resolver returns nullptr for. An empty host is the answering client's `uri().host()`. The node clients come from `qb::redis::node_pool<Client>` (`redis.h:6386-6463`) -- `explicit node_pool(std::function<void(Client&)> configure = {}, qb::duration connect_timeout = 3s)`, `Client* get(std::string const& host, std::uint16_t port)` (created, configured, `connect`ed on first use; connected again when down), `Client* find(host, port) const`, `std::size_t size() const noexcept`, `resolver()` (resolves nothing once the pool is gone) -- or from a resolver `std::function<Client*(std::string const& host, std::uint16_t port)>`. No slot map: the seed is asked first every time (a slot-routing client is Huly QB-130). Every redirection followed counts in the seed's `stats().redirects`. The callback or awaiter sees one outcome, the last -- dropped, never called, when the seed is destroyed with the command in flight on another node, as a destroyed client drops its own; a node pool destroyed first disconnects its clients, so the command fails `"disconnected"`. A resolver that throws hands the redirection to the caller. While on another node the command is the seed's: `await()` waits for it, `pending_reply_count()` counts it. A command is serialized once, at submission; each re-send is deferred out of the reply callback that redirected. The view holds a pointer and the client's liveness token: it must not outlive the client nor the pool. An awaitable made through the view keeps its own copy of the view, resolver and policy included (`detail::awaited_on`): `auto op = c.following_redirects(nodes).command<long long>("INCR", "k"); co_await op;` is well defined while the client and the pool live (3.4; it wrote through the ended view).

### One-way batches — `Redis::send_oneway()` (Huly QB-902)
`qb::redis::oneway_batch` (`redis.h:365-435`) -- move-only, the moved-from batch empty; `std::optional<std::string> add(std::string_view verb, Args&&... args)` serializes the command into the batch (any letter case) and returns why it was refused, keeping nothing of it then; `size()`, `empty()`, `wire()` (the RESP bytes, in order), `clear()`. **Refused by `add()`**: ACL, ASKING, AUTH, CLIENT, HELLO, MONITOR, PSYNC, QUIT, READONLY, READWRITE, REPLCONF, RESET, SELECT, SYNC; the transaction family (MULTI, EXEC, DISCARD, WATCH, UNWATCH) and the subscription family; every `command_traits_of(verb).blocking` verb (XREAD even without BLOCK); an argument that cannot be serialized (`REDIS_MAX_STRING_SIZE`). An unknown verb (a module command) is accepted. `qb::redis::oneway_result` (`redis.h:337-346`) · `struct { std::size_t commands; bool safe_to_send_again = false; }` -- `safe_to_send_again` is true ONLY for a failure that left no octet of the batch on a link (refused under MONITOR or an open `multi()`, the client idle or down, the batch held and failed while it waited: the client went down, the command timeout fell); false once a link took it (lost or timed out there: how much ran is unknown), when the ON was answered otherwise than `+OK`, and on success. Read it, never the error text, before sending a batch again: `"command timed out"` and `"disconnected"` are said of both. `redis.send_oneway(cb, std::move(batch))` (`cb(Reply<oneway_result>&&)` FIRST, as every command's callback; the batch-first order does not compile) / `co_await redis.send_oneway(std::move(batch))` (`redis.h:3988-4008`) writes `CLIENT REPLY OFF` + the batch + `CLIENT REPLY ON` in one piece, behind every command submitted before and ahead of every one after; the batch is ONE entry of the reply FIFO (its ON). `ok()` at the ON's `+OK`: the server processed every command, sent none of their replies -- errors included, so a command of the batch that fails fails silently. **Fails**: refused synchronously while a MONITOR stream owns the connection or while a submitted `multi()` is open (`multi_sent_`, the submissions' view: cleared by a submitted `exec()`/`discard()`/`reset()`, by the MULTI's own failure unless it is the nested-MULTI error, and by the loss of the link it was sent on); the client idle or down (next loop pass); the link lost before the ON's reply (how much ran is unknown); the command timeout; a first reply that is not `+OK` (the server did not honour OFF -- a proxy, an ACL, a raw `command("MULTI")` the client does not track): the link is dropped, the batch fails with that reply, every command behind it fails `"disconnected"`. An empty batch sends nothing and is `ok()` at once. Held while connecting/reconnecting like any command; a reconnected link starts with replies on. Counts: the ON completes in `stats().commands` (family `server`, verb `CLIENT`); `stats().oneway` += the batch's commands once confirmed (`qb_redis_oneway_total`). Not on the views (`retrying()`, `following_redirects()`), not on a consumer. Use with `set_command_timeout()`: an ON the server rejects after applying OFF (`-BUSY` from another client's script mid-batch) is sent under replies off, and only the watchdog recovers the silent link; a proxy answering OFF `+OK` without suppressing replies is undetectable.

## Connection commands — `connection_commands<Derived>`
`connection_commands.h:34`. HELLO/AUTH/ECHO/PING/QUIT/SELECT/SWAPDB/RESET.

| Command | Signature (coro) | Purpose / reply | Usage |
|---|---|---|---|
| `hello` | `auto hello(int version=3)` | Switch RESP2/RESP3. Reply `qb::json` (server info map in RESP3). Holds for one connection: `with_resp3()` before `connect()` enables RESP3 on every one. | `co_await c.hello(3);` |
| `auth` | `auto auth(const std::string& password); auto auth(const std::string& user, const std::string& password)` | AUTH password or user+password. Reply `status`. | `co_await c.auth("pass");` |
| `echo` | `auto echo(const std::string& message)` | ECHO. Reply `std::string`. | `co_await c.echo("hi");` |
| `ping` | `auto ping(); auto ping(const std::string& message)` | PING (optional message). Reply `std::string` (`pong`, the message dropped, on a RESP2 consumer with a subscription). | `co_await c.ping();` |
| `quit` | `auto quit()` | QUIT. Reply `status`. | `co_await c.quit();` |
| `select` | `auto select(long long index)` | SELECT logical DB index. Reply `status`. | `co_await c.select(1);` |
| `swapdb` | `auto swapdb(long long index1, long long index2)` | SWAPDB two databases. Reply `status`. | `co_await c.swapdb(0,1);` |
| `reset` | `auto reset()` | RESET connection state. Reply `status`. On a Pub/Sub consumer, success clears predicted channels/patterns before completion; until its reply arrives, subscription commands fail locally (`RESET pending`). Distinct from protocol-level `redis<IO_>::reset()`. | `co_await c.reset();` |

---

## String commands — `string_commands<Derived>`
`string_commands.h:50`.

| Command | Signature (coro) | Purpose / reply | Usage |
|---|---|---|---|
| `append` | `auto append(const std::string& key, const std::string& val)` | APPEND; new length. `Reply<long long>` | `co_await c.append("k","x");` |
| `decr` / `decrby` | `auto decr(const std::string& key); auto decrby(const std::string& key, long long decrement)` | DECR/DECRBY; new value. `Reply<long long>` | `co_await c.decrby("k",2);` |
| `get` | `auto get(const std::string& key)` | GET; `nullopt` if absent. `Reply<std::optional<std::string>>` | `auto v = co_await c.get("k");` |
| `getrange` / `substr` | `auto getrange(const std::string& key, long long start, long long end); auto substr(...)` | GETRANGE (inclusive 0-based); `substr` deprecated alias. `Reply<std::string>` | `co_await c.getrange("k",0,-1);` |
| `getset` | `auto getset(const std::string& key, const std::string& val)` | Atomic set + return prior. `Reply<std::optional<std::string>>` | `co_await c.getset("k","v");` |
| `incr` / `incrby` / `incrbyfloat` | `auto incr(...); auto incrby(..., long long); auto incrbyfloat(..., double)` | INCR/INCRBY → `long long`; INCRBYFLOAT → `double`. | `co_await c.incrby("k",5);` |
| `mget` | `auto mget(const std::vector<std::string>& keys)` | MGET; per-key `nullopt` for missing. `Reply<std::vector<std::optional<std::string>>>` | `co_await c.mget({"a","b"});` |
| `mset` / `msetnx` | `auto mset(const std::vector<std::pair<std::string,std::string>>&); auto msetnx(...)` | MSET → `status`; MSETNX → `bool` (all-or-nothing). | `co_await c.mset({{"a","1"}});` |
| `set` | `auto set(key, val, UpdateType=ALWAYS); auto set(key, val, long long ttl, UpdateType=ALWAYS); auto set(key, val, const std::chrono::milliseconds& ttl, UpdateType=ALWAYS)` | SET; `UpdateType` ALWAYS/EXIST=XX/NOT_EXIST=NX. **TTL overloads emit PX (MILLISECONDS).** `Reply<status>` | `co_await c.set("k","v");` |
| `setex` | `auto setex(key, long long ttl, val); auto setex(key, std::chrono::seconds const& ttl, val)` | SETEX — TTL in **SECONDS**. `Reply<status>` | `co_await c.setex("k",60,"v");` |
| `psetex` | `auto psetex(key, long long ttl, val); auto psetex(key, std::chrono::milliseconds const& ttl, val)` | PSETEX — TTL in **MILLISECONDS**. `Reply<status>` | `co_await c.psetex("k",60000,"v");` |
| `setnx` | `auto setnx(const std::string& key, const std::string& val)` | Set if absent. `Reply<bool>` | `co_await c.setnx("k","v");` |
| `setrange` | `auto setrange(const std::string& key, long long offset, const std::string& val)` | Overwrite at byte offset (zero-pads). `Reply<long long>` (new length) | `co_await c.setrange("k",5,"x");` |
| `strlen` | `auto strlen(const std::string& key)` | Byte length, 0 if absent. `Reply<long long>` | `co_await c.strlen("k");` |
| `getdel` | `auto getdel(const std::string& key)` | Atomic get-and-delete (6.2+). `Reply<std::optional<std::string>>` | `co_await c.getdel("k");` |
| `getex` | `auto getex(key, long long ttl); auto getex(key, std::chrono::milliseconds const& ttl)` | GETEX (6.2+). **UNIT ASYMMETRY**: `long long`→EX **SECONDS**; `std::chrono::milliseconds`→PX **ms**. `Reply<std::optional<std::string>>` | `co_await c.getex("k",60);` |
| `lcs` | `auto lcs(const std::string& key1, const std::string& key2)` | LCS — longest common subsequence (7.0+); plain form only (no LEN/IDX). `Reply<std::string>` | `co_await c.lcs("a","b");` |

> **EXPIRE-seconds / PEXPIRE-ms in strings:** `setex` = SECONDS, `psetex` = MILLISECONDS; `set(...,ttl)` emits PX (ms); `getex(long long)` emits EX (seconds) but `getex(chrono::milliseconds)` emits PX (ms).

---

## Key commands — `key_commands<Derived>`
`key_commands.h:40`.

| Command | Signature (coro) | Purpose / reply | Usage |
|---|---|---|---|
| `del` | `template<class...Keys> auto del(Keys&&...keys)` | DEL variadic (each key may be a string or container). `Reply<long long>` removed count | `co_await c.del("a","b");` |
| `dump` | `auto dump(const std::string& key)` | Serialized value; `nullopt` if absent. `Reply<std::optional<std::string>>` | `co_await c.dump("k");` |
| `exists` | `template<class...Keys> auto exists(Keys&&...keys)` | Number existing among args. `Reply<long long>` | `co_await c.exists("a","b");` |
| `expire` | `auto expire(key, long long timeout); auto expire(key, const std::chrono::seconds& timeout)` | EXPIRE — **SECONDS**. `Reply<bool>` | `co_await c.expire("k",60);` |
| `expireat` | `auto expireat(key, long long ts); auto expireat(key, const time_point<system_clock,seconds>& tp)` | EXPIREAT — absolute UNIX **SECONDS**. `Reply<bool>` | `co_await c.expireat("k",ts);` |
| `keys` | `auto keys(const std::string& pattern="*")` | KEYS glob (blocking server-side; prefer `scan`). `Reply<std::vector<std::string>>` | `co_await c.keys("user:*");` |
| `move` | `auto move(const std::string& key, long long destination_db)` | MOVE to another logical DB. `Reply<bool>` | `co_await c.move("k",1);` |
| `persist` | `auto persist(const std::string& key)` | Remove TTL. `Reply<bool>` | `co_await c.persist("k");` |
| `pexpire` | `auto pexpire(key, long long timeout); auto pexpire(key, const std::chrono::milliseconds& timeout)` | PEXPIRE — **MILLISECONDS**. `Reply<bool>` | `co_await c.pexpire("k",60000);` |
| `pexpireat` | `auto pexpireat(key, long long ts); auto pexpireat(key, const time_point<system_clock,milliseconds>& tp)` | PEXPIREAT — absolute UNIX **MILLISECONDS**. `Reply<bool>` | `co_await c.pexpireat("k",ts);` |
| `pttl` | `auto pttl(const std::string& key)` | Remaining TTL in **MILLISECONDS** as plain `long long` (not chrono). `Reply<long long>` | `co_await c.pttl("k");` |
| `randomkey` | `auto randomkey()` | Random key name or `nullopt`. `Reply<std::optional<std::string>>` | `co_await c.randomkey();` |
| `rename` | `auto rename(const std::string& key, const std::string& new_key)` | RENAME. `Reply<status>` | `co_await c.rename("a","b");` |
| `renamenx` | `auto renamenx(const std::string& key, const std::string& new_key)` | Rename if new absent. `Reply<bool>` | `co_await c.renamenx("a","b");` |
| `restore` | `auto restore(key, val, long long ttl, bool replace=false)` | RESTORE a DUMP value; **ttl in MILLISECONDS** (0=no expiry). `Reply<status>` | `co_await c.restore("k",blob,0);` |
| `scan` | `auto scan(long long cursor, const std::string& pattern="*", long long count=10)` | One MATCH/COUNT iteration → `scan<>{cursor,items}`. **Callback-only** `scan(Func&&, pattern)` auto-iterates whole keyspace then fires once; started from a temporary view (`c.retrying().scan(f, p)`) it keeps the view. `Reply<qb::redis::scan<>>` | `auto s = co_await c.scan(0);` |
| `touch` | `template<class...Keys> auto touch(Keys&&...keys)` | Update last-access; count touched. `Reply<long long>` | `co_await c.touch("a","b");` |
| `ttl` | `auto ttl(const std::string& key)` | Remaining TTL in **SECONDS** as plain `long long`. `Reply<long long>` | `co_await c.ttl("k");` |
| `type` | `auto type(const std::string& key)` | Value type name ("string","list"...). `Reply<std::string>` | `co_await c.type("k");` |
| `unlink` | `template<class...Keys> auto unlink(Keys&&...keys)` | Non-blocking async delete; count removed. `Reply<long long>` | `co_await c.unlink("a");` |
| `wait` | `auto wait(long long num_slaves, long long timeout); auto wait(long long num_slaves, const std::chrono::milliseconds& ttl={0})` | WAIT replica acks; **timeout MILLISECONDS** (0=forever). `Reply<long long>` | `co_await c.wait(1,100);` |
| `copyKey` | `auto copyKey(source, destination, std::optional<long long> db=nullopt, bool replace=false)` | COPY (named to avoid `std::copy` clash). `Reply<bool>` | `co_await c.copyKey("a","b");` |
| `expiretime` | `auto expiretime(const std::string& key)` | Absolute expiry UNIX **SECONDS** as `long long`. `Reply<long long>` | `co_await c.expiretime("k");` |
| `pexpiretime` | `auto pexpiretime(const std::string& key)` | Absolute expiry UNIX **MILLISECONDS** as `long long`. `Reply<long long>` | `co_await c.pexpiretime("k");` |
| `migrate` | `auto migrate(host, int port, key, long long db, long long timeout, bool copy=false, bool replace=false, std::optional<std::string> auth=nullopt)` | MIGRATE a key; **timeout MILLISECONDS**. `Reply<status>` | `co_await c.migrate("h",6379,"k",0,1000);` |
| `objectEncoding` | `auto objectEncoding(const std::string& key)` | OBJECT ENCODING; `nullopt` if absent. `Reply<std::optional<std::string>>` | `co_await c.objectEncoding("k");` |
| `objectFreq` | `auto objectFreq(const std::string& key)` | OBJECT FREQ (LFU policy). `Reply<std::optional<long long>>` | `co_await c.objectFreq("k");` |
| `objectIdletime` | `auto objectIdletime(const std::string& key)` | OBJECT IDLETIME — idle **SECONDS**. `Reply<std::optional<long long>>` | `co_await c.objectIdletime("k");` |
| `objectRefcount` | `auto objectRefcount(const std::string& key)` | OBJECT REFCOUNT. `Reply<std::optional<long long>>` | `co_await c.objectRefcount("k");` |
| `sortKey` / `sortKeyStore` / `sortKeyRo` | `auto sortKey(key, const std::vector<std::string>& options={}); auto sortKeyStore(key, destination, options={}); auto sortKeyRo(key, options={})` | SORT family (named to avoid `std::sort` clash). `sortKey`→`vector<string>`; `sortKeyStore`→`long long` count; `sortKeyRo`→SORT_RO. options carry BY/LIMIT/GET/ASC\|DESC/ALPHA verbatim. Elements are strings: a `GET` of a missing key answers nil, which fails the `Reply` (never `""`) — use `sortKeyGet`. | `co_await c.sortKey("mylist");` |
| `sortKeyGet` / `sortKeyRoGet` | `auto sortKeyGet(key, const std::vector<std::string>& get_patterns, const std::vector<std::string>& options={}); auto sortKeyRoGet(key, get_patterns, options={})` | SORT / SORT_RO with one `GET <pattern>` per pattern after the options (`#` = the element). `Reply<std::vector<std::optional<std::string>>>`: one entry per pattern per sorted element, in pattern order; `nullopt` where the referenced key is missing, distinct from `""`. | `co_await c.sortKeyGet("l",{"#","w_*"});` |
| `waitaof` | `auto waitaof(long long num_local, long long num_replicas, long long timeout)` | WAITAOF — AOF fsync local+replicas; **timeout MILLISECONDS**. `Reply<std::vector<long long>>` (the two fsync counts) | `co_await c.waitaof(1,0,1000);` |

> **EXPIRE-seconds / PEXPIRE-ms in keys:** `expire`/`expireat`/`expiretime` = SECONDS; `pexpire`/`pexpireat`/`pexpiretime`/`restore` ttl/`wait`/`migrate`/`waitaof` = MILLISECONDS. Reply TTLs (`ttl`,`pttl`,`expiretime`,`pexpiretime`) are plain `long long`.

---

## Bitmap commands — `bitmap_commands<Derived>`
`bitmap_commands.h:37`. Operate on strings as bit arrays.

| Command | Signature (coro) | Purpose / reply | Usage |
|---|---|---|---|
| `bitcount` | `auto bitcount(const std::string& key, long long start=0, long long end=-1)` | BITCOUNT over byte range (neg from end). `Reply<long long>` | `co_await c.bitcount("k");` |
| `bitfield` / `bitfieldRo` | `auto bitfield(key, const std::vector<std::string>& operations); auto bitfieldRo(key, operations)` | BITFIELD (rw, raw token ops) / BITFIELD_RO (GET-only). `Reply<std::vector<std::optional<long long>>>` | `co_await c.bitfield("k",{"GET","u8","0"});` |
| `bitop` | `auto bitop(const std::string& operation, const std::string& destkey, const std::vector<std::string>& keys)` | BITOP AND/OR/XOR/NOT (operation as **raw string**, not the `BitOp` enum). `Reply<long long>` (result length bytes) | `co_await c.bitop("AND","d",{"a","b"});` |
| `bitpos` | `auto bitpos(const std::string& key, bool bit, std::optional<long long> start=nullopt, std::optional<long long> end=nullopt)` | First position of bit 0/1; -1 if none. `start`/`end` are byte offsets emitted only when supplied (a lone `end` is never sent) — omitting `end` selects the open-ended clear-bit search into the string's zero-padding. `Reply<long long>` | `co_await c.bitpos("k",true);` |
| `getbit` / `setbit` | `auto getbit(key, long long offset); auto setbit(key, long long offset, bool value)` | GETBIT → bit; SETBIT returns the **original** bit. `Reply<long long>` | `co_await c.setbit("k",7,true);` |

---

## Hash commands — `hash_commands<Derived>`
`hash_commands.h:41`.

| Command | Signature (coro) | Purpose / reply | Usage |
|---|---|---|---|
| `hdel` | `template<class...Fields> auto hdel(const std::string& key, Fields&&...fields)` | Delete fields; count removed. `Reply<long long>` | `co_await c.hdel("h","f");` |
| `hexists` | `auto hexists(const std::string& key, const std::string& field)` | Field existence. `Reply<bool>` | `co_await c.hexists("h","f");` |
| `hget` | `auto hget(const std::string& key, const std::string& field)` | Single field; `nullopt` if absent. `Reply<std::optional<std::string>>` | `co_await c.hget("h","f");` |
| `hgetall` | `auto hgetall(const std::string& key)` | All pairs. `Reply<qb::unordered_map<std::string,std::string>>` | `co_await c.hgetall("h");` |
| `hincrby` / `hincrbyfloat` | `auto hincrby(key, field, long long increment)` (`hincrbyfloat`→`double`) | Increment field; new value. `Reply<long long>` / `Reply<double>` | `co_await c.hincrby("h","f",1);` |
| `hkeys` / `hvals` | `auto hkeys(const std::string& key)` (`hvals` similar) | Field names / values. `Reply<std::vector<std::string>>` | `co_await c.hkeys("h");` |
| `hlen` / `hstrlen` | `auto hlen(const std::string& key)` (`hstrlen(key,field)`) | Field count / one field's byte length. `Reply<long long>` | `co_await c.hlen("h");` |
| `hmget` | `template<class...Fields> auto hmget(const std::string& key, Fields&&...fields)` | Multiple values; per-field `nullopt`, positional. `Reply<std::vector<std::optional<std::string>>>` | `co_await c.hmget("h","a","b");` |
| `hmset` | `template<class...FieldValues> auto hmset(const std::string& key, FieldValues&&...field_values)` | Set multiple pairs (emits HMSET). `Reply<status>` | `co_await c.hmset("h","a","1","b","2");` |
| `hset` | `auto hset(key, field, val); auto hset(key, const std::pair<std::string,std::string>& item)` | Set one field; number of NEW fields. `Reply<long long>` | `co_await c.hset("h","f","v");` |
| `hsetnx` | `auto hsetnx(key, field, val); auto hsetnx(key, const std::pair<...>& item)` | Set field if absent. `Reply<bool>` | `co_await c.hsetnx("h","f","v");` |
| `hscan` | `template<class Out=qb::unordered_map<std::string,std::string>> auto hscan(key, long long cursor, pattern="*", long long count=10)` | Cursor scan, output container `Out` propagated into the page. Callback-only no-cursor overload auto-iterates into the same `Out` and requires owning elements; nested standard wrappers of `std::string_view` are rejected. `Reply<qb::redis::scan<Out>>` | `co_await c.hscan("h",0);` |
| `hvals` (fan-out) | `template<class Func> Derived& hvals(Func&&, std::vector<std::string> keys)` | **Callback-only**: HVALS across many hashes (concatenated); `ok()` AND-folded. No coroutine form. | `c.hvals(cb,std::vector<std::string>{"h1","h2"});` |

---

## List commands — `list_commands<Derived>`
`list_commands.h:37`.

| Command | Signature (coro) | Purpose / reply | Usage |
|---|---|---|---|
| `llen` | `auto llen(const std::string& key)` | Length. `Reply<long long>` | `co_await c.llen("l");` |
| `lpush` / `lpushx` / `rpush` / `rpushx` | `template<class...Args> auto lpush(const std::string& key, Args&&...args)` | Variadic push head/tail (`x`=only if exists). `Reply<long long>` (new length) | `co_await c.lpush("l","a","b");` |
| `lpop` / `rpop` | `auto lpop(key, long long count); auto lpop(key)` | Count form → `vector<string>`, empty for a missing key (Redis nil, kept in `raw()`); one-arg → `optional<string>`. | `co_await c.lpop("l");` |
| `blpop` / `brpop` | `auto blpop(const std::vector<std::string>& keys, long long timeout=0); auto blpop(keys, const std::chrono::seconds& timeout)` | Blocking pop; **timeout SECONDS** (0=forever; the callback form has no default). `Reply<std::optional<std::pair<std::string,std::string>>>` | `co_await c.blpop({"l"},5);` |
| `lindex` | `auto lindex(const std::string& key, long long index)` | Element at index (-1=last). `Reply<std::optional<std::string>>` | `co_await c.lindex("l",0);` |
| `linsert` | `auto linsert(key, InsertPosition position, const std::string& pivot, const std::string& val)` | Insert before/after pivot (`InsertPosition` BEFORE/AFTER). `Reply<long long>` | `co_await c.linsert("l",InsertPosition::BEFORE,"p","v");` |
| `lrange` | `auto lrange(const std::string& key, long long start, long long stop)` | Range by index (inclusive, neg-from-end). `Reply<std::vector<std::string>>` | `co_await c.lrange("l",0,-1);` |
| `lrem` | `auto lrem(const std::string& key, long long count, const std::string& val)` | `count > 0`: remove up to `count` matches from head; `count < 0`: up to `-count` from tail; `count == 0`: all matches. `Reply<long long>` | `co_await c.lrem("l",-1,"v");` |
| `lset` / `ltrim` | `auto lset(key, long long index, val)` (`ltrim(key,start,stop)`) | Set element / trim. `Reply<status>` | `co_await c.lset("l",0,"v");` |
| `rpoplpush` | `auto rpoplpush(const std::string& source, const std::string& destination)` | Pop tail of source → head of dest. `Reply<std::optional<std::string>>` | `co_await c.rpoplpush("a","b");` |
| `lmove` / `blmove` | `auto lmove(source, destination, ListPosition wherefrom, ListPosition whereto)` (`blmove` adds `long long` SECONDS timeout) | Atomic move (`ListPosition` LEFT/RIGHT). `Reply<std::optional<std::string>>` | `co_await c.lmove("a","b",ListPosition::LEFT,ListPosition::RIGHT);` |
| `lmpop` / `blmpop` | `auto lmpop(const std::vector<std::string>& keys, ListPosition position, long long count=1)` (`blmpop` inserts `long long` SECONDS timeout before count) | Pop from first non-empty list. `Reply<std::optional<std::pair<std::string,std::vector<std::string>>>>` | `co_await c.lmpop({"a","b"},ListPosition::LEFT);` |
| `brpoplpush` | `auto brpoplpush(source, destination, long long timeout)` | Deprecated (use `blmove`); **timeout SECONDS**. `Reply<std::optional<std::string>>` | `co_await c.brpoplpush("a","b",5);` |
| `lpos` | `auto lpos(key, element, std::optional<long long> rank=nullopt, count=nullopt, maxlen=nullopt)` | Positions of element; empty vector if none. `Reply<std::vector<long long>>` | `co_await c.lpos("l","x");` |

---

## Set commands — `set_commands<Derived>`
`set_commands.h:38`.

| Command | Signature (coro) | Purpose / reply | Usage |
|---|---|---|---|
| `sadd` / `srem` | `template<class...Members> auto sadd(const std::string& key, Members&&...members)` | Add / remove members; count. `Reply<long long>` | `co_await c.sadd("s","a","b");` |
| `scard` | `auto scard(const std::string& key)` | Cardinality. `Reply<long long>` | `co_await c.scard("s");` |
| `sdiff` / `sinter` / `sunion` | `auto sdiff(const std::vector<std::string>& keys)` | Set diff/inter/union. `Reply<std::vector<std::string>>` | `co_await c.sdiff({"a","b"});` |
| `sdiffstore` / `sinterstore` / `sunionstore` | `auto sdiffstore(const std::string& destination, const std::vector<std::string>& keys)` | Store result; result size. `Reply<long long>` | `co_await c.sdiffstore("d",{"a","b"});` |
| `sintercard` | `auto sintercard(const std::vector<std::string>& keys, std::optional<long long> limit=nullopt)` | Intersection cardinality with LIMIT. `Reply<long long>` | `co_await c.sintercard({"a","b"});` |
| `sismember` | `auto sismember(const std::string& key, const std::string& member)` | Membership. `Reply<bool>` | `co_await c.sismember("s","m");` |
| `smismember` | `template<class...Members> auto smismember(const std::string& key, Members&&...members)` | Multi-membership. `Reply<std::vector<bool>>` | `co_await c.smismember("s","a","b");` |
| `smembers` | `auto smembers(const std::string& key)` | All members. `Reply<qb::unordered_set<std::string>>` | `co_await c.smembers("s");` |
| `smove` | `auto smove(const std::string& source, const std::string& destination, const std::string& member)` | Move member; true if moved. `Reply<bool>` | `co_await c.smove("a","b","m");` |
| `spop` / `srandmember` | `auto spop(key); auto spop(key, long long count)` | Pop (removes) / random (keeps); single→`optional`, count→`vector`. | `co_await c.spop("s");` |
| `sscan` | `auto sscan(key, long long cursor, pattern="*", long long count=10)` | Cursor scan → `scan<>`. Callback-only no-cursor overload auto-iterates. `Reply<scan<>>` | `co_await c.sscan("s",0);` |

---

## Sorted set commands — `sorted_set_commands<Derived>`
`sorted_set_commands.h:40`. Members are `qb::redis::score_member` (`{double score, std::string member}`).

| Command | Signature (coro) | Purpose / reply | Usage |
|---|---|---|---|
| `bzpopmax` / `bzpopmin` | `auto bzpopmax(const std::vector<std::string>& keys, long long timeout); auto bzpopmax(keys, const std::chrono::seconds& timeout={0})` | Blocking pop highest/lowest; **timeout SECONDS** (0=forever). `Reply<std::optional<std::tuple<std::string,std::string,double>>>` (key,member,score) | `co_await c.bzpopmax({"z"},5);` |
| `zadd` | `auto zadd(key, const std::vector<score_member>& members, UpdateType type=ALWAYS, bool changed=false)` | Add/update; `UpdateType`→NX/XX; `changed`→CH. `Reply<long long>` | `co_await c.zadd("z",{{1.0,"a"}});` |
| `zcard` | `auto zcard(const std::string& key)` | Member count. `Reply<long long>` | `co_await c.zcard("z");` |
| `zcount` / `zlexcount` | `template<class Interval> auto zcount(const std::string& key, const Interval& interval)` | Count in score / lex interval (`Interval` exposes `lower()`/`upper()`). `Reply<long long>` | `co_await c.zcount("z",score_interval{...});` |
| `zincrby` | `auto zincrby(const std::string& key, double increment, const std::string& member)` | Increment score; new score. `Reply<double>` | `co_await c.zincrby("z",2.0,"a");` |
| `zunionstore` / `zinterstore` | `auto zunionstore(destination, keys, const std::vector<double>& weights={}, Aggregation type=SUM)` | Store union/inter with weights + `Aggregation`. `Reply<long long>` | `co_await c.zunionstore("d",{"a","b"});` |
| `zinter` / `zinterWithScores` / `zdiff` / `zdiffWithScores` | `auto zinter(keys, weights={}, Aggregation=SUM)` | Non-storing; plain → `vector<string>`, WithScores → `vector<score_member>`. | `co_await c.zinter({"a","b"});` |
| `zdiffstore` | `auto zdiffstore(destination, keys)` | Store diff. `Reply<long long>` | `co_await c.zdiffstore("d",{"a","b"});` |
| `zintercard` | `auto zintercard(const std::vector<std::string>& keys, std::optional<long long> limit=nullopt)` | Intersection cardinality with LIMIT. `Reply<long long>` | `co_await c.zintercard({"a","b"});` |
| `zpopmax` / `zpopmin` | `auto zpopmax(const std::string& key, long long count=1)` | Pop highest/lowest. `Reply<std::vector<score_member>>` | `co_await c.zpopmax("z");` |
| `zrange` / `zrevrange` | `auto zrange(const std::string& key, long long start, long long stop)` | Index range (always WITHSCORES). `Reply<std::vector<score_member>>` | `co_await c.zrange("z",0,-1);` |
| `zrangebylex` / `zrevrangebylex` | `template<class Interval> auto zrangebylex(key, Interval const& interval, const LimitOptions& opts={})` | Lex range (no scores); `LimitOptions{offset,count}`. `Reply<std::vector<std::string>>` | `co_await c.zrangebylex("z",lex_interval{...});` |
| `zrangebyscore` / `zrevrangebyscore` | `template<class Interval> auto zrangebyscore(key, Interval const& interval, const LimitOptions& opts={})` | Score range, WITHSCORES. `Reply<std::vector<score_member>>` | `co_await c.zrangebyscore("z",score_interval{...});` |
| `zrangestore` | `auto zrangestore(dst, src, min, max, const std::vector<std::string>& options={})` | Store computed range (min/max/options raw strings). `Reply<long long>` | `co_await c.zrangestore("d","s","0","-1");` |
| `zrank` / `zrevrank` | `auto zrank(const std::string& key, const std::string& member)` | 0-based rank; `nullopt` if absent. `Reply<std::optional<long long>>` | `co_await c.zrank("z","a");` |
| `zrem` | `auto zrem(const std::string& key, const std::vector<std::string>& members)` | Remove members; count. `Reply<long long>` | `co_await c.zrem("z",{"a"});` |
| `zremrangebyrank` / `zremrangebylex` / `zremrangebyscore` | `auto zremrangebyrank(key, long long start, long long stop)` (lex/score take `Interval`) | Remove by range; count removed. `Reply<long long>` | `co_await c.zremrangebyrank("z",0,1);` |
| `zmpop` / `bzmpop` | `auto zmpop(const std::vector<std::string>& keys, const std::string& min_or_max, long long count=1)` (`bzmpop` inserts `long long` SECONDS timeout before min_or_max) | Pop from first non-empty zset (min_or_max raw "MIN"/"MAX"). `Reply<std::optional<std::pair<std::string,std::vector<score_member>>>>` | `co_await c.zmpop({"z"},"MIN");` |
| `zmscore` / `zscore` | `auto zmscore(const std::string& key, const std::vector<std::string>& members)` (`zscore` single) | Scores; per-member `nullopt`. `Reply<std::vector<std::optional<double>>>` / `Reply<std::optional<double>>` | `co_await c.zscore("z","a");` |
| `zrandmember` / `zrandmemberCount` / `zrandmemberWithScores` | `auto zrandmember(key); auto zrandmemberCount(key, long long count); auto zrandmemberWithScores(key, long long count)` | Random member: `optional`, vector, or `vector<score_member>`. (camelCase names.) | `co_await c.zrandmember("z");` |
| `zscan` | `auto zscan(key, long long cursor, pattern="*", long long count=10)` | Cursor scan → member→score map. Callback-only no-cursor overload auto-iterates. `Reply<scan<qb::unordered_map<std::string,double>>>` | `co_await c.zscan("z",0);` |

---

## Stream commands — `stream_commands<Derived>`
`stream_commands.h:37`. Stream block timeouts (`block`/`min_idle_time`) are raw `long long` **milliseconds**.

| Command | Signature (coro) | Purpose / reply | Usage |
|---|---|---|---|
| `xadd` | `auto xadd(key, const std::vector<std::pair<std::string,std::string>>& entries, const std::optional<std::string>& id=nullopt)` | Append entry; wire id defaults to `*` (auto). `Reply<stream_id>` | `co_await c.xadd("s",{{"f","v"}});` |
| `xlen` | `auto xlen(const std::string& key)` | Entry count. `Reply<long long>` | `co_await c.xlen("s");` |
| `xdel` | `template<class...Ids> auto xdel(const std::string& key, Ids&&...ids)` | Delete entries; count. `Reply<long long>` | `co_await c.xdel("s","1-0");` |
| `xgroup_create` | `auto xgroup_create(key, group, id, bool mkstream=false)` | XGROUP CREATE (+MKSTREAM). `Reply<status>` | `co_await c.xgroup_create("s","g","$",true);` |
| `xgroup_destroy` | `auto xgroup_destroy(const std::string& key, const std::string& group)` | XGROUP DESTROY. `Reply<long long>` | `co_await c.xgroup_destroy("s","g");` |
| `xgroup_delconsumer` | `auto xgroup_delconsumer(key, group, consumer)` | DELCONSUMER; pending-deleted count. `Reply<long long>` | `co_await c.xgroup_delconsumer("s","g","c");` |
| `xgroupSetid` | `auto xgroupSetid(key, group, id, std::optional<long long> entries_read=nullopt)` | XGROUP SETID (+ENTRIESREAD). `Reply<status>` (camelCase) | `co_await c.xgroupSetid("s","g","0");` |
| `xgroupCreateconsumer` | `auto xgroupCreateconsumer(key, group, consumer)` | CREATECONSUMER. `Reply<bool>` (camelCase) | `co_await c.xgroupCreateconsumer("s","g","c");` |
| `xack` | `template<class...Ids> auto xack(key, group, Ids&&...ids)` | Acked count. `Reply<long long>` | `co_await c.xack("s","g","1-0");` |
| `xtrim` | `auto xtrim(key, long long maxlen, bool approximate=false)` | XTRIM MAXLEN (`~`/`=`); deleted count. `Reply<long long>` | `co_await c.xtrim("s",1000);` |
| `xread` | `auto xread(key, id, std::optional<long long> count=nullopt, std::optional<long long> block=nullopt); auto xread(const std::vector<std::string>& keys, const std::vector<std::string>& ids, count=nullopt, block=nullopt)` | XREAD; multi-stream throws `std::invalid_argument` if sizes mismatch. **block = ms.** `Reply<qb::json>` | `co_await c.xread("s","0");` |
| `xreadgroup` | `auto xreadgroup(key, group, consumer, id, count=nullopt, block=nullopt)` (+ multi-stream `keys`/`ids` overload) | XREADGROUP. **block = ms.** `Reply<qb::json>` | `co_await c.xreadgroup("s","g","c",">");` |
| `xrange` / `xrevrange` | `auto xrange(key, start, end, std::optional<long long> count=nullopt)` (`xrevrange(key, end, start, ...)`) | Range forward / reverse (note arg order). `Reply<stream_entry_list>` | `co_await c.xrange("s","-","+");` |
| `xpending` | `auto xpending(key, group, start="-", end="+", long long count=10, const std::optional<std::string>& consumer=nullopt)` | XPENDING extended. `Reply<qb::json>` | `co_await c.xpending("s","g");` |
| `xclaim` | `auto xclaim(key, group, consumer, long long min_idle_time, const std::vector<std::string>& ids, const std::vector<std::string>& options={})` | XCLAIM with fields; **min_idle_time = ms**. `Reply<stream_entry_list>`; rejects `JUSTID` locally before sending. | `co_await c.xclaim("s","g","c",0,{"1-0"});` |
| `xclaim_justid` | `auto xclaim_justid(key, group, consumer, long long min_idle_time, const std::vector<std::string>& ids, const std::vector<std::string>& options={})` | XCLAIM with `JUSTID` appended; returns `Reply<std::vector<std::string>>` (ID strings only). Other options pass through; duplicate `JUSTID` fails locally. Callback overload takes `Reply<std::vector<std::string>>&&`. | `co_await c.xclaim_justid("s","g","c",0,{"1-0"});` |
| `xautoclaim` | `auto xautoclaim(key, group, consumer, long long min_idle_time, start, count=nullopt, bool justid=false)` | XAUTOCLAIM; **min_idle_time = ms**; +JUSTID. `Reply<qb::json>` | `co_await c.xautoclaim("s","g","c",0,"0-0");` |
| `xinfo_stream` / `xinfo_groups` / `xinfo_consumers` / `xinfo_help` | `auto xinfo_stream(const std::string& key)` (etc.) | XINFO subcommands. `Reply<qb::json>` | `co_await c.xinfo_stream("s");` |

`parse_stream_id` (`stream_commands.h:96`) · `static stream_id parse_stream_id(const std::string&)` — parses unsigned `ts-seq` components across the full `uint64_t` range; a missing dash yields `{0,0}`, while an invalid component becomes zero independently. It does not signal errors; use typed replies when validity matters.

---

## Geo commands — `geo_commands<Derived>`
`geo_commands.h:35`. Distance unit is `qb::redis::GeoUnit` (M/KM/MI/FT), default M.

| Command | Signature (coro) | Purpose / reply | Usage |
|---|---|---|---|
| `geoadd` | `template<class...Members> auto geoadd(const std::string& key, Members&&...members)` | Add (lon,lat,name) triplets; count added. `Reply<long long>` | `co_await c.geoadd("g",13.0,52.0,"berlin");` |
| `geodist` | `auto geodist(key, member1, member2, GeoUnit unit=GeoUnit::M)` | Distance; `nullopt` if a member absent. `Reply<std::optional<double>>` | `co_await c.geodist("g","a","b",GeoUnit::KM);` |
| `geohash` | `template<class...Members> auto geohash(const std::string& key, Members&&...members)` | Geohash per member; `nullopt` if absent. `Reply<std::vector<std::optional<std::string>>>` | `co_await c.geohash("g","a");` |
| `geopos` | `template<class...Members> auto geopos(const std::string& key, Members&&...members)` | Coordinates per member. `Reply<std::vector<std::optional<geo_pos>>>` | `co_await c.geopos("g","a");` |
| `georadius` | `auto georadius(key, double longitude, double latitude, double radius, GeoUnit unit=GeoUnit::M, const std::vector<std::string>& options={})` | Radius search by lon/lat; options carry WITHCOORD/WITHDIST/COUNT/SORT raw. `Reply<std::vector<std::string>>` | `co_await c.georadius("g",13.0,52.0,100,GeoUnit::KM);` |
| `georadiusbymember` | `auto georadiusbymember(key, member, double radius, GeoUnit unit=GeoUnit::M, options={})` | Radius search around member. `Reply<std::vector<std::string>>` | `co_await c.georadiusbymember("g","berlin",100,GeoUnit::KM);` |
| `geosearch` | `auto geosearch(key, member, double radius, GeoUnit unit=GeoUnit::M, options={})` | GEOSEARCH; this binding only supports FROMMEMBER + BYRADIUS. `Reply<std::vector<std::string>>` | `co_await c.geosearch("g","berlin",100,GeoUnit::KM);` |

---

## HyperLogLog commands — `hyperloglog_commands<Derived>`
`hyperloglog_commands.h:40`.

| Command | Signature (coro) | Purpose / reply | Usage |
|---|---|---|---|
| `pfadd` | `template<class...Elements> auto pfadd(const std::string& key, Elements&&...elements)` | Add; true if cardinality estimate changed. `Reply<bool>` | `co_await c.pfadd("hll","a","b");` |
| `pfcount` | `template<class...Keys> auto pfcount(Keys&&...keys)` | Estimated cardinality over keys (no leading key param). `Reply<long long>` | `co_await c.pfcount("hll");` |
| `pfmerge` | `template<class...Keys> auto pfmerge(const std::string& destination, Keys&&...keys)` | Merge source keys into destination. `Reply<status>` | `co_await c.pfmerge("d","a","b");` |

---

## Publish/Subscribe

### Publish — `publish_commands<Derived>`
`publish_commands.h:38`.

| Command | Signature (coro) | Purpose / reply | Usage |
|---|---|---|---|
| `publish` | `auto publish(const std::string& channel, const std::string& message)` | PUBLISH; number of subscribers that received it. `Reply<long long>` | `co_await c.publish("ch","msg");` |
| `spublish` (`publish_commands.h:91`) | `auto spublish(const std::string& channel, const std::string& message)` | SPUBLISH, sharded pub/sub (Redis 7+, Huly QB-127): reaches the channel's SSUBSCRIBE subscribers; number that received it. On a cluster send it to the node that owns the channel's slot (no redirect followed). `Reply<long long>` | `co_await c.spublish("orders:{7}","msg");` |

### Subscription — `subscription_commands<Derived>`
`subscription_commands.h:41`. Used by the **consumer** classes, not the data client. Every method has coro + callback forms; all yield `Reply<qb::redis::subscription>` (`{std::optional<std::string> channel, long long num}`).

| Command | Signature (coro) | Purpose / reply | Usage |
|---|---|---|---|
| `subscribe` | `auto subscribe(const std::string& channel); auto subscribe(const std::vector<std::string>& channels)` | SUBSCRIBE one/many channels. `Reply<subscription>` | `co_await consumer.subscribe("news");` |
| `unsubscribe` | `auto unsubscribe(const std::string& channel=""); auto unsubscribe(const std::vector<std::string>& channels)` | UNSUBSCRIBE (empty = all). `Reply<subscription>` | `co_await consumer.unsubscribe("news");` |
| `psubscribe` | `auto psubscribe(const std::string& pattern); auto psubscribe(const std::vector<std::string>& patterns)` | PSUBSCRIBE pattern(s). `Reply<subscription>` | `co_await consumer.psubscribe("news.*");` |
| `punsubscribe` | `auto punsubscribe(const std::string& pattern=""); auto punsubscribe(const std::vector<std::string>& patterns)` | PUNSUBSCRIBE (empty = all). `Reply<subscription>` | `co_await consumer.punsubscribe("news.*");` |
| `ssubscribe` (`subscription_commands.h:354`) | `auto ssubscribe(const std::string& channel); auto ssubscribe(const std::vector<std::string>& channels)` | SSUBSCRIBE shard channel(s), Redis 7+ (Huly QB-127); `num` counts shard subscriptions. Its messages (`smessage`) are delivered as `message`s. On a cluster: the node that owns the slot, and several channels in one call must share a slot. `Reply<subscription>` | `co_await consumer.ssubscribe("orders:{7}");` |
| `sunsubscribe` (`subscription_commands.h:406`) | `auto sunsubscribe(const std::string& channel=""); auto sunsubscribe(const std::vector<std::string>& channels)` | SUNSUBSCRIBE (empty = every shard channel). `Reply<subscription>` | `co_await consumer.sunsubscribe();` |

`qb::redis::subscription_kind` (`src/qbm/redis/types.h:517-521`) · `enum class : std::uint8_t { channel, pattern, shard }` -- the set a (P|S)(UN)SUBSCRIBE manages: one counting path for the three, the confirmed shard channels replayed on reconnection like the others (one SSUBSCRIBE each).

---

## Transaction commands — `transaction_commands<Derived>`
`transaction_commands.h:80`. MULTI/EXEC/DISCARD/WATCH/UNWATCH.

| Command | Signature (coro) | Purpose / reply | Usage |
|---|---|---|---|
| `multi` | `auto multi()` | MULTI — begin transaction. `Reply<status>` | `co_await c.multi();` |
| `exec` | `template<class Result> auto exec()` | EXEC — run queued commands; per-command results decoded as `Result`. `Reply<std::vector<Result>>` | `co_await c.exec<std::string>();` |
| `discard` | `auto discard()` | DISCARD — abort transaction. `Reply<status>` | `co_await c.discard();` |
| `watch` | `auto watch(const std::string& key); auto watch(const std::vector<std::string>& keys)` | WATCH key(s) for optimistic locking. `Reply<status>` | `co_await c.watch("k");` |
| `unwatch` | `auto unwatch()` | UNWATCH all. `Reply<status>` | `co_await c.unwatch();` |

> `exec<Result>()` fails as a whole when one command's reply is no `Result`, an error included, although the transaction was committed. For mixed replies use `exec<pipeline_result>()`: `Reply<std::vector<pipeline_result>>`, `ok()` whenever the server committed, one summary a command, the values in `.raw()->as_array()` at the same index. An aborted transaction is not `ok()` and its `raw()` is null-valued (`raw() && raw()->is_null()`).
>
> A `multi`, an `exec`, a `discard` or a `reset` refused within its call -- `std::bad_alloc` thrown, or its callback told before it returns -- never left: the transaction, and `is_in_multi()`, are as they were (3.4).

---

## Scripting commands — `scripting_commands<Derived>`
`scripting_commands.h:37`. Lua. `numkeys` is computed automatically from `keys.size()`.

| Command | Signature (coro) | Purpose / reply | Usage |
|---|---|---|---|
| `eval` | `template<class Ret> auto eval(const std::string& script, const std::vector<std::string>& keys={}, const std::vector<std::string>& args={})` | EVAL; caller chooses decoded `Ret`. `Reply<Ret>` | `co_await c.eval<long long>("return 1");` |
| `evalsha` | `template<class Ret> auto evalsha(const std::string& sha1, keys={}, args={})` | EVALSHA by SHA1. `Reply<Ret>` | `co_await c.evalsha<std::string>(sha);` |
| `evalRo` / `evalshaRo` | `template<class Ret> auto evalRo(script, keys={}, args={})` | Read-only variants (script may not write). `Reply<Ret>` | `co_await c.evalRo<long long>("return 1");` |
| `script_load` | `auto script_load(std::string const& script)` | SCRIPT LOAD; returns the SHA1. `Reply<std::string>` | `co_await c.script_load("return 1");` |
| `script_exists` | `template<class...Keys> auto script_exists(Keys&&...keys)` | SCRIPT EXISTS for SHA1 hashes. `Reply<std::vector<bool>>` | `co_await c.script_exists(sha);` |
| `script_flush` | `auto script_flush()` | SCRIPT FLUSH (clear cache). `Reply<status>` | `co_await c.script_flush();` |
| `script_kill` | `auto script_kill()` | SCRIPT KILL. `Reply<status>` | `co_await c.script_kill();` |
| `scriptDebug` | `auto scriptDebug(const std::string& mode)` | SCRIPT DEBUG ("YES"/"SYNC"/"NO"). `Reply<status>` (camelCase) | `co_await c.scriptDebug("NO");` |

---

## Server commands — `server_commands<Derived>`
`server_commands.h:42`.

| Command | Signature (coro) | Purpose / reply | Usage |
|---|---|---|---|
| `debug_sleep` | `auto debug_sleep(qb::duration delay)` | DEBUG SLEEP; **`qb::duration`** → double-seconds on the wire. `Reply<status>` | `co_await c.debug_sleep(500ms);` |
| `debug_object` | `auto debug_object(const std::string& key)` | DEBUG OBJECT. `Reply<std::string>` | `co_await c.debug_object("k");` |
| `debug_segfault` | `auto debug_segfault()` | DEBUG SEGFAULT (crashes server, testing). `Reply<status>` | `co_await c.debug_segfault();` |
| `client_id` | `auto client_id()` | CLIENT ID. `Reply<long long>` | `co_await c.client_id();` |
| `client_getname` / `client_setname` | `auto client_getname(); auto client_setname(const std::string& name)` | CLIENT GETNAME/SETNAME. `Reply<std::optional<std::string>>` / `Reply<status>` | `co_await c.client_setname("w1");` |
| `client_kill` | `auto client_kill(addr="", long long id=0, type="", bool skipme=true)` | CLIENT KILL (default ADDR/ID/TYPE args omitted; SKIPME always explicit yes/no); always the FILTER form, whose reply is a COUNT. `Reply<long long>` = connections killed | `co_await c.client_kill("",42);` |
| `client_pause` / `client_unpause` | `auto client_pause(long long timeout, const std::string& mode="ALL"); auto client_unpause()` | CLIENT PAUSE; **timeout = raw long long milliseconds (native, NOT qb::duration)**. `Reply<status>` | `co_await c.client_pause(100);` |
| `client_unblock` | `auto client_unblock(long long client_id, bool error=false)` | CLIENT UNBLOCK (+ERROR: the unblocked command fails with `UNBLOCKED` instead of timing out). `Reply<bool>`: `true` (`:1`) if the client was blocked and is now unblocked, `false` (`:0`) otherwise | `co_await c.client_unblock(42);` |
| `client_tracking` / `client_tracking_info` / `client_caching` / `client_getredir` / `client_no_evict` / `client_no_touch` / `client_setinfo` / `client_info` / `client_list` | `auto client_tracking(bool enabled=true)` (etc.) | CLIENT subcommands; mostly `Reply<status>`. `client_info`→`std::string`, `client_list`→`qb::json` string containing raw text, `client_tracking_info`→`qb::json` object, `client_getredir`→`long long`. | `co_await c.client_list();` |
| `client_reply` | `auto client_reply(const std::string& mode)` | `Reply<status>`; `ON` awaits Redis `+OK`. `OFF`/`SKIP` fail locally before send (no server reply exists); callback form has callback first. Raw `command()` does not track no-reply state; commands that want no reply go through `send_oneway()` (Huly QB-902). | `co_await c.client_reply("ON");` |
| `config_get` | `auto config_get(const std::string& parameter)` | CONFIG GET. `Reply<std::vector<std::pair<std::string,std::string>>>` | `co_await c.config_get("maxmemory");` |
| `config_set` / `config_resetstat` / `config_rewrite` | `auto config_set(parameter, value)` (etc.) | CONFIG SET/RESETSTAT/REWRITE. `Reply<status>` | `co_await c.config_set("maxmemory","0");` |
| `command_stats` | `auto command_stats()` | INFO commandstats. `Reply<qb::json>` object: exact native `cmdstat_*` keys map to complete text values; no counter coercion. | `co_await c.command_stats();` |
| `command_info` | `auto command_info(const std::vector<std::string>& command_names={})` | COMMAND INFO (empty = every command). `Reply<qb::json>` array, one entry per name: an object with the positions named `name`, `arity`, `flags`, `first_key`, `last_key`, `step`, `acl_categories`, `tips`, `key_specifications`, `subcommands` (same object, recursively) as far as the server sends them, native types kept; `null` for an unknown name. | `co_await c.command_info({"get"});` |
| `command_count` | `auto command_count()` | COMMAND COUNT. `Reply<long long>` | `co_await c.command_count();` |
| `command_getkeys` / `command_getkeysandflags` | `auto command_getkeys(command, const std::vector<std::string>& args)` | COMMAND GETKEYS / GETKEYSANDFLAGS. `Reply<std::vector<std::string>>` / `Reply<qb::json>` | `co_await c.command_getkeys("set",{"k","v"});` |
| `command` / `command_docs` / `command_list` | `auto command(); auto command(const std::vector<std::string>& names)` | COMMAND family. `Reply<qb::json>`; `command_list`→`std::vector<std::string>`. | `co_await c.command();` |
| `info` | `auto info(const std::string& section="")` | INFO [section] returns a `qb::json` string containing the raw report; sections and fields are not parsed. `Reply<qb::json>` | `co_await c.info("memory");` |
| `dbsize` | `auto dbsize()` | DBSIZE. `Reply<long long>` | `co_await c.dbsize();` |
| `flushall` / `flushdb` | `auto flushall(bool async=false); auto flushdb(bool async=false)` | FLUSHALL/FLUSHDB [ASYNC]. `Reply<status>` | `co_await c.flushdb();` |
| `save` / `bgsave` / `bgrewriteaof` / `lastsave` | `auto save(); auto bgsave(bool schedule=false); auto bgrewriteaof(); auto lastsave()` | Persistence. `Reply<status>`; `lastsave`→`long long` (Unix ts as plain int). | `co_await c.bgsave();` |
| `time` | `auto time()` | TIME; parses via `from_chars` → never throws out of the libev callback. `Reply<std::pair<long long,long long>>` (Unix seconds, microseconds). Callback overload yields raw `Reply<std::vector<std::string>>`. | `auto t = co_await c.time();` |
| `memory_usage` | `auto memory_usage(const std::string& key, long long samples=0)` | MEMORY USAGE [SAMPLES n]; bytes, `0` for a missing key (Redis nil, kept in `raw()`). `Reply<long long>` | `co_await c.memory_usage("k");` |
| `memory_doctor` / `memory_help` / `memory_malloc_stats` / `memory_purge` / `memory_stats` | `auto memory_doctor()` (etc.) | MEMORY subcommands. `std::string` / `std::vector<std::string>` / `status` / `qb::json`. | `co_await c.memory_stats();` |
| `slowlog_get` / `slowlog_len` / `slowlog_reset` | `auto slowlog_get(long long count=10); auto slowlog_len(); auto slowlog_reset()` | SLOWLOG family. `qb::json` / `long long` / `status`. | `co_await c.slowlog_get();` |
| `latency_latest` / `latency_history` / `latency_reset` / `latency_doctor` / `latency_graph` / `latency_histogram` | `auto latency_latest()` (etc.) | LATENCY family. `qb::json` / `long long` (reset) / `std::string` (doctor,graph). | `co_await c.latency_latest();` |
| `role` | `auto role()` | ROLE. `Reply<qb::json>` native positional arrays for every role; opaque string names and integer offsets retained. | `co_await c.role();` |
| `shutdown` | `auto shutdown(const std::string& save_option="")` | SHUTDOWN [SAVE\|NOSAVE]. `Reply<status>` | `co_await c.shutdown("NOSAVE");` |
| `slaveof` | `auto slaveof(const std::string& host, long long port)` | SLAVEOF host port. `Reply<status>` | `co_await c.slaveof("h",6379);` |
| `failover` | `auto failover(const std::vector<std::string>& options={})` | FAILOVER. `Reply<status>` | `co_await c.failover();` |
| `sync` / `psync` | `auto sync(); auto psync(const std::string& replication_id, long long offset)` | Replication (raw). `Reply<status>` | `co_await c.sync();` |
| `monitor` | `template<class Func> Redis& monitor(Func&&)` | **Callback-only** stream on a dedicated client. The callback receives `+OK`, each command line, then one failed `Reply<std::string>` when RESET/QUIT or disconnect ends the stream. Other commands fail locally while monitoring; reconnect does not replay it. | `c.monitor(cb);` |

---

## Cluster commands — `cluster_commands<Derived>`
`cluster_commands.h:35`.

| Command | Signature (coro) | Purpose / reply | Usage |
|---|---|---|---|
| `cluster_info` / `cluster_nodes` / `cluster_slots` / `cluster_shards` / `cluster_links` / `cluster_replicas` / `cluster_slaves` | `auto cluster_info()` (etc.) | Topology introspection. `Reply<qb::json>`. (`cluster_slaves` deprecated; prefer `cluster_replicas`.) | `co_await c.cluster_info();` |
| `cluster_myid` / `cluster_myshardid` | `auto cluster_myid(); auto cluster_myshardid()` | This node's id / shard id. `Reply<std::string>` | `co_await c.cluster_myid();` |
| `cluster_meet` | `auto cluster_meet(const std::string& ip, int port)` | CLUSTER MEET. `Reply<status>` | `co_await c.cluster_meet("10.0.0.2",6379);` |
| `cluster_forget` / `cluster_replicate` | `auto cluster_forget(node_id); auto cluster_replicate(node_id)` | Remove / replicate node. `Reply<status>` | `co_await c.cluster_replicate(id);` |
| `cluster_reset` | `auto cluster_reset(const std::string& mode="SOFT")` | CLUSTER RESET HARD\|SOFT. `Reply<status>` | `co_await c.cluster_reset("HARD");` |
| `cluster_failover` | `auto cluster_failover(const std::string& option="")` | CLUSTER FAILOVER [FORCE\|TAKEOVER]. `Reply<status>` | `co_await c.cluster_failover("FORCE");` |
| `cluster_saveconfig` / `cluster_bumpepoch` / `cluster_flushslots` | `auto cluster_saveconfig()` (etc.) | Config ops. `Reply<status>` | `co_await c.cluster_saveconfig();` |
| `cluster_set_config_epoch` | `auto cluster_set_config_epoch(long long epoch)` | SET-CONFIG-EPOCH. `Reply<status>` | `co_await c.cluster_set_config_epoch(1);` |
| `cluster_keyslot` / `cluster_countkeysinslot` | `auto cluster_keyslot(key); auto cluster_countkeysinslot(int slot)` | Slot of key / key count in slot. `Reply<long long>` | `co_await c.cluster_keyslot("k");` |
| `cluster_getkeysinslot` | `auto cluster_getkeysinslot(int slot, int count)` | Keys in slot. `Reply<std::vector<std::string>>` | `co_await c.cluster_getkeysinslot(0,10);` |
| `cluster_count_failure_reports` | `auto cluster_count_failure_reports(const std::string& node_id)` | Failure-report count. `Reply<long long>` | `co_await c.cluster_count_failure_reports(id);` |
| `cluster_addslots` / `cluster_delslots` | `template<class...Slots> auto cluster_addslots(Slots&&...slots)` | Variadic slot numbers. `Reply<status>` | `co_await c.cluster_addslots(0,1,2);` |
| `cluster_addslotsrange` / `cluster_delslotsrange` | `auto cluster_addslotsrange(const std::vector<std::pair<int,int>>& ranges)` | Flatten (start,end) pairs. `Reply<status>` | `co_await c.cluster_addslotsrange({{0,100}});` |
| `cluster_setslot` | `auto cluster_setslot(int slot, const std::string& subcommand, const std::string& node_id="")` | SETSLOT MIGRATING\|IMPORTING\|NODE\|STABLE [node_id]. `Reply<status>` | `co_await c.cluster_setslot(0,"STABLE");` |
| `asking` / `readonly` / `readwrite` | `auto asking(); auto readonly(); auto readwrite()` | Per-connection redirection/replica-read mode. `Reply<status>` | `co_await c.readonly();` |

---

## ACL commands — `acl_commands<Derived>`
`acl_commands.h:39`.

| Command | Signature (coro) | Purpose / reply | Usage |
|---|---|---|---|
| `acl_list` / `acl_log` / `acl_getuser` / `acl_dryrun` | `auto acl_list(); auto acl_log(std::optional<long long> count=nullopt); auto acl_getuser(username); auto acl_dryrun(username, command, const std::vector<std::string>& args={})` | Introspection. `Reply<qb::json>` | `co_await c.acl_getuser("default");` |
| `acl_cat` / `acl_users` / `acl_help` | `auto acl_cat(const std::string& category=""); auto acl_users(); auto acl_help()` | Categories / users / help. `Reply<std::vector<std::string>>` | `co_await c.acl_users();` |
| `acl_whoami` / `acl_genpass` | `auto acl_whoami(); auto acl_genpass(std::optional<long long> bits=nullopt)` | Current user / generate password. `Reply<std::string>` | `co_await c.acl_whoami();` |
| `acl_setuser` | `template<class...Args> auto acl_setuser(const std::string& username, Args&&...rules)` | SETUSER; variadic rule tokens verbatim. `Reply<status>` | `co_await c.acl_setuser("u","on",">pw","~*","+@all");` |
| `acl_deluser` | `auto acl_deluser(const std::string& username)` | DELUSER; count deleted. `Reply<long long>` | `co_await c.acl_deluser("u");` |
| `acl_load` / `acl_save` | `auto acl_load(); auto acl_save()` | Reload / persist ACLs. `Reply<status>` | `co_await c.acl_save();` |

---

## Function commands — `function_commands<Derived>`
`function_commands.h:36`. Redis Functions. `numkeys` computed from `keys.size()`.

| Command | Signature (coro) | Purpose / reply | Usage |
|---|---|---|---|
| `function_list` / `function_stats` / `function_dump` | `auto function_list(const std::optional<std::string>& library=nullopt)` (etc.) | Introspection. `Reply<qb::json>` | `co_await c.function_list();` |
| `function_load` | `template<class...Args> auto function_load(const std::string& code, Args&&...options)` | LOAD [options...] code — **options emitted BEFORE code** (pass e.g. "REPLACE"). `Reply<status>` | `co_await c.function_load(code,"REPLACE");` |
| `function_delete` | `auto function_delete(const std::string& library)` | DELETE library. `Reply<status>` | `co_await c.function_delete("mylib");` |
| `function_flush` | `auto function_flush(const std::string& mode="SYNC")` | FLUSH ASYNC\|SYNC. `Reply<status>` | `co_await c.function_flush();` |
| `function_kill` | `auto function_kill()` | KILL. `Reply<status>` | `co_await c.function_kill();` |
| `function_restore` | `auto function_restore(const std::string& payload, const std::string& policy="APPEND")` | RESTORE [APPEND\|REPLACE\|FLUSH]. `Reply<status>` | `co_await c.function_restore(blob);` |
| `function_help` | `auto function_help()` | FUNCTION HELP. `Reply<std::vector<std::string>>` | `co_await c.function_help();` |
| `fcall` / `fcallRo` | `template<class Ret> auto fcall(const std::string& name, const std::vector<std::string>& keys={}, const std::vector<std::string>& args={})` | FCALL / FCALL_RO; numkeys auto. `Reply<Ret>` | `co_await c.fcall<long long>("f",{"k"});` |

---

## Module commands — `module_commands<Derived>`
`module_commands.h:35`.

| Command | Signature (coro) | Purpose / reply | Usage |
|---|---|---|---|
| `module_list` | `auto module_list()` | MODULE LIST. `Reply<qb::json>` | `co_await c.module_list();` |
| `module_load` | `template<class...Args> auto module_load(const std::string& path, Args&&...args)` | MODULE LOAD path [args...]. `Reply<status>` | `co_await c.module_load("/p.so");` |
| `module_unload` | `auto module_unload(const std::string& name)` | MODULE UNLOAD name. `Reply<status>` | `co_await c.module_unload("mod");` |
| `module_help` | `auto module_help()` | MODULE HELP. `Reply<std::vector<std::string>>` | `co_await c.module_help();` |

---

## Reply types — `reply.h`

### `qb::redis::Reply<T>`
`reply.h:1356-1357` · `struct template`. Typed command result.

```cpp
template <typename T> struct Reply {
  bool        ok() const;  explicit operator bool() const;  // success (no Redis error)
  T&          result();    T& value();                      // parsed T
  reply_ptr&  raw();                                         // owning original parser::Value
  const parser::Map* attributes() const & noexcept;           // borrowed outermost metadata, or nullptr
  std::optional<parser::Map> attributes() && noexcept;        // of a temporary: the map itself, or nullopt
  std::string& error();                                     // owned error string (never dangling)
  template<class U> auto value_or(U&& default_value) const; // unwraps optional T
};
```

`attributes()` borrows only the outermost map; nested blocks remain in `raw()` and are not merged.
The pointer is valid while that raw value is owned, including after moving the owning reply. No state is
added to `Reply<T>`. SCAN/SSCAN and multi-key HVALS aggregates have no raw value: they retain partial
results and the first explicit failure. CONFIG GET and coroutine TIME preserve their single source raw
value and error.

| Symbol | Header / kind | Purpose |
|---|---|---|
| namespaces | | `parse`, `ParseTag`, `attribute_aware_v`, `unwrap_attributes`, `to_status`, `parse_set_reply`, `parse_scan_reply`, the type predicates, `is_array_or_push`, `get_pubsub_*`, `type_to_string`: `qb::redis::reply`. The rest: `qb::redis`. |
| `ReplyValue` | `reply.h:53` · type alias | `= parser::Value`; the native RESP reply value (variant over RESP2/RESP3 nodes). |
| `ReplyErrorType` | `reply.h:63` · enum class | `{ ERR, MOVED, ASK }` — what `error_type(reply.error())` returns: a `Reply` carries the error text only. |
| `redirection` | `reply.h:73-78` · struct | `{ ReplyErrorType kind; std::uint16_t slot; std::string host; std::uint16_t port; }` — a cluster redirection; `host` as sent: empty = the answering node's, `?` = unknown, IPv6 unbracketed (Huly QB-129). |
| `error_type` | `reply.h:85` · function | `ReplyErrorType error_type(std::string_view error) noexcept` — `MOVED` / `ASK` from the first word, else `ERR`. |
| `parse_redirection` | `reply.h:93` · function | `std::optional<redirection> parse_redirection(std::string_view error)` — empty for any other error and a malformed one (slot past 16383, port 0 or not a number, a word too many). |
| `IReply` | `reply.h:1585` · abstract class | `virtual void operator()(std::unique_ptr<ReplyValue>)=0; virtual void fail(const std::string&)`; `virtual void fail_unsent(const std::string&)` -- a command no octet of which left the client (refused, held and failed there): `fail()` unless overridden. `operator()` **takes ownership** (nullptr = disconnect). `complete()` (the one reply, then its end) and `end()` are the client's own calls. |
| `TReply<Func,T>` | `reply.h:1665-1666,1682-1707,1710-1715,1719-1752` · class template | Concrete handler: ordinary replies use `decode<false>`; a private out-of-line `dispatch_attributed` member invokes `func(decode<true>(raw))` for attributed replies. The attributed decoder unwraps before classifying the inner server error. The private ordinary decoder preserves the public parser call and exposes only its already-checked non-Attribute root precondition to the optimizer. Both decoder instantiations construct `Reply<T>` directly from the decoded `T`; each callback invocation occurs after decoding returns; nullptr→`{ok=false,error="disconnected"}`. Decoder exceptions produce a failed reply retaining the original raw value; Redis and standard exceptions copy `e.what()`, other throws use `unknown reply-decode error`. Callback throws propagate to the dispatch boundary without a second completion. |
| `is_optional_like<T>` | `reply.h:1339-1342` · trait | True for `std::optional<U>`; drives `value_or`. |
| `parse<T>` | `reply.h:375-386` (generic dispatcher) / `reply.h:356-361` (`attribute_aware_v`) / `reply.h:480` (`ParseTag<T>` overloads) · function template | Convert `parser::Value` → `T` through one `ParseTag<T>` dispatch site. A `T` whose parser is attribute-aware (`attribute_aware_v`: the module's own primitives, `qb::json` / `json_value`, the score and stream types, `std::vector<char>`) is entered directly and takes a decorated value on its own cold mismatch path (`parse_*_mismatch`, `reply.cpp:103-134`); any other `T`, a user's `ParseTag` overload included, receives the original or iteratively unwrapped value (`reply::unwrap_attributes`, `reply.cpp:68-77`), nested generic container elements included; no additional fixed depth cap. Throws `ReplyParseError`/`ProtoError` on mismatch. Missing attribute payload keeps the existing JSON-null policy; non-JSON targets reject it. |
| `ParseTag<T>` | `reply.h:230` · struct template | Empty tag for parse overload dispatch. |
| `to_status` / `parse_set_reply` / `parse_scan_reply` | `reply.h:749, :761, :672` · free fns | Extract `status`; `parse_set_reply` true iff "OK" (false, not throw, on nil); `parse_scan_reply` → new cursor (unsigned 64-bit). |
| `type predicates` | `reply.h:237-321` · noexcept free fns | `is_string/is_error/is_integer/is_nil/is_array/is_double/is_bool/is_map/is_set/is_push/is_bignum/is_status`. |
| `is_array_or_push` / `get_pubsub_element` / `get_pubsub_size` | `reply.h:289-307` · free fns | Uniform pub/sub accessors (Array in RESP2, Push in RESP3); element returns nullptr if OOB. |
| `type_to_string` | `reply.h:742` · free fn | RESP type name of a reply. |
| `put_in_pipe` / `to_redis_string` / `redis_count` | `reply.h:1324, :869-1116, :788-835, :1121-1258` · serialization | Serialize a command into a qb-io pipe; `vector<char>` is one binary bulk, absent optionals emit none, and nested containers/pairs/tuples count their emitted bulks. Floating arguments, including numeric `json_value` and `qb::json` values, use locale-independent round-trip decimal text; numeric `qb::json` integers preserve the full signed/unsigned 64-bit domain; integral and chrono `seconds`/`milliseconds` arguments retain their integer `.count()` spelling. |
| `REDIS_MAX_STRING_SIZE` / `is_valid_redis_string_size` | `reply.h:850, :859` | 512MB max serialized arg; exceeding throws `SecurityError` inside serialization, which the client turns into the command's failed `Reply` (`"String too large"`) with nothing queued or written (QB-255). |

### Error hierarchy (`reply.h`)
All derive from `qb::redis::Error : std::exception` (`reply.h:99`; `what()` valid for the exception's lifetime).
Nothing throws `ConnectionError`, `AuthError` or `TimeoutError`: those failures are a connect's `false` or a failed `Reply`.

| Class | Header | Meaning |
|---|---|---|
| `ProtoError` | `reply.h:123` | Malformed/unexpected RESP structure. |
| `ConnectionError` | `reply.h:139` | TCP connection could not be established. |
| `AuthError` | `reply.h:155` | NOAUTH / WRONGPASS. |
| `CommandError` | `reply.h:171` | Redis returned `-ERR` for a command. |
| `TimeoutError` | `reply.h:187` | A connect/command exceeded its deadline. |
| `ReplyParseError` | `reply.h:203` (: `ProtoError`) | Wrong RESP type for the requested C++ type. |
| `SecurityError` | `reply.h:852` | Serialized argument exceeds `REDIS_MAX_STRING_SIZE`. |

### Server-side reply helpers (`<qbm/redis/server_reply.h>`, which `<qbm/redis/redis.h>` does not include)
- `ServerReply<T>` (`server_reply.h:52`, +`void` specialization) — `{bool ok; T value; std::string error;}` with ref-qualified `result()`.
- `ValueExtractor` (`server_reply.h:106`) — non-throwing `std::optional`-based accessors over a **borrowed** `parser::Value` (must outlive the extractor): `as_string/as_string_view/as_integer/as_double/as_bool/as_array/as_map/as_set/is_null/is_error/raw`.
- `AsyncResult<T>` (`server_reply.h:362`, +`void` at `server_reply.h:443`) — coroutine-friendly result wrapper, one type in C++20 and in C++23 (two files of one program may hand one over, each in its mode); `is_ok()`, `has_error()`, `operator bool`, and for non-void `T`, ref-qualified `value()` and `operator->`, which throw `std::logic_error` on a failure.
  `explicit AsyncResult(T&&)` constructs a value. For exact `T=std::string`, a string means success;
  use `[[nodiscard]] static AsyncResult from_error(std::string error)` for failure (`server_reply.h:393`, `:456`).
  The factory also accepts an empty error string. Other supported payload types retain the existing
  `explicit AsyncResult(std::string&&)` error constructor; `AsyncResult<void>{}` succeeds. For `AsyncResult<void>`,
  `error() const` returns the stored failure message and throws `std::bad_optional_access` on success.
  Check `has_error()` first; an empty stored message still means failure.
- `extract_string` / `extract_integer` / `extract_string_array` / `extract_string_map` (`server_reply.h:290-337`), `extract_stream_id` / `extract_score_member` (`server_reply.h:496, :522`) — caller-side templates return `qb::expected` (no exceptions). An address of a helper needs a specialization, e.g. `&extract_integer<>`.
- Compiled `detail::extract_string_value` through `detail::extract_score_member_value` (`server_reply.h:274-280`) exchange values/errors through references, so C++20 and C++23 may mix.

---

## Domain & option types — `types.h`

| Type | Header / kind | Notes |
|---|---|---|
| `reply_ptr` | `src/qbm/redis/types.h:46` · `= std::unique_ptr<parser::Value>` | Move-only owning reply pointer. |
| `status` | `src/qbm/redis/types.h:564` · struct | Simple-string reply wrapper; `operator bool`/`ok()` true iff payload == "OK". |
| `stream_id` | `src/qbm/redis/types.h:342` · struct | Public `{long long timestamp; long long sequence;}` layout retained for 3.x source compatibility. Redis components are unsigned 64-bit bit patterns: use `timestamp_u64()` / `sequence_u64()` (`src/qbm/redis/types.h:360-367`) to read the full domain and `from_unsigned(uint64_t,uint64_t)` (`src/qbm/redis/types.h:354`) to construct high IDs. Raw signed fields may appear negative above `INT64_MAX`; `to_string()` and `<` use unsigned values. |
| `stream_entry` / `stream_entry_list` / `map_stream_entry_list` | `src/qbm/redis/types.h:386-393` | `{stream_id id; qb::unordered_map<std::string,std::string> fields;}`; list; per-stream map. |
| `score` / `score_member` | `src/qbm/redis/types.h:396-413` | `score{double value}`; `score_member{double score; std::string member}` (field order: score then member). |
| `geo_pos` / `geo_distance` | `src/qbm/redis/types.h:328-339` | `geo_pos{double longitude; double latitude}`; `geo_distance{std::string member; double distance}`. |
| `subscription` | `src/qbm/redis/types.h:553` · struct | `{std::optional<std::string> channel; long long num;}`. |
| `message` / `pmessage` | `src/qbm/redis/types.h:523-547` | `message{pattern; channel; payload; reply_ptr raw; message_kind kind = data; qb::io::gap_info gap}`, `bool is_gap() const noexcept`; `message_kind{data, gap}` (`std::uint8_t`): a gap marker has an empty channel; `pmessage : message`. |
| `scan<Out=std::vector<std::string>>` | `src/qbm/redis/types.h:622-623` · struct template | `{std::size_t cursor; Out items;}` (cursor 0 = complete). |
| `json_value` | `src/qbm/redis/types.h:472` · struct | Self-describing JSON-like variant (RedisJSON); RESP big numbers kept as strings. |
| `pipeline_result` | `src/qbm/redis/types.h:465` · struct | `{size_t size; size_t error_count; bool all_succeeded;}` — summary of one reply: how many values it holds (1 for a single value) and how many are errors. `exec<pipeline_result>()` gives one a command; the values are NOT stored (read `.raw()`). |
| `memory_info` | `src/qbm/redis/types.h:437` · struct | Parsed INFO-memory section (`size_t` fields, 0 fallback). |
| `cluster_node` | `src/qbm/redis/types.h:423` · struct | One CLUSTER NODES line parsed field-by-field. |
| `search_result` | `src/qbm/redis/types.h:416` · struct | FT.SEARCH per-document `{key; fields; values}`. |
| `error` | `src/qbm/redis/types.h:629` · struct | `{std::string what; reply_ptr raw;}`. |
| `LimitOptions` | `src/qbm/redis/types.h:318` · struct | `{long long offset=0; long long count=-1;}` (count -1 = unbounded). A **negative `offset`** on `zrangebylex`/`zrangebyscore` (and the `zrevrange*` variants) suppresses the `LIMIT` clause entirely (no triplet emitted); the default `{0,-1}` still sends `LIMIT 0 -1` (all). |

### Enums (`src/qbm/redis/types.h:53-86`)
`UpdateType{EXIST,NOT_EXIST,ALWAYS}` (→XX/NX, ALWAYS=no flag) · `InsertPosition{BEFORE,AFTER}` · `ListPosition{LEFT,RIGHT}` · `BoundType{CLOSED,OPEN,LEFT_OPEN,RIGHT_OPEN}` · `Aggregation{SUM,MIN,MAX}` · `BitOp{AND,OR,XOR,NOT}` · `GeoUnit{M,KM,MI,FT}` (default M) · `XtrimStrategy{MAXLEN,MINID}`.
`to_string(...)` overloads (`src/qbm/redis/types.h:638-649`) render `BitOp/UpdateType/Aggregation/GeoUnit/InsertPosition/ListPosition` to Redis keyword strings.

### Interval types (`src/qbm/redis/types.h:88-311`)
`UnboundedInterval<T>` / `BoundedInterval<T>` / `LeftBoundedInterval<T>` / `RightBoundedInterval<T>`; aliases `lex_interval = BoundedInterval<std::string>`, `score_interval = BoundedInterval<double>`. Each exposes `lower()`/`upper()` returning the RESP-encoded bound string (consumed by `zcount`/`zrangebyscore`/`zrangebylex`).

---

## Protocol & parser (advanced)

- `qb::protocol::redis<IO_>` (`redis.h:96-97`) · `class template : qb::io::async::AProtocol<IO_>` — native RESP2/RESP3 protocol attached to a qb-io session (CRTP). RESP3, `max_nesting_depth=64`, `max_bulk_size=512MiB`, `max_array_size=1,000,000`. `message{std::unique_ptr<parser::Value> reply}` (`redis.h:111-113`) — one parsed reply (ownership moved into `on(message)`).
- `qb::redis::detail::redis_awaiter<T,Operation>` (`redis.h:2743`) — coroutine awaiter yielding `Reply<T>`; guards resume with a `shared_ptr<bool>` so a reply arriving after the awaiter is destroyed no-ops. Its `await_suspend` records `"redis"` in the coroutine scheduler's suspension dump (`redis.h:2770-2771`). `qb::redis::detail::make_redis_awaiter<T>(Func&&)` (`redis.h:2788`) builds one from a callback op.
- `qb::redis::parser` namespace (`src/qbm/redis/parser/types.h`): `Value : ValueBase` (`src/qbm/redis/parser/types.h:455`) — variant of all 15 RESP node types (`Null/SimpleString/SimpleError/Integer/BulkString/Array/Boolean/Double/BigNumber/BulkError/VerbatimString/Map/Attribute/Set/Push`) with `is_*`/`as_*`/`to_*` helpers; `ProtocolVersion{RESP2=2,RESP3=3}` (`parser/types.h:43`); `ParseErrorCode` (`parser/types.h:50`) / `ParseError` (`parser/types.h:66`) / `ParseResult<T> = expected<T,ParseError>` (`parser/types.h:122`); `type_id::*` first-byte prefix constants (`parser/types.h:138`); `is_valid_type_prefix` / `is_resp3_type` / `is_aggregate_type`.
- `ParserConfig::strict_mode` (default `false`) applies to the one-shot `parser::parse()` only, whose input is complete: a byte left after the first value is a `PROTOCOL_ERROR`. The streaming `RespParser` never applies it — there the next bytes are the next pipelined reply.
- `RespParser::parse()` (`parser/parser.h:251`), `parse_all()` (`parser/parser.h:276`), `has_complete_value()` (`parser/parser.h:328`) and one-shot `parser::parse()` (`parser/parser.h:1526`) are templates with a default ABI discriminator for C++20 and C++23 callers. Without a deducing target type, use `auto p = &RespParser::parse<>`. A typed pointer can use `ParseResult<Value> (RespParser::*p)() = &RespParser::parse`. As in 3.3.0, `&make_parse_error<>` selects the error-code and message signature. A direct call can omit the message.
- `feed()` appends to one contiguous input run. The parser retains incomplete bytes, open aggregates and pending bulk lengths. `parse()` consumes one value on success and nothing on error. `parse_all()` consumes exactly the complete replies it returns, leaving an incomplete or invalid suffix. Only the batch sets `FAULT` on a protocol error, as in 3.3.0. After a fault `feed()` fails and `parse()` reports `PROTOCOL_ERROR`. `reset()` discards input and clears the fault.
- `has_complete_value()` returns true for a value, or for a decidable error (a fault included) that `parse()` has not returned yet. Once `parse()` has returned the error it returns false until `reset()` (`parse()` still answers the error each time it is asked), so `while (parser.has_complete_value()) parser.parse();` ends. A valid reply sets `COMPLETE`. A protocol error leaves a nonfaulted parser `READY`. Partial states identify the next length, simple value, bulk or aggregate. The const probe changes decode state, so serialize calls on each parser. Unlike the 3.3.0 scalar probe it validates numbers and saves the end or result. As in 3.3.0, a standalone status string allocation can fail on delivery by `parse()` or `parse_all()`, never on the probe.
- Each line search resumes at the first untested CR candidate from the first split. A known end serves both delivery and error construction. Integer conversion runs once. Decoding takes amortized linear work per reply with advancing reads drained after each feed. One read can validate or copy a whole line, copy a bulk, move an entire vector on growth or release a partial tree. Probes and drains leave input storage in place. `unparsed_data()` views can be invalidated by the next `feed()` or a `compact()` of held bytes. Owned data, diagnostics, frames and batch results may allocate. If decoding throws, the call's input remains buffered for retry.
- For a nonnegative wire length or count, the parser checks the configured limit, room for a bulk and its CRLF at its offset in the reply, and representability in `std::size_t`, all in `int64_t` before conversion. This prevents the 32-bit wrap possible in 3.3.0. At most 536,870,911 unread bytes fit in the 512 MiB input buffer. A bulk that cannot fit now gives `BUFFER_OVERFLOW` at the length line even where 3.3.0 waits for input. The default depth allows 64 open aggregates, as in 3.3.0.
- The initial reserve requests at most 4,096 elements or pairs, as in 3.3.0, now on the first complete slot. A full resumed vector with `s` slots requests `min(owed, max(s, min(4096, 1 + remaining / width)))` more. Include the current slot in `owed`. Divide remaining bytes by 3 per element or 6 per pair, rounding down. A read can make several requests. Doubling can add 8,192 slots in one request. Actual capacity is library-dependent.
- Both parser moves are `noexcept`. They transfer configuration, buffered input, pending decode and fault, leaving the source empty and `READY` with its configuration. Self-move preserves the state. Copies are deleted.
