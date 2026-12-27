# qbm-redis — asynchronous Redis client for the qb Actor Framework (QBAF)

> **Audience:** Adopter · **Status:** stable · **Verified-against:** qbm-redis @ qb 3.3.0 (C++20 default, C++23
> supported)

A non-blocking Redis client for the qb Actor Framework (QBAF), built on qb-io: connect, run the full command surface,
drive pub/sub, transactions, scripting, streams, and cluster operations — with the same method names for `co_await`
and callback styles, over a native RESP2/RESP3 parser with no `hiredis` dependency.

**Prerequisites:** a working qb framework checkout (see [qb/README.md](https://github.com/isndev/qb/blob/main/README.md)) and a reachable Redis
server — **See also:** [readme/README.md](./readme/README.md) (technical
index), [readme/actors.md](./readme/actors.md), [readme/connection.md](./readme/connection.md), [readme/commands_overview.md](./readme/commands_overview.md), [readme/pipeline_and_await.md](./readme/pipeline_and_await.md).

---

## A Redis actor

A client is an ordinary qb-io object: it binds to the event loop of the thread that constructs it, and inside a
`qb::Main` that thread is a `VirtualCore`. So an actor that holds one needs **no pump and no drain** — the core runs its
loop once per pass, before it dispatches your handlers, and that pass is what carries RESP bytes both ways. What the
actor owes back is one rule: **never stop returning to the loop.**

```cpp
#include <qb/actor.h>
#include <qb/main.h>
#include <qbm/redis/redis.h>
#include <memory>
#include <string>

// An event is relocated by memcpy, so its payload must be trivially RELOCATABLE:
// qb::string<N> when the value is bounded, a heap-owned handle when it is not.
struct SessionLookup : qb::Event {
    qb::string<128> key;
    explicit SessionLookup(std::string const &k) : key(k) {}
};
struct SessionValue : qb::Event {
    std::shared_ptr<std::string> value;   // null when the key is missing or the command failed
    explicit SessionValue(std::shared_ptr<std::string> v) : value(std::move(v)) {}
};

class SessionCache : public qb::Actor {
    // shared_ptr, not a plain member: a coroutine parked on a reply must be able to keep the
    // client alive even if the actor is destroyed underneath it.
    std::shared_ptr<qb::redis::tcp::client> _redis;

public:
    qb::io::async::task<bool> onInit() override {
        registerEvent<SessionLookup>(*this);
        registerEvent<qb::KillEvent>(*this);

        _redis = std::make_shared<qb::redis::tcp::client>(qb::io::uri{"tcp://127.0.0.1:6379"});
        _redis->set_command_timeout(std::chrono::seconds(5));   // bound every reply
        co_return co_await _redis->connect(std::chrono::seconds(2));
    }

    void on(SessionLookup const &ev) {
        auto              redis  = _redis;        // copy ALL of it BEFORE spawning
        std::string       key    = ev.key.c_str();
        const qb::ActorId sender = ev.getSource();

        spawn([redis, key, sender](qb::ScopedCoroContext ctx) -> qb::io::async::task<void> {
            auto reply = co_await redis->get(key);           // Reply<std::optional<std::string>>
            ctx.push_to<SessionValue>(
                sender, reply.ok() && reply.result()
                            ? std::make_shared<std::string>(*reply.result())
                            : nullptr);
        });
    }

    void on(qb::KillEvent const &) {
        if (_redis)
            _redis->disconnect();   // fails every pending reply, so nothing is left parked
        kill();
    }
};
```

Four decisions carry the whole model, and [A Redis actor](./readme/actors.md) is the page for all four:

- **`onInit()` is where you connect.** It is a coroutine, so the handshake reads as a straight line. While it is
  suspended the actor is *Activating* — the engine holds its inbound business events and replays them once init
  succeeds — so nothing is served against a half-open connection. `connect()` gives up after 3 s, one clock for the
  transport and the handshake; pass a `qb::duration` for another bound.
- **An event handler must return, so suspending work goes to `Actor::spawn`.**
- **A spawned coroutine may not touch the actor's client after a `co_await`** — the actor, and any member of it, may
  have been destroyed while the coroutine was parked. Hence the `std::shared_ptr` the handler copies before spawning.
  What is *not* correct is one client shared between actors: the reply queue and the outbound pipe are unsynchronised,
  and sharing corrupts the FIFO ordering RESP depends on. Give each actor its own connection, or put Redis behind a
  single actor and send it events.
- **The kill handler disconnects *before* it kills**, so no coroutine is left parked on a reply that will never come.

One framework rule shows through in the event definitions: **an event payload must be trivially *relocatable*, not
merely copyable**, because the engine moves events with `memcpy` and never runs the source destructor. A by-value
`std::string` is not — on libstdc++ a short one addresses its own inline buffer — so a bounded value goes into a
`qb::string<N>` and an unbounded one behind a `std::shared_ptr` or a `std::vector`. There is no compile-time check and
there cannot be one. See [Inter-actor messaging](https://github.com/isndev/qb/blob/main/readme/4_qb_core/messaging.md).

### Pub/sub: a consume loop that ends by itself

`co_consumer::receive()` is the one awaiter in this module that behaves differently, and usefully so. It does not return
a `redis_awaiter`; it awaits a `qb::io::async::channel<message>` the consumer fills from its RESP push frames. A channel
`recv()` is still not cancellation-aware, but it *is* woken by `close()` — and the consumer closes the channel when it
goes down (`disconnect()`, or a loss no reconnection recovers) and in its own destructor. That gives a subscribe loop a
clean termination condition with no cancellation machinery at all:

```cpp
struct Broadcast : qb::Event {
    std::shared_ptr<std::string> payload;   // heap-owned: nothing points into the event
    explicit Broadcast(std::string p) : payload(std::make_shared<std::string>(std::move(p))) {}
};

class EventFanout : public qb::Actor {
    std::shared_ptr<qb::redis::tcp::co_consumer> _sub;

public:
    qb::io::async::task<bool> onInit() override {
        registerEvent<Broadcast>(*this);
        registerEvent<qb::KillEvent>(*this);

        _sub = std::make_shared<qb::redis::tcp::co_consumer>(qb::io::uri{"tcp://127.0.0.1:6379"});
        if (!co_await _sub->connect())
            co_return false;
        if (!(co_await _sub->subscribe(std::string{"events"})).ok())
            co_return false;

        auto              sub  = _sub;          // copied into the frame
        const qb::ActorId self = id();
        spawn([sub, self](qb::ScopedCoroContext ctx) -> qb::io::async::task<void> {
            // Ends when the consumer goes down (disconnect(), a loss nothing recovers) or is destroyed. The loop
            // owns copies only; a message committed before a kill() can still arrive after the actor is reaped,
            // so check the actor's scope before using ctx.
            while (auto msg = co_await sub->receive()) {
                if (ctx.cancelled())
                    break;
                ctx.push_to<Broadcast>(self, msg->payload);
            }
        });
        co_return true;
    }

    void on(Broadcast const &ev) {
        // Back on the actor's own thread, in the ordinary dispatch path.
        qb::io::cout() << "event: " << *ev.payload << '\n';
    }

    void on(qb::KillEvent const &) {
        if (_sub)
            _sub->disconnect();   // closes the channel → receive() yields nullopt → the loop ends
        kill();
    }
};
```

The `disconnect()` is load-bearing. Without it, `kill()` leaves the loop parked on `receive()` forever and the actor's
destructor runs anyway, because nothing waits for a coroutine.

### What cancellation does, and does not

Every one of the 200-plus command methods returns a `redis_awaiter`, and **it is not cancellation-aware**: it registers
no `on_cancel` hook and consults no token, so `cancel()` — and therefore `kill()` — neither wakes nor unwinds a
coroutine parked on one. It is a callback bridge carrying a `shared_ptr<bool>` that its destructor clears, so a reply
landing after the awaiter is gone is a silent no-op rather than a use-after-free.
<!-- src: qbm/redis/src/qbm/redis/redis.h:2756-2776 (the destructor clears the shared flag; await_ready false; await_suspend stores the handle and launches the operation — no token, no hook) -->

A parked command therefore ends in exactly four ways: the server replies; the link drops (`disconnect()`, a dead peer,
or the command deadline tripping) and its teardown fails **every** queued handler in order, so the `co_await`
resumes with `ok() == false`; someone destroys the coroutine frame and the late reply is dropped; or it stays parked.
The second row is the one to build on — and it is why the kill handler above disconnects first. To bound a command
explicitly inside an actor, wrap it in `ctx.cancellable(...)`, or set `set_command_timeout(...)` as the actor above
does.

---

## Two styles, one method name

Each command group is a CRTP mixin that injects two overloads per command:

- **Coroutine (awaitable):** the no-callback overload returns an awaiter that yields `Reply<T>`.
  `co_await redis.get("k")` suspends the coroutine until the reply arrives, without blocking the event loop.
- **Callback:** the overload whose first parameter is the callback. It is SFINAE-gated on
  `std::is_invocable_v<Func, Reply<T>&&>`, so the callback must be invocable with `Reply<T>&&`. It returns
  `Derived&` for chaining and is the basis of pipelining.

```cpp
// Coroutine
auto r = co_await redis.get("user:1");           // Reply<std::optional<std::string>>

// Callback (same name, callback first)
redis.get([](qb::redis::Reply<std::optional<std::string>>&& r) {
    if (r) qb::io::cout() << r.value_or(std::string{"(nil)"}) << '\n';
}, "user:1");
```

<!-- src: qbm/redis/src/qbm/redis/commands/string_commands.h:157-174, FACTBOOK.md redis-collections invariants -->

`value_or` takes a literal default — `value_or("(nil)")`, `value_or(-1)` — since 3.2; on 3.1 only a typed default
compiled (`value_or(std::string{"(nil)"})`, `value_or(-1LL)`), because the function deduced a different return type
on each branch.

### The reply FIFO, drawn

Every command appends its bytes to the outbound pipe and its handler to a FIFO, in that order, so a
reply cannot outrun its handler; the core's loop pass writes, reads and parses, and each reply frame
pops exactly one handler. A RESP3 PUSH frame pops nothing: a consumer routes it to pub/sub, the plain
client discards it, and the FIFO stays aligned.

```mermaid
sequenceDiagram
    participant A as your actor (a coroutine)
    participant C as qb::redis::tcp::client
    participant L as the core's loop pass
    participant R as Redis
    A->>C: co_await redis.get(key)
    C->>L: GET bytes on the outbound pipe, handler pushed on the FIFO
    L->>R: the pass writes the bytes
    R-->>L: reply frame (or a PUSH frame first)
    L->>C: a PUSH goes to pub/sub or is dropped, pops nothing
    L->>C: the reply pops the FIFO head
    C-->>A: Reply<std::optional<std::string>> resumes the coroutine
```

### Reply\<T\>

`Reply<T>` is the typed result wrapper. Inspect it directly:

| Member                            | Meaning                                                                                                        |
|:----------------------------------|:---------------------------------------------------------------------------------------------------------------|
| `ok()` / `explicit operator bool` | `true` when the command succeeded (no Redis error, not disconnected).                                          |
| `result()` / `value()`            | The decoded value of type `T`.                                                                                 |
| `value_or(default)`               | Returns the value, or `default` when `!ok()` — and for `std::optional<T>` results, when the optional is empty. |
| `error()`                         | The error string when `!ok()` (Redis error text, `"command timed out"`, `"disconnected"`, or `"String too large"`). |
| `raw()`                           | The owning original `parser::Value`, needed for the values behind `exec<pipeline_result>()`.                   |
| `attributes()`                    | Borrowed outermost RESP3 metadata map (`const parser::Map *`), or null; its lifetime follows the raw owner. Of a temporary reply, the map itself in a `std::optional`. |

Redis-side command errors do **not** throw; they surface as `ok() == false` with `error()` set, and so do a reply that
does not decode into `T` and a lost connection (`"disconnected"`). So does a usage fault: an argument longer than 512 MiB
throws `SecurityError` while the command is serialized, and the client turns it into that command's failed `Reply`
(`"String too large"`), leaving no handler queued and no partial frame in the outbound pipe (Huly QB-255; until 3.3 the
throw reached the caller and left both behind).
<!-- src: qbm/redis/src/qbm/redis/reply.h:1357-1482 (Reply), 1678-1679,1682-1707,1710-1715,1719-1748 (failure dispatch and decoding), 850 (the limit), 874-894 (the throw); qbm/redis/src/qbm/redis/redis.h:2049-2101 (caught where the command is serialized, the pipe rolled back) -->

### Driving the loop

You never block the qb-io thread. Reach completion one of three ways:

- **Inside a coroutine** that runs on the loop: `co_await` the command. This is the only correct form inside an actor.
- **From synchronous code** (`main`, tests, a CLI): `qb::io::async::run_sync(awaitable)` pumps one awaitable to
  completion. Call `qb::io::async::init()` once first.
- **Callback + drain:** issue callback commands, then call `redis.await()` (a non-blocking
  `listener::current.run(EVRUN_NOWAIT)` spin until no command waits for its reply, sent or held) or let your normal
  event loop tick.

`run_sync`, `run_once` and `await()` all stop the thread they run on until the work finishes. In a `main()` that thread
is yours; inside an actor it is the `VirtualCore`, and every other actor on it stops with you — silently, because
nothing in the framework diagnoses it.

<!-- src: qbm/redis/src/qbm/redis/redis.h:4044-4047 (await), qb/src/qb/io/async/coroutine/utils.h:307 (run_sync) -->

### Pipelining

Pipelining is a property of the callback API: issue multiple `command(callback, …)` calls without awaiting between them.
Each enqueues one handler and writes its bytes in order; the handler is registered **before** the bytes are sent, so a
fast reply cannot outrun its handler. Replies are matched positionally in FIFO order.

```cpp
redis.set([](qb::redis::Reply<qb::redis::status>&& r) { /* ... */ }, "a", "1");
redis.set([](qb::redis::Reply<qb::redis::status>&& r) { /* ... */ }, "b", "2");
redis.incr([](qb::redis::Reply<long long>&& r) { /* ... */ }, "counter");
redis.await();   // drains all three on the current loop
```

See [readme/pipeline_and_await.md](./readme/pipeline_and_await.md). `RedisPipeline::flush()` is unrelated to the
`FLUSHDB`/`FLUSHALL` commands.
<!-- src: qbm/redis/src/qbm/redis/redis.h:3867-3892 (command, by name or resolved), qbm/redis/src/qbm/redis/redis.h:3644-3666 (submit_: serialized, then the handler queued -- before any byte leaves), qbm/redis/src/qbm/redis/redis.h:3942-3951 (coroutine command), qbm/redis/src/qbm/redis/redis.h:4285-4289 (RedisPipeline::flush calls await, not FLUSHDB), tests/integration/connection/pipeline.cpp:453 -->

---

## Outside an actor

A self-contained executable that drives the loop itself. `qb::io::async::run_sync(...)` pumps a single awaitable to
completion on the current thread — convenient for `main()`, tests, and scripts, and a defect inside an actor.

```cpp
#include <qb/io/async.h>
#include <qbm/redis/redis.h>

int main() {
    qb::io::async::init();

    qb::redis::tcp::client redis{qb::io::uri{"tcp://localhost:6379"}};
    if (!qb::io::async::run_sync(redis.connect()))   // connect_awaiter -> bool
        return 1;

    // SET returns Reply<status>; operator bool is true on success.
    auto set_r = qb::io::async::run_sync(redis.set("greeting", "Hello Redis!"));
    if (!set_r)
        return 1;

    // GET returns Reply<std::optional<std::string>>; value_or unwraps the optional.
    auto value = qb::io::async::run_sync(redis.get("greeting")).value_or(std::string{});
    qb::io::cout() << "Retrieved: " << value << '\n';

    qb::io::async::run_sync(redis.del("greeting"));  // Reply<long long>
    return 0;
}
```

<!-- src: qbm/redis/src/qbm/redis/redis.h:2257 (connect), string_commands.h:157/536, key_commands.h:142, qb/src/qb/io/async/coroutine/utils.h:307 (run_sync) -->

Inside a coroutine you `co_await` directly. Pub/sub uses a dedicated consumer plus a separate client to publish, because
the publishing command lives only on the full client:

```cpp
#include <qb/io/async.h>
#include <qbm/redis/redis.h>

qb::io::async::task<void> chat() {
    // Subscriber: a callback consumer routes messages out-of-band.
    qb::redis::tcp::cb_consumer consumer{
        qb::io::uri{"tcp://localhost:6379"},
        [](qb::redis::message&& msg) {
            qb::io::cout() << '[' << msg.channel << "] " << msg.payload << '\n';
        }};

    consumer.with_resp3();                      // RESP3 for native push frames, on every connection
    co_await consumer.connect();
    co_await consumer.subscribe("alerts");
    co_await consumer.psubscribe("user:*:updates");

    // Publisher: a separate client (publish() is not on the consumer).
    qb::redis::tcp::client publisher{qb::io::uri{"tcp://localhost:6379"}};
    co_await publisher.connect();
    co_await publisher.publish("alerts", "Server restarted");
    co_await publisher.publish("user:42:updates", R"({"event":"login"})");
}
```

<!-- src: qbm/redis/src/qbm/redis/redis.h:4318-4321 (consumer base), qbm/redis/src/qbm/redis/redis.h:5210-5221 (cb_consumer constructor), subscription_commands.h:63/210, publish_commands.h:58 -->

Prefer to receive sequentially? Use `co_consumer` and `co_await receive()`, which yields `std::nullopt` once the
consumer is down (`down_reason()` says why) and, across a reconnection, one gap marker (`msg->is_gap()`) where the stream
has a hole:

```cpp
qb::io::async::task<void> notifications() {
    qb::redis::tcp::co_consumer consumer{qb::io::uri{"tcp://localhost:6379"}};
    consumer.with_resp3();
    co_await consumer.connect();
    co_await consumer.subscribe("notifications");

    while (auto msg = co_await consumer.receive()) {
        if (msg->is_gap()) {   // a reconnection or a full queue: resynchronise from the source of truth
            qb::io::cout() << "gap (" << qb::io::gap_reason_name(msg->gap.reason) << ")\n";
            continue;
        }
        qb::io::cout() << "Notification: " << msg->payload << '\n';
    }
}
```

<!-- src: qbm/redis/src/qbm/redis/redis.h:5475-5489 (RedisCoroConsumer::receive), qbm/redis/src/qbm/redis/redis.h:5393-5395 (going down closes the channel), qbm/redis/src/qbm/redis/redis.h:5405-5413 (the next lifecycle's queue) -->

---

## Quickstart

One `CMakeLists.txt`, no submodule: qb and the module are fetched at the first configure, at the
same ref (they ship in lockstep; `main` is the released line, pin a `vX.Y.Z` tag in production).
This is the shape the [`qb-sample-project`](https://github.com/isndev/qb-sample-project) template
builds in CI.

```cmake
cmake_minimum_required(VERSION 3.24)
project(hello_redis CXX)
include(FetchContent)
set(QB_BUILD_TESTS OFF CACHE BOOL "" FORCE)
FetchContent_Declare(qb        GIT_REPOSITORY https://github.com/isndev/qb.git        GIT_TAG main GIT_SHALLOW TRUE)
FetchContent_Declare(qbm-redis GIT_REPOSITORY https://github.com/isndev/qbm-redis.git GIT_TAG main GIT_SHALLOW TRUE)
FetchContent_MakeAvailable(qb qbm-redis)      # qb first: the module registers itself against it
add_executable(hello_redis main.cpp)
target_link_libraries(hello_redis PRIVATE qbm::redis)
```

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release && cmake --build build && ./build/hello_redis
```

`main.cpp` can be the complete program in [Outside an actor](#outside-an-actor), which includes its own `main()`. The actor in the first section is a class fragment intended for an existing qb application. The actor engine's measurements are in
[qb's README](https://github.com/isndev/qb#measured); this module publishes no throughput figure yet.

## What this module is

`qbm-redis` speaks the Redis Serialization Protocol (RESP2 and RESP3) directly over a qb-io socket. There is no external
Redis library: the connection lifecycle, the streaming RESP parser, command serialization, reply decoding, and pub/sub
are all implemented on top of `qb::io::async`. All wire I/O is non-blocking and runs on the qb-io event loop; you reach
completion either by `co_await` or through callback overloads that the loop drains.

The public surface lives in `qb::redis` (internals in `qb::redis::detail`, the parser in `qb::redis::parser`). A single
header pulls in everything but the metrics bridge (`<qbm/redis/metrics.h>`) and the server-side reply helpers
(`<qbm/redis/server_reply.h>`):

```cpp
#include <qbm/redis/redis.h>   // brings in <qb/io/async.h> transitively
```

`qbm-redis` is a **compiled library** (sources `redis.cpp`, `reply.cpp`, `server_reply.cpp`, and `metrics.cpp`), aliased `qbm::redis`.
It is **not** header-only — link the target; including the header alone will not resolve the reply-parsing and protocol
symbols.

### How it relates to qb-core

The module depends on `qb::core` at the build level (`qb_register_module(... DEPENDS qb-core)`), which transitively
brings in `qb::io`. At the API level you use qb-io types: a client is driven by whatever thread runs `qb::io::async`.
You can use it from a plain executable that calls `qb::io::async::init()` and drives the loop yourself, or hold a client
inside a `qb::Actor` and let the actor's `VirtualCore` tick drive the same loop. The client does not require actors —
but inside `qb::Main` it is what most deployments do, which is why this page opens with it.
<!-- src: qbm/redis/CMakeLists.txt:62-74 (qb_register_module, DEPENDS qb-core), qbm/redis/src/qbm/redis/redis.h:524 (the connector is a qb-io tcp client) -->

---

## Feature overview

| Area                     | What you get                                                                                                                                                                                                                                                                                                                                                                                                                        |
|:-------------------------|:------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------|
| **Connection**           | Async connect from a URI (`tcp://host:port` or `redis://host:port` plaintext, `rediss://…` for TLS, `unix:///path`); `connect()`, `connect(uri)`, optional `qb::duration` connect timeout (default 3s); `hello(version)` to negotiate RESP2/RESP3; `select`, `swapdb`, `reset`, `quit`. The URI carries only the endpoint — credentials and DB are not parsed from it; configure them with `with_auth()` / `with_select()`, and RESP3 with `with_resp3()`: every connection runs them, reconnections included (see connection.md). |
| **TLS**                  | Available when the framework is built with `QB_HAS_SSL` (OpenSSL). Use the `qb::redis::tcp::ssl::*` aliases; `set_verify_peer(false)` disables chain + hostname verification for trusted/self-signed endpoints (set before `connect()`). Without SSL, the TCP aliases still build.                                                                                                                                                  |
| **Full command surface** | String, key, list, hash, set, sorted-set, bitmap, HyperLogLog, geo, stream, scripting, function, pub/sub, transaction, server, cluster, ACL, and module command groups — each a CRTP mixin on the client.                                                                                                                                                                                                                           |
| **Two async styles**     | Every command has a coroutine overload (`co_await redis.get(key)` yields `Reply<T>`) and a callback overload (`redis.get(cb, key)` where `cb` takes `Reply<T>&&`). Same method name, no `_async` suffix.                                                                                                                                                                                                                            |
| **Pipelining**           | Issue several callback commands without awaiting between them; replies match positionally in FIFO order. Drain with `await()` or your event loop. `tcp::pipeline` is a named wrapper.                                                                                                                                                                                                                                               |
| **One-way batches**     | `redis.send_oneway(std::move(batch))` sends a `qb::redis::oneway_batch` between `CLIENT REPLY OFF` and `ON`, in one piece, and completes at the ON's `+OK`: the server ran every command of the batch and sent none of their replies, errors included; the verbs that act past a suppressed reply are refused (readme/pipeline_and_await.md). |
| **Auto-reconnect**       | `enable_auto_reconnect(RetryPolicy{…})` reconnects with exponential backoff after a peer's loss -- never after `disconnect()` -- and replays the configured handshake (`with_resp3`, `with_auth`, `with_select`, `set_handshake`); delays and the connect timeout are `qb::duration`.                                                                                                                                                                                                                                                                                  |
| **Observability**        | `stats()`: monotonic counts of commands, errors, held work, reconnects and a consumer's stream; opt-in per-family latency histograms (`set_latency_stats(true)`, p50/p95/p99); `on_command_complete(hook)` sees every completed command -- one branch when unused (see readme/connection.md).                                                                                                                         |
| **Command retry**        | `redis.retrying()` retries read-only commands -- and idempotent writes when asked -- on a lost link the reconnection run recovers or on LOADING / BUSY / TRYAGAIN / MASTERDOWN, returning the last `Reply` once; non-idempotent writes, SET NX/XX/GET, ZADD INCR, blocking commands and MULTI are never retried (readme/error_handling.md).                                                                                           |
| **Cluster redirects**    | `redis.following_redirects(nodes)` follows `MOVED`, and `ASK` with its `ASKING`, to the node a `qb::redis::node_pool` connects on first use, at most `redirect_policy::max_redirects` times: every command is followed, a write included (a redirection means it did not run), MULTI is not; no slot map yet (readme/error_handling.md). |
| **Command deadline**     | `set_command_timeout(qb::duration)` arms a connection-health watchdog: if no reply arrives in the window for a non-blocking in-flight command, the connection is dropped (blocking commands suspend it).                                                                                                                                                                                                                            |
| **Pub/sub**              | `cb_consumer` delivers messages through a callback; `co_consumer` exposes `co_await receive()`. Publish from a separate `tcp::client`.                                                                                                                                                                                                                                                                                              |
| **Typed replies**        | `qb::redis::Reply<T>` carries `ok()` / `operator bool`, `result()` (alias `value()`), `value_or(default)`, and `error()`. Redis errors come back as `ok() == false`, not exceptions.                                                                                                                                                                                                                                                |

---

## Build and integration

`qbm-redis` is registered through the framework's module helper. Two supported modes, both giving the same target
(`qbm::redis`) and the same header spelling (`<qbm/redis/redis.h>`).

**Embedded** — add the framework, load the modules directory, then link the alias:

```cmake
add_subdirectory(qb)                                # qb-core + qb-io
qb_load_modules("${CMAKE_CURRENT_SOURCE_DIR}/qbm")  # registers qbm::redis (+ siblings)

add_executable(app main.cpp)
target_link_libraries(app PRIVATE qbm::redis)
```

**Installed** — consume a `cmake --install`ed tree. No `find_package(qb)` line is needed; the module's package config
resolves qb itself:

```cmake
find_package(qbm-redis CONFIG REQUIRED)             # find_dependency(qb) happens inside
target_link_libraries(app PRIVATE qbm::redis)
```

Headers land under `<prefix>/include/qbm/redis/...` and the CMake files under `<prefix>/lib/cmake/qbm-redis/`;
`<prefix>/include/qbm` is the installed spelling of the source tree's `qbm/` root, so the include line is identical in
both modes. `qbm-redisConfig.cmake` fails at configure time if the installed qb is a different version than the one
this module was compiled against, or disagrees with it about `QB_HAS_SSL`.

<!-- src: qbm/redis/CMakeLists.txt:62-74, qb/cmake/qbFunctions.cmake (qb_register_module / qb_load_modules) -->

Linking `qbm::redis` is the supported way to get the `<qbm/redis/...>` headers — the include directory is attached `PUBLIC`
by `qb_register_module`, so you do not add it by hand. Because the target propagates `cxx_std_${QB_CXX_STANDARD}` as a
`PUBLIC` usage requirement, linking it forces your target to the framework C++ standard — **C++20 by default, C++23
if `QB_CXX_STANDARD=23`**. The coroutine API (`co_await`) needs at least C++20.
<!-- src: qb/cmake/qbConfig.cmake:257-258 (C++20 by default, 23 allowed), qb/cmake/qbFunctions.cmake:112 (the standard a target propagates) -->

With GCC 13, a command given a braced list of strings inside its own `co_await` —
`co_await redis.eval<long long>(script, {key}, {token})` — makes the compiler crash: name the list before the call. qb's
[INSTALL.md](https://github.com/isndev/qb/blob/main/INSTALL.md) has the details, under *Known-bad toolchain*.

Two build-time conditions are worth knowing:

- The module **silently skips itself** if the qb framework is not configured (`CMakeLists.txt` early-returns when
  `NOT QB_FOUND`). Build it inside or alongside a configured qb tree.
- The TLS aliases (`qb::redis::tcp::ssl::*`) require `QB_HAS_SSL` (OpenSSL found). Without it the build proceeds
  TCP-only — the `#ifdef QB_HAS_SSL` block in `redis.h` is excluded, and CMake prints an informational message rather
  than failing.

<!-- src: qbm/redis/CMakeLists.txt:50-53 (the NOT QB_FOUND early return), :56-58 (the TCP-only status message), qbm/redis/src/qbm/redis/redis.h:6346-6357 (the #ifdef QB_HAS_SSL ssl:: alias block) -->

A module **cannot be configured standalone**: it calls `qb_register_module()` and `qb_add_test()`, development-time
helpers an installed qb does not ship. The repository's own CI configures `.github/ci/superbuild/CMakeLists.txt`, a
minimal root that adds a qb *source* tree first and this module second.

---

## RetryPolicy and auto-reconnect

`RetryPolicy` (qb-io's `qb::io::reconnect_policy`, the type `qb::http::RetryPolicy` names too) configures exponential-backoff reconnection. Its delays and the connect timeout are **`qb::duration`** (
the framework's `std::chrono::nanoseconds` span); chrono literals convert implicitly.

| Field             | Default | Notes                                              |
|:------------------|:--------|:---------------------------------------------------|
| `max_attempts`    | `-1`    | `-1` = unlimited.                                  |
| `initial_delay`   | `100ms` | First backoff delay (`qb::duration`).              |
| `max_delay`       | `30s`   | Backoff cap (`qb::duration`).                      |
| `multiplier`      | `2.0`   | Exponential growth factor.                         |
| `jitter`          | `true`  | Randomizes each delay ±25%.                        |
| `connect_timeout` | `0`     | Bounds each attempt whole, up to ready (`qb::duration`); zero or less = the 3 s of `connect()`. |
| `on_retry`        | none    | `void(int attempt, qb::duration next_delay)` hook. |

```cpp
using namespace std::chrono_literals;

redis.enable_auto_reconnect(qb::redis::RetryPolicy{}
    .with_initial_delay(50ms)
    .with_max_delay(2s)
    .with_connect_timeout(2s)
    .with_on_retry([](int attempt, qb::duration) {
        qb::io::cout() << "reconnect attempt " << attempt << '\n';
    }));

redis.with_resp3();   // part of the handshake every connection runs, reconnections included
// A peer's loss (server restart, CLIENT KILL, the command watchdog) starts the run; a command
// submitted meanwhile is held and leaves after the handshake. redis.disconnect() is terminal:
// it starts no run, policy or not.
```

<!-- src: qbm/redis/src/qbm/redis/redis.h:253 (RetryPolicy), qbm/redis/src/qbm/redis/redis.h:2495-2504 (enable_auto_reconnect); qb/src/qb/io/reconnect.h:218-228 (reconnect_policy) -->

`set_command_timeout(qb::duration)` is a separate mechanism: a per-connection health watchdog. If no reply arrives
within the window for an in-flight **non-blocking** command, the whole connection is dropped (a FIFO pipelined protocol
cannot fail one mid-queue command without desynchronizing later replies) and pending commands fail with
`"command timed out"`; auto-reconnect resumes if enabled. Blocking commands (`BLPOP`, `WAIT`, `XREAD`, …) suspend the
deadline so their own server-side timeout governs. The same window bounds how long a command HELD while the client is
not ready waits. The default is `qb::duration::zero()` (disabled).
<!-- src: qbm/redis/src/qbm/redis/redis.h:4073-4089 (set_command_timeout), qbm/redis/src/qbm/redis/redis.h:3200-3225 (arm_deadline), qbm/redis/src/qbm/redis/redis.h:3233-3269 (deadline_watch), qbm/redis/src/qbm/redis/redis.h:3278-3295 (on_command_deadline) -->

> **Time-unit boundary.** Connect/command timeouts and `RetryPolicy` delays are `qb::duration`. **Redis command
arguments keep native units by design** and are exposed through `std::chrono`-unit overloads, not `qb::duration`:
`EXPIRE`/`SETEX`/`EXPIREAT` take **seconds**, `PEXPIRE`/`PSETEX`/`PEXPIREAT` take **milliseconds**; `WAIT`/`RESTORE`/
`MIGRATE` timeouts are **milliseconds**. Reply TTLs (`ttl`, `pttl`, `expiretime`, …) come back as plain integers — the
> unit lives in the method name. Do not push these onto `qb::duration`. (The retired tokens `qb::Timestamp`,
`qb::Duration`, `qb::TimePoint`, `to_timestamp(`, and `to_time_point(` were removed from the framework and must not
> appear in your code.)
<!-- src: key_commands.h:245/403/290/448, string_commands.h:506/684 -->

---

## Client and consumer types

| Type                                                                       | Role                                                                                                  |
|:---------------------------------------------------------------------------|:------------------------------------------------------------------------------------------------------|
| `qb::redis::tcp::client`                                                   | The full command client (all command groups). Alias of `qb::redis::database<qb::io::transport::tcp>`. |
| `qb::redis::tcp::pipeline`                                                 | Named callback-pipelining wrapper over a client.                                                      |
| `qb::redis::tcp::cb_consumer`                                              | Pub/sub consumer that delivers each `message` through a callback.                                     |
| `qb::redis::tcp::co_consumer`                                              | Pub/sub consumer with `co_await receive()` returning `std::optional<message>`.                        |
| `qb::redis::tcp::ssl::client` / `pipeline` / `cb_consumer` / `co_consumer` | TLS variants over `transport::stcp` (compiled only when `QB_HAS_SSL`).                                |

The consumers carry the connection and subscription commands (`connect`, `hello`, `subscribe`, `psubscribe`,
`unsubscribe`), but not the data or `publish` commands — publish from a `tcp::client`. The full `tcp::client` does not
subscribe; that surface belongs to the consumers.
<!-- src: qbm/redis/src/qbm/redis/redis.h:6329-6358 (aliases), qbm/redis/src/qbm/redis/redis.h:4318-4321 (consumer mixins), qbm/redis/src/qbm/redis/redis.h:2823-2843 (client mixins) -->

---

## Concurrency and safety

A client (or consumer) is **not thread-safe**: drive it from a single I/O thread / strand, one concurrent accessor at a
time. The reply queue and outbound pipe are unsynchronized. To use Redis from several cores, give each core its own
client on its own loop.

Lifetime is guarded internally: the connector holds a liveness token so detached work (auto-reconnect, the deadline
watcher, a pending connect) can detect that the client was destroyed and no-op instead of touching freed memory, and
each command awaiter carries its own validity flag, so a reply landing after it is gone is dropped. RESP3
PUSH frames are treated as out-of-band — the plain client discards them so they never desynchronize the reply FIFO;
consumers route them to pub/sub. A throwing reply/user callback is caught and logged rather than crossing the libev
`noexcept` boundary.
<!-- src: qbm/redis/src/qbm/redis/redis.h:2803-2804 (not thread-safe), qbm/redis/src/qbm/redis/redis.h:1852-1876 (liveness token), qbm/redis/src/qbm/redis/redis.h:2748-2759 (the awaiter's flag), qbm/redis/src/qbm/redis/redis.h:3298-3381 (PUSH + catch) -->

---

## Generic command escape hatch

For commands without a dedicated wrapper, call `command<T>(name, args...)` with the decode type `T`:

```cpp
auto name = co_await redis.command<qb::json>("JSON.GET", "user:1", "$.name");
auto keys = co_await redis.command<std::vector<std::string>>(
    "COMMAND", "GETKEYS", "SET", "mykey", "value");
```

<!-- src: qbm/redis/src/qbm/redis/redis.h:3944-3951 -->

---

## Documentation map

The technical index is **[readme/README.md](./readme/README.md)**. Five core guides form the learning path; everything
after them is a reference catalogue you look things up in.

- [readme/actors.md](./readme/actors.md) — **start here.** Owning a client inside a `qb::Actor`: `onInit()`,
  `Actor::spawn`, cancellation, shutdown.
- [readme/connection.md](./readme/connection.md) — connect, URIs, `with_resp3()` for RESP3, `reset`, auto-reconnect.
- [readme/commands_overview.md](./readme/commands_overview.md) — coroutine vs callback, `Reply<T>` accessors, error
  handling.
- [readme/error_handling.md](./readme/error_handling.md) — `ok()`, `error()`, and when exceptions are used.
- [readme/pipeline_and_await.md](./readme/pipeline_and_await.md) — callback batching, `pending_reply_count()`, `await()`
  drain semantics, `tcp::pipeline`.

Per-command-group
references: [string](./readme/string_commands.md) · [key](./readme/key_commands.md) · [list](./readme/list_commands.md) · [hash](./readme/hash_commands.md) · [set](./readme/set_commands.md) · [sorted set](./readme/sorted_set_commands.md) · [bitmap](./readme/bitmap_commands.md) · [hyperloglog](./readme/hyperloglog_commands.md) · [geo](./readme/geo_commands.md) · [stream](./readme/stream_commands.md) · [publish](./readme/publish_commands.md) · [subscription](./readme/subscription_commands.md) · [transaction](./readme/transaction_commands.md) · [scripting](./readme/scripting_commands.md) · [function](./readme/function_commands.md) · [server](./readme/server_commands.md) · [acl](./readme/acl_commands.md) · [cluster](./readme/cluster_commands.md) · [module](./readme/module_commands.md).

Runnable usage lives in `qbm/redis/tests/` — every test runs in both RESP2 and RESP3.

---

## For AI assistants

This repository publishes machine-readable documentation following the
[llms.txt](https://llmstxt.org/) convention, so a coding agent can read qbm-redis without
guessing:

- **[`llms.txt`](./llms.txt)** — the index: a one-paragraph summary, the six rules that decide whether generated qbm-redis code is correct, and a link
  list of every document in this repository.
- **[`llms-full.txt`](./llms-full.txt)** — ~22k tokens: `llm/qbm-redis.llm.md` (the mental model, invariants and gotchas) and `llm/qbm-redis.llm.api.md` (a deterministic reference for the full command surface, every signature verified against the headers under `src/qbm/redis/`), concatenated into one fetch.

Both files are generated by `scripts/gen-llms-txt.py` from `llm/` and checked in CI
(`scripts/doc-lint.sh` section 1d), so they cannot drift from the documentation they index.

**Use it over MCP, with nothing to host and nothing to install.**
[GitMCP](https://gitmcp.io) exposes any public GitHub repository as an MCP endpoint and reads
`llms.txt` first (its documented order is `llms.txt`, then an AI-optimised documentation
build, then `README.md`):

```json
{ "mcpServers": { "qbm-redis": { "url": "https://gitmcp.io/isndev/qbm-redis" } } }
```

Claude Desktop and other clients without native remote-MCP support wrap the same URL:
`"command": "npx", "args": ["mcp-remote", "https://gitmcp.io/isndev/qbm-redis"]`.

**Cursor `@Docs`** — add
`https://raw.githubusercontent.com/isndev/qbm-redis/main/llms-full.txt`.

## License

Apache License 2.0. Part of the [qb Actor Framework](https://github.com/isndev/qb).


## Client round-trip benchmark

`qbm-redis-bench-client-roundtrip` exercises command serialization, transport, reply parsing and callback
completion through persistent loopback connections, without an external Redis daemon. Its four cells vary
connection count and response size. Results include the loop and the in-process peer; they are batch timings,
not isolated client CPU cost or individual request latency. See the [benchmark protocol](tests/benchmark/README.md)
for the exact roster, correctness checks, timing window and smoke command.
