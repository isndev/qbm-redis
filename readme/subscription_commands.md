# Pub/Sub subscriptions

> **Audience:** Adopter · **Status:** stable · **Verified-against:** qbm-redis @ qb 3.3.0 (C++20 default, C++23
> supported)

How to subscribe to Redis channels and patterns with the dedicated consumers — `qb::redis::tcp::cb_consumer` (callback
delivery) and `qb::redis::tcp::co_consumer` (coroutine `receive()` delivery) — and how the `subscribe` / `unsubscribe` /
`psubscribe` / `punsubscribe` commands resolve.

**Prerequisites:** [../README.md](../README.md) (install, `qb_load_modules`,
`qbm::redis`), [connection.md](./connection.md) — **See also:
** [publish_commands.md](./publish_commands.md), [error_handling.md](./error_handling.md), [commands_overview.md](./commands_overview.md)

---

## Summary

A normal `qb::redis::tcp::client` is not the supported subscriber shape. `qbm-redis` therefore ships two purpose-built
consumer types, both transport aliases in `namespace qb::redis`. Under RESP2, a subscribed connection is restricted to
subscription commands plus `PING`, `QUIT`, and `RESET`; RESP3 permits ordinary commands too, but a dedicated consumer
still keeps pushed messages and request/reply traffic under the module's consumer dispatch rules:

- **`qb::redis::tcp::cb_consumer`** — incoming messages are pushed to a `void(qb::redis::message&&)` callback you
  register with `on_message(...)`.
- **`qb::redis::tcp::co_consumer`** — incoming messages are buffered and pulled one at a time with
  `co_await consumer.receive()`, which yields `std::optional<qb::redis::message>`.

Both inherit the same `subscribe` / `unsubscribe` / `psubscribe` / `punsubscribe` commands, and both connect exactly
like a client: `connect()` returns an awaiter, not a blocking `bool`. Under `QB_HAS_SSL` the `rediss://` variants are
`qb::redis::tcp::ssl::cb_consumer` and `qb::redis::tcp::ssl::co_consumer`.

| Aspect | `cb_consumer` | `co_consumer` |
|---|---|---|
| Delivery | push to `on_message(void(message&&))` | pull via `co_await receive()` → `optional<message>` |
| Backpressure | none — callback fires per message | internal queue (default 8192 = `DEFAULT_MSG_CAPACITY`); overflow drops + `on_message_dropped` |
| Closed signal | `on_disconnected` callback | `receive()` yields `std::nullopt` |
| Error hook | `on_error(void(error&&))` | via `Reply` / disconnect |
| Subscription commands | `subscribe`/`unsubscribe`/`psubscribe`/`punsubscribe` | same (shared base) |
| SSL alias | `tcp::ssl::cb_consumer` | `tcp::ssl::co_consumer` |

```mermaid
sequenceDiagram
    participant P as Publisher (client)
    participant S as Redis server
    participant Co as cb_consumer / co_consumer
    Co->>S: SUBSCRIBE channel — connection enters subscribe mode
    S-->>Co: subscribe confirmation
    P->>S: PUBLISH channel, payload
    S-->>Co: message(channel, payload) — server push
    Note over Co: delivered via on_message(cb)<br/>or co_await consumer.receive()
```

```cpp
#include <qbm/redis/redis.h>            // namespace qb::redis
#include <qb/io/async.h>
#include <qb/io/async/coroutine.h>

qb::io::async::task<void> example() {
    qb::redis::tcp::cb_consumer consumer{
        qb::io::uri{"tcp://localhost:6379"},
        [](qb::redis::message &&msg) {
            // channel message; for pattern matches msg.pattern is non-empty
            qb::io::cout() << "[" << msg.channel << "] " << msg.payload << std::endl;
        }};

    if (!co_await consumer.connect())
        co_return;

    auto reply = co_await consumer.subscribe("news");   // Reply<qb::redis::subscription>
    if (reply)                                           // Reply<T> is contextually bool
        qb::io::cout() << "active subscriptions: " << reply.result().num << std::endl;
}
```

<!-- src: qbm/redis/tests/integration/pubsub/pubsub-subscribe.cpp -->

> A consumer is **not thread-safe.** Drive it from a single I/O thread, like any other `qb::redis` object.

---

## Concepts

### Build and integration

The consumers are part of the compiled `qbm::redis` library (not header-only). Link it with the standard module
integration, then include the umbrella header:

```cmake
add_subdirectory(qb)
qb_load_modules("${CMAKE_CURRENT_SOURCE_DIR}/qbm")
target_link_libraries(your_app PRIVATE qbm::redis)
```

```cpp
#include <qbm/redis/redis.h>   // brings in qb::redis::tcp::cb_consumer / co_consumer
```

### Pub/Sub vocabulary

- **Channel** — a named conduit. `SUBSCRIBE` listens to exact channel names.
- **Pattern** — a glob (`news.*`, `h[ae]llo`) that `PSUBSCRIBE` matches against channel names: `h?llo` matches `hello`/
  `hallo`; `h*llo` matches `hllo`/`heeeello`; `h[ae]llo` matches `hello` and `hallo` but not `hillo`.
- **Subscribe mode** — under RESP2, after the first subscription the server accepts only `SUBSCRIBE`, `UNSUBSCRIBE`,
  `PSUBSCRIBE`, `PUNSUBSCRIBE`, `PING`, `QUIT`, and `RESET`. RESP3 removes that server restriction and consumers can,
  for example, issue `HELLO` or `ECHO`; keep ordinary application commands on a separate client so their replies and
  pushed subscription messages retain distinct ownership.

### Message and confirmation types

Defined in [`types.h`](../src/qbm/redis/types.h):

```cpp
namespace qb::redis {

// Pub/Sub message delivered to on_message / returned by receive().
struct message {
    std::string pattern;   // empty for channel (SUBSCRIBE) messages; set for pattern matches
    std::string channel;   // the concrete channel the message was published to
    std::string payload;   // the message body
    reply_ptr   raw;       // the underlying RESP reply
};

// pmessage adds no fields; pattern lives in the base. co_consumer flattens
// pattern matches into `message` (the pattern field carries the matched glob).
struct pmessage : public message {};

// Confirmation returned by subscribe/unsubscribe/psubscribe/punsubscribe.
struct subscription {
    std::optional<std::string> channel;  // channel or pattern; nullopt on unsubscribe-all frames
    long long                  num{};    // number of subscriptions still active on this connection
};

}
```

There is no `channel_or_pattern` field and no `num_subscriptions` field — the confirmation fields are `channel` (an
`std::optional<std::string>`) and `num`. A pattern match is reported through the same `message`/`on_message` path with
`pattern` set; there is **no** `pmessage` callback to register.

### How a subscription command resolves

`subscribe`, `unsubscribe`, `psubscribe`, and `punsubscribe` come from `qb::redis::subscription_commands` ([
`subscription_commands.h`](../src/qbm/redis/commands/subscription_commands.h)) and are inherited by both consumers. Each has two forms:

- **Coroutine:** `co_await consumer.subscribe(channel)` yields `Reply<qb::redis::subscription>`.
- **Callback:** `consumer.subscribe(func, channel)` registers `func` and returns the consumer reference for chaining;
  `func` is invoked with `Reply<qb::redis::subscription>&&`.

A multi-channel `SUBSCRIBE` makes Redis emit one confirmation frame per channel, but you registered exactly one handler.
The consumer absorbs the intermediate confirmations and resolves your handler once, on the final frame — so
`reply.result().num` reflects the count after the whole command applied, and pipelined commands never cross-resolve.

---

## Subscribing with a callback consumer

`cb_consumer` delivers every published message to the callback you set. Register `on_message`, `on_error`, and
`on_disconnected` before (or at) construction; subscribe after `connect()` resolves.

```cpp
#include <qbm/redis/redis.h>
#include <qb/io/async.h>
#include <qb/io/async/coroutine.h>

// Construct with the message callback inline, or set callbacks afterwards.
qb::redis::tcp::cb_consumer consumer{qb::io::uri{"tcp://localhost:6379"}};

consumer
    .on_message([](qb::redis::message &&msg) {
        if (msg.pattern.empty())
            qb::io::cout() << "channel " << msg.channel << ": " << msg.payload << std::endl;
        else
            qb::io::cout() << "pattern " << msg.pattern
                           << " (" << msg.channel << "): " << msg.payload << std::endl;
    })
    .on_error([](qb::redis::error &&err) {
        qb::io::cerr() << "redis error: " << err.what << std::endl;   // `what` is a field
    })
    .on_disconnected([](qb::io::down_reason why) {   // user, peer or protocol
        qb::io::cerr() << "consumer disconnected: " << qb::io::down_reason_name(why) << std::endl;
    });

qb::io::async::task<void> run(qb::redis::tcp::cb_consumer &consumer) {
    if (!co_await consumer.connect())
        co_return;

    auto sub = co_await consumer.subscribe("news");
    if (sub)
        qb::io::cout() << "subscribed; active=" << sub.result().num << std::endl;
}
```

<!-- src: qbm/redis/src/qbm/redis/redis.h (RedisCallbackConsumer), qbm/redis/tests/integration/pubsub/pubsub-subscribe.cpp:96-154 -->

The callback signatures are fixed by the consumer:

| Method                | Callback signature                           |
|-----------------------|----------------------------------------------|
| `on_message(cb)`      | `void(qb::redis::message&&)`                 |
| `on_error(cb)`        | `void(qb::redis::error&&)`                   |
| `on_disconnected(cb)` | `void(qb::io::down_reason)` -- the connector's hook, once per ready connection lost |

There is no `on_pmessage`, `on_subscribe`, or `on_unsubscribe`. Pattern matches reach `on_message` (with `pattern` set);
subscribe and unsubscribe confirmations are the `Reply<qb::redis::subscription>` returned by the command itself.

## Subscribing with a coroutine consumer

`co_consumer` buffers incoming messages in an internal queue and lets you pull them sequentially with
`co_await consumer.receive()`. `receive()` yields `std::optional<qb::redis::message>`: a value when a message arrives,
`std::nullopt` when the channel is closed (for example on disconnect).

```cpp
#include <qbm/redis/redis.h>
#include <qb/io/async.h>
#include <qb/io/async/coroutine.h>

qb::io::async::task<void> consume() {
    qb::redis::tcp::co_consumer consumer{qb::io::uri{"tcp://localhost:6379"}};
    if (!co_await consumer.connect())
        co_return;

    auto sub = co_await consumer.subscribe("news");
    if (!sub)
        co_return;

    while (auto msg = co_await consumer.receive()) {
        qb::io::cout() << "[" << msg->channel << "] " << msg->payload << std::endl;
    }
    // receive() returned nullopt: the consumer is down -- consumer.down_reason() says why.
}
```

<!-- src: qbm/redis/src/qbm/redis/redis.h (RedisCoroConsumer::receive), qbm/redis/tests/integration/pubsub/pubsub-coconsumer-receive.cpp:73-113 -->

The queue holds `DEFAULT_MSG_CAPACITY` (8192) messages by default. Pass a larger capacity to the URI constructor —
`co_consumer{uri, capacity}` — if bursty traffic can outpace your `receive()` loop, and register
`on_message_dropped(cb)` (a `void(qb::redis::message&&)` callback) to observe drops when the queue is full; otherwise a
full queue logs a warning and discards. Either way the stream says so in band: the next item is a gap marker
(`is_gap()`, `gap.reason == qb::io::gap_reason::overflow`, `gap.lost` the count), queued as soon as there is room for it
and the message behind it. A stream that ends before that -- the consumer went down with messages dropped and none
received after -- gives the marker all the same: once, after what was queued and before the first `std::nullopt`
(since 3.4; such a stream ended on a clean `std::nullopt`). It is the last item of a stream that lost something, so a
reader that counts `gap.lost` has the whole count when the loop ends.

---

## Subscription commands

These methods are inherited by `cb_consumer` and `co_consumer`. Every command returns (or yields)
`Reply<qb::redis::subscription>`.

### `SUBSCRIBE channel [channel ...]`

Subscribe to one or more exact channels. An empty channel name (or empty vector) resolves to a failed `Reply` without
touching the wire.

- **Coroutine, single:** `auto subscribe(const std::string &channel)`
- **Coroutine, multiple:** `auto subscribe(const std::vector<std::string> &channels)`
- **Callback, single:** `Derived &subscribe(Func &&func, const std::string &channel)`
- **Callback, multiple:** `Derived &subscribe(Func &&func, const std::vector<std::string> &channels)`

```cpp
// Coroutine form
auto reply = co_await consumer.subscribe(std::vector<std::string>{"news", "alerts"});
EXPECT_TRUE(reply.ok());
EXPECT_GE(reply.result().num, 1);   // active subscriptions after this command

// Callback form (returns the consumer for chaining)
consumer.subscribe(
    [](qb::redis::Reply<qb::redis::subscription> &&r) {
        if (r.ok() && r.result().channel)
            qb::io::cout() << "subscribed to " << *r.result().channel << std::endl;
    },
    "news");
```

<!-- src: qbm/redis/tests/integration/pubsub/pubsub-subscribe.cpp:96-154 -->

### `UNSUBSCRIBE [channel [channel ...]]`

Unsubscribe from the named channels, or — with an empty string or empty vector — from **all** channels on this
connection. The confirmation's `num` is the total remaining channel **and pattern** subscriptions. It reaches zero
only when both sets are empty; an unsubscribe-all for channels may therefore report a positive count while patterns
remain active.
After a successful connection-level `RESET`, the consumer's predicted channel and pattern sets are empty too;
`unsubscribe("")` or `punsubscribe("")` therefore waits for one empty-state confirmation. Pub/Sub calls made before
`RESET` answers fail locally; await it first. See [Connection commands](./connection_commands.md#reset--reset-connection-state).
<!-- src: qbm/redis/src/qbm/redis/redis.h:4546-4593,4605-4632,4647-4660 -->

- **Coroutine, single/all:** `auto unsubscribe(const std::string &channel = "")`
- **Coroutine, multiple:** `auto unsubscribe(const std::vector<std::string> &channels)`
- **Callback, single/all:** `Derived &unsubscribe(Func &&func, const std::string &channel = "")`
- **Callback, multiple:** `Derived &unsubscribe(Func &&func, const std::vector<std::string> &channels)`

```cpp
auto reply = co_await consumer.unsubscribe("news");          // one channel
EXPECT_TRUE(reply.ok());

auto all = co_await consumer.unsubscribe("");                // every channel
// all.result().num is 0 only when no pattern subscriptions remain.
```

<!-- src: qbm/redis/tests/integration/pubsub/pubsub-subscribe.cpp:307-331 -->

### `PSUBSCRIBE pattern [pattern ...]`

Subscribe to channels matching one or more glob patterns. An empty pattern (or empty vector) resolves to a failed
`Reply` without touching the wire.

- **Coroutine, single:** `auto psubscribe(const std::string &pattern)`
- **Coroutine, multiple:** `auto psubscribe(const std::vector<std::string> &patterns)`
- **Callback, single:** `Derived &psubscribe(Func &&func, const std::string &pattern)`
- **Callback, multiple:** `Derived &psubscribe(Func &&func, const std::vector<std::string> &patterns)`

```cpp
auto reply = co_await consumer.psubscribe("news.*");
EXPECT_TRUE(reply.ok());
EXPECT_TRUE(reply.result().channel.has_value());
EXPECT_EQ(*reply.result().channel, "news.*");   // confirmation echoes the pattern
```

<!-- src: qbm/redis/tests/integration/pubsub/pubsub-subscribe.cpp:158-207 -->

### `PUNSUBSCRIBE [pattern [pattern ...]]`

Unsubscribe from the named patterns, or — with an empty string or empty vector — from **all** patterns on this
connection. Its `num` likewise counts channels plus patterns still active, so it is zero only when neither remains.

- **Coroutine, single/all:** `auto punsubscribe(const std::string &pattern = "")`
- **Coroutine, multiple:** `auto punsubscribe(const std::vector<std::string> &patterns)`
- **Callback, single/all:** `Derived &punsubscribe(Func &&func, const std::string &pattern = "")`
- **Callback, multiple:** `Derived &punsubscribe(Func &&func, const std::vector<std::string> &patterns)`

```cpp
auto reply = co_await consumer.punsubscribe("news.*");
EXPECT_TRUE(reply.ok());

auto all = co_await consumer.punsubscribe("");   // every pattern
// all.result().num is 0 only when no channel subscriptions remain.
```

<!-- src: qbm/redis/tests/integration/pubsub/pubsub-subscribe.cpp:333-357 -->

### `SSUBSCRIBE shardchannel [shardchannel ...]` / `SUNSUBSCRIBE [shardchannel ...]`

Sharded pub/sub (Redis 7+, Huly QB-127): `ssubscribe` subscribes to shard channels, and the messages published to
them with `spublish` arrive as `smessage` frames, delivered to your callback or `receive()` loop as ordinary
`qb::redis::message`s (`channel`, `payload`). The confirmation's `num` counts this connection's shard subscriptions --
a count of its own, apart from channels and patterns. `sunsubscribe` with an empty string leaves every shard channel
and resolves on the last confirmation. A consumer replays its confirmed shard channels on reconnection, one
`SSUBSCRIBE` each, and a successful `RESET` forgets them like the others.

- **Coroutine:** `auto ssubscribe(const std::string &channel)`, `auto ssubscribe(const std::vector<std::string> &channels)`,
  `auto sunsubscribe(const std::string &channel = "")`, `auto sunsubscribe(const std::vector<std::string> &channels)`
- **Callback:** the same with the callback first, `Reply<qb::redis::subscription>&&`

On a cluster a shard channel lives on the node that owns its slot and the client follows no redirect: connect the
consumer to that node, and keep the channels of one call in one slot (a hash tag, `orders:{7}`), or the server
refuses the call with `CROSSSLOT`.

```cpp
auto r = co_await consumer.ssubscribe("orders:{7}");
// r.result().num == 1 -- this connection's shard subscriptions
auto all = co_await consumer.sunsubscribe();   // every shard channel; num == 0 at the end
```

<!-- src: qbm/redis/src/qbm/redis/commands/subscription_commands.h:339-434; qbm/redis/tests/integration/pubsub/pubsub-sharded.cpp:67-169 -->

---

## Driving the event loop

Like every `qb::redis` object, a consumer only makes progress while its `qb-io` event loop runs. Who runs it decides
what you have to call.

**Inside an actor**, the owning `VirtualCore` runs the loop once per pass and nothing else is needed. Launch the consume
loop with `Actor::spawn` rather than `coro_scheduler().spawn`: the former joins the actor's cancellation scope and is
counted by `has_active_coroutines()`, the latter is not tied to the actor at all. End the loop by disconnecting the
consumer — `co_await receive()` parks on a channel the consumer closes when it goes down, and on nothing a `kill()` can
reach.
[actors.md](./actors.md#pubsub-receive-ends-on-close) has the complete shape.

**Standalone** (tests, a simple `main`), drive it yourself:

- **Coroutine code** — `co_await consumer.connect()` / `co_await consumer.subscribe(...)` /
  `co_await consumer.receive()` suspend until they complete; spawn the coroutine on
  `qb::io::async::coro_scheduler().spawn(task())` and pump the loop with `qb::io::async::run(EVRUN_NOWAIT)` until done,
  or block on a single awaiter with `qb::io::async::run_sync(...)`.
- **Callback code** — after `connect()` and `subscribe(...)`, pump `qb::io::async::run(EVRUN_NOWAIT)` so `on_message`
  fires; call `consumer.await()` to drain every pending subscription confirmation before inspecting state.

```cpp
// Publish from a separate client, then let the consumer's callback fire.
auto pub = co_await publisher.publish("news", "Hello World");
EXPECT_TRUE(pub.ok());                       // Reply<long long>: subscriber count
co_await qb::io::async::sleep(std::chrono::milliseconds(100));   // let on_message run
```

<!-- src: qbm/redis/tests/integration/pubsub/pubsub-subscribe.cpp:123-135 -->

`qb::io::async::sleep(...)` takes a `std::chrono` duration. Connect and command timeouts elsewhere in the client are
`qb::duration`; Redis command *arguments* that carry time (such as `EXPIRE` seconds versus `PEXPIRE` milliseconds) keep
their native units — see [commands_overview.md](./commands_overview.md). Pub/Sub commands carry no time arguments.

---

## Keyspace notifications

Redis can publish an event whenever a key changes — a `SET`, an expiry, an eviction, a `DEL` — on two families of
channels: `__keyspace@<db>__:<key>` (the payload is the event name, `set`, `expired`, `del`, …) and
`__keyevent@<db>__:<event>` (the payload is the key). They are off by default; switch them on with `CONFIG SET` from an
ordinary client, then subscribe a consumer with a pattern:

```cpp
#include <qbm/redis/redis.h>
#include <qb/io/async.h>
#include <qb/io/async/coroutine.h>

qb::io::async::task<void> watch_keys(qb::redis::tcp::client &client, qb::redis::tcp::cb_consumer &consumer) {
    // K = keyspace channels, E = keyevent channels, A = every event class (see the Redis docs for the letters).
    auto on = co_await client.config_set("notify-keyspace-events", "KEA");
    if (!on)
        co_return;                                   // refused: on.error() carries the server's text

    consumer.on_message([](qb::redis::message &&msg) {
        // msg.pattern == "__keyspace@0__:*", msg.channel == "__keyspace@0__:<key>", msg.payload == "<event>"
        qb::io::cout() << msg.channel << " -> " << msg.payload << std::endl;
    });
    if (!co_await consumer.connect())
        co_return;
    co_await consumer.psubscribe("__keyspace@0__:*");
}
```

<!-- src: qbm/redis/src/qbm/redis/commands/server_commands.h:320 (config_set), qbm/redis/src/qbm/redis/commands/subscription_commands.h:210 (psubscribe) -->

A pattern match reaches `on_message` with `pattern` set — `pmessage` adds no field — so both consumers keep the pattern
that matched. Three things to know before relying on it:

- **It is fire-and-forget.** Redis does not store a notification: an event raised while no subscriber is connected is
  gone, and nothing replays it. Treat it as a hint to re-read the key, not as a log.
- **`CONFIG SET` is often refused on a managed Redis.** Hosted offerings usually take `notify-keyspace-events` from
  their own configuration (a parameter group, a console setting) and reject `CONFIG SET`; set it there instead.
- **A reconnect leaves a gap.** With a reconnection run armed, the consumer replays the subscriptions the server
  confirmed and puts ONE gap marker -- `msg.is_gap()`, an empty channel -- before the new connection's first message:
  re-read the keys you watch for what happened in between. Without a run, the loss is terminal and a `co_consumer`'s
  `receive()` ends -- see [connection.md](./connection.md).

---

## Pitfalls

- **There is no `on_pmessage` / `on_subscribe` / `on_unsubscribe`.** `cb_consumer` has `on_message`, `on_gap`,
  `on_error`, `on_connected`, `on_disconnected` and `on_down`. Pattern matches arrive through `on_message` (with
  `message::pattern` set); subscribe/unsubscribe results come from the command's own `Reply<qb::redis::subscription>`.
- **`error::what` is a field, not a method.** Write `err.what`, not `err.what()`. The struct is
  `{ std::string what; reply_ptr raw; }`.
- **`subscription` fields are `channel` and `num`.** `channel` is an `std::optional<std::string>` — check
  `channel.has_value()` before dereferencing. There is no `channel_or_pattern` or `num_subscriptions`.
- **A `co_consumer` queue can overflow.** The default capacity is 8192 messages. If `receive()` cannot keep up, messages
  are dropped (logged, or routed to `on_message_dropped`), and ONE gap marker carrying the count (`gap.lost`) sits
  where they were lost -- at the end of the stream when the consumer went down before another message came. Size the
  queue for your burst profile via the URI constructor.
- **`receive()` yielding `std::nullopt` means down, not "no message yet."** It suspends until a message arrives;
  `std::nullopt` signals the consumer reached its terminal state -- `down_reason()` says why. Treat it as the loop's
  exit condition, and `is_gap()` as the signal to resynchronise.
- **A regular `client` is not a subscriber.** Issuing `SUBSCRIBE` on `qb::redis::tcp::client` puts that connection into
  subscribe mode where ordinary commands fail. Use `cb_consumer` or `co_consumer`.
- **`connect()` returns an awaiter, not a `bool`.** There is no `connect_sync()` or `consume()` on
  the consumer. Drive `connect()` with `co_await` or `qb::io::async::run_sync(...)`;
  see [connection.md](./connection.md). (`is_connected()` exists — it is inherited from the connection base —
  but prefer driving `connect()` to completion over polling it.)

---

## See also

- [actors.md](./actors.md) — a subscriber inside a `qb::Actor`, what actually ends the consume loop (the consumer
  going down, `disconnect()` included, or its destructor), and the capture rule that follows from it.
- [publish_commands.md](./publish_commands.md) — `PUBLISH` and the publisher client.
- [connection.md](./connection.md) — connecting, TLS, timeouts, reconnect.
- [error_handling.md](./error_handling.md) — `Reply<T>`, `.ok()`, `.error()`.
- [commands_overview.md](./commands_overview.md) — the `qb::duration` vs native-units time boundary.
- [Redis Pub/Sub commands](https://redis.io/commands/?group=pubsub) — upstream reference.
