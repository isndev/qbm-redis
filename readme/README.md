# qbm-redis documentation map

> **Audience:** Adopter · **Status:** stable · **Verified-against:** qbm-redis @ qb 3.3.0 (C++20 default, C++23
> supported)

This is the table of contents for the qbm-redis narrative documentation: an asynchronous Redis client built on the qb-io
event loop, covering connections, the full command surface, pipelining, pub/sub, transactions, scripting, clustering,
and server administration.

**Prerequisites:** working knowledge of the qb framework — [`qb/README.md`](https://github.com/isndev/qb/blob/main/README.md)
for the shape of an actor, then [Writing actors](https://github.com/isndev/qb/blob/main/readme/4_qb_core/actor.md),
[Asynchronous work inside an actor](https://github.com/isndev/qb/blob/main/readme/5_core_io_integration/async_in_actors.md)
and [C++20 coroutines](https://github.com/isndev/qb/blob/main/readme/3_qb_io/coroutines.md). **See also:** the module front
door [`../README.md`](../README.md) for positioning, the build matrix, and a quickstart.

## What this module is

qbm-redis is an asynchronous Redis client that speaks the RESP protocol directly over a single non-blocking TCP (or TLS)
session on the qb-io event loop. It implements its own RESP2/RESP3 parser, so it carries no external Redis dependency.
The public surface lives in the `qb::redis` namespace; `qb::redis::detail` holds the implementation. The umbrella header
is `<qbm/redis/redis.h>`.

The module is a **compiled library**, not header-only. The build registers it through `qb_register_module`, producing a
static or shared target under the alias `qbm::redis` (`qbm/redis/CMakeLists.txt`). Only `redis.cpp`, `reply.cpp`,
`server_reply.cpp` and `metrics.cpp` compile into that target; the 200-plus command methods are template code pulled in
through the umbrella header — but you still link the target to get those translation units and the `PUBLIC` include
directory. It compiles at C++20 by default and at C++23 when `QB_CXX_STANDARD=23`; the standard is governed by the
framework, not the module, and propagates to consumers as a compile feature. The coroutine API requires it.

Every command has two interchangeable completion models with the same method name — there is no `_async` suffix:

| Model         | How work finishes                                                                                                                      | Inside an actor                                                          | Standalone (`main`, test, script)                                       |
|---------------|----------------------------------------------------------------------------------------------------------------------------------------|----------------------------------------------------------------------------|---------------------------------------------------------------------------|
| **Coroutine** | Overloads *without* a callback return an awaiter; `co_await` yields `Reply<T>`.                                                        | `co_await` in `onInit()` or inside an `Actor::spawn` body                | `qb::io::async::run_sync(awaiter)`                                      |
| **Callback**  | Overloads *with* a callback take a `Func` invocable with `Reply<T>&&` as the first argument and return the client for fluent chaining. | enqueue and return — the `VirtualCore`'s loop pass drives it, no drain    | `qb::io::async::run` / `run_once`, or `await()` to drain pending replies |

Use one style per call stack. `Redis<QB_IO_>` and the consumers are not thread-safe; drive a client from a single I/O
thread or strand.

**The right-hand column is not portable to the left.** `run_sync`, `run_once` and `await()` all stop the thread they run
on until the work finishes. In a `main()` that thread is yours; inside an actor it is the `VirtualCore`, and every other
actor on it stops with you — silently, because nothing in the framework diagnoses it.
[actors.md](./actors.md) is the page for the left-hand column.

## Integration in one place

**Building from source:** configure the qb-dev superproject; its qb module loader registers qbm-redis. The module's
`CMakeLists.txt` is not standalone-configurable because it needs qb's development-time CMake helpers.

<!-- src: qbm/redis/README.md:449-450 -->

```cmake
add_subdirectory(qb)                                   # the framework first
qb_load_modules("${CMAKE_CURRENT_SOURCE_DIR}/qbm")     # discovers and adds qbm modules
# ...
target_link_libraries(your_app PRIVATE qbm::redis)     # links qb::core PUBLIC, qb::io transitively
```

**Consuming an installed package:** build and install the superproject's `package` preset, set `CMAKE_PREFIX_PATH` to
that installation prefix, then link the exported target:

```sh
cmake --preset package
cmake --build --preset package
cmake --install build/presets/package --prefix <prefix>
```

```cmake
find_package(qbm-redis CONFIG REQUIRED)                # resolves installed qb through find_dependency(qb)
target_link_libraries(your_app PRIVATE qbm::redis)
```

```cpp
#include <qbm/redis/redis.h>   // client aliases, the command surface, Reply<T>, RetryPolicy
```

In the source path, `add_subdirectory(qb)` must come before module loading. In the installed path, the package config
resolves qb itself. Do not hand-add the include directory; the `redis/` headers arrive through the linked target.

## TLS and time

- **TLS** — there is no redis-specific SSL option. Transport security follows the framework-wide `QB_HAS_SSL` (derived
  from OpenSSL detection). With SSL on, the `qb::redis::tcp::ssl::client` alias exists (`redis.h:6346-6352`); with it
  off, the build emits a status note and only cleartext TCP is available. For `rediss://`, certificate and hostname
  verification is on by default; `set_verify_peer(false)` disables it and must be set before `connect()`.
- **Time — framework side.** Connect and command timeouts and the `RetryPolicy` delays are `qb::duration`. Defaults:
  `RetryPolicy.initial_delay` 100 ms, `max_delay` 30 s, `connect_timeout` zero (each attempt takes the 3 s of `connect()`);
  `connect()` default timeout 3 s, one clock for the whole attempt;
  `command_timeout` is `qb::duration::zero()` (disabled). `set_command_timeout` is a connection-health watchdog, not a
  per-command timer: on deadline it drops the whole connection (`redis.h:4059-4089,3278-3295`). `debug_sleep` also takes
  `qb::duration`.
- **Time — Redis-protocol side.** Command arguments retain native Redis units. A duration is relative; an expiry
  timestamp is an absolute `system_clock` instant. The available overloads differ by command:

  | Meaning | Commands | C++ argument |
  |---|---|---|
  | Relative seconds | `EXPIRE`, `SETEX` | `std::chrono::seconds` or raw `long long` seconds |
  | Relative seconds | `GETEX` (`EX`) | raw `long long` seconds |
  | Relative milliseconds | `PEXPIRE`, `PSETEX`, `WAIT` | `std::chrono::milliseconds` or raw `long long` milliseconds |
  | Relative milliseconds | `GETEX` (`PX`) | `std::chrono::milliseconds` only: a raw integer is seconds |
  | Absolute Unix seconds | `EXPIREAT` | `std::chrono::time_point<std::chrono::system_clock, std::chrono::seconds>` or raw `long long` epoch seconds |
  | Absolute Unix milliseconds | `PEXPIREAT` | `std::chrono::time_point<std::chrono::system_clock, std::chrono::milliseconds>` or raw `long long` epoch milliseconds |
  | Relative milliseconds | `RESTORE` TTL, `MIGRATE` timeout | raw `long long` milliseconds; no chrono overload |

  So `expire(key, 60s)` sets 60 seconds, while `expireat` needs an absolute time point, not `60s`.
  `restore(key, dump, 60000)` uses a raw integer in milliseconds. Reply TTL values (`ttl`, `pttl`, `expiretime`,
  `pexpiretime`) are plain integers —
  the unit lives in the method name, not a wrapped type (`key_commands.h:674,469,835,857`). Stream blocking and
  idle-time arguments (`XREAD`/`XREADGROUP` `block`, `XCLAIM`/`XAUTOCLAIM` `min_idle_time`) are raw `long long`
  milliseconds with no chrono overload (`stream_commands.h:448,537,833,919`). Blocking-list timeouts (`BLPOP`,
  `BLMOVE`, ...) are seconds.

## API at a glance

- **Connect.** `qb::redis::tcp::client redis;` then `co_await redis.connect(uri)` (or the callback form), which
  resolves once the connection's handshake ran. The server stays on RESP2 unless the handshake says otherwise:
  `redis.with_resp3()` before connecting (HELLO 3 on every connection), and `with_auth()` / `with_select()` /
  `set_handshake()` for the rest of the session. `hello(3)` sent by hand holds for one connection only
  (`connection_commands.h:53`). Auto-reconnect and `RetryPolicy` cover a peer's loss and replay the handshake -- a
  consumer's confirmed subscriptions with it, a gap marker after them -- but in-flight commands are not replayed;
  `disconnect()` is terminal.
- **Run a command.** `Reply<T> r = co_await redis.get("key");` suspends without blocking the event loop. The callback
  form is `redis.get([](qb::redis::Reply<std::optional<std::string>>&& r){ ... }, "key");`.
- **Check the result.** `Reply<T>` carries a status and a typed value: `r.ok()`, `r.result()`, `r.error()`. Redis
  command errors are reported as `ok() == false`; they are not thrown.
- **Pipeline.** Issue several callback-form commands without awaiting between them; each enqueues one handler and
  replies return in FIFO order. Drain with the client's `await()` (`redis.h:4043-4047`) or the pipeline wrapper's
  `flush()`, which calls `await()` (`redis.h:4285-4289`). The wrapper's `pending_reply_count()` reports the queue depth (`redis.h:4271-4275`).
- **Generic escape hatch.** For a command without a typed wrapper, call `command<T>` with the verb and arguments:

  ```cpp
  #include <qbm/redis/redis.h>
  // inside a coroutine, with a connected qb::redis::tcp::client redis;
  qb::redis::Reply<qb::json> r =
      co_await redis.command<qb::json>("COMMAND", "GETKEYS", "SET", "mykey", "value");
  ```

## Core concepts

These five pages are the learning path; everything under **Command groups** below is a reference catalogue you look
things up in, not a sequence you read.

| Concept                                                                                 | Page                                                |
|-----------------------------------------------------------------------------------------|-----------------------------------------------------|
| Owning a client inside a `qb::Actor`: `onInit()`, `Actor::spawn`, cancellation, shutdown | [A Redis actor](./actors.md)                        |
| Connecting, URIs, `with_resp3()` for RESP3, `reset()`, auto-reconnect, TLS verification | [Connection](./connection.md)                       |
| Coroutine versus callback, `Reply<T>`, `ok()` / `result()` / `error()`                  | [Command execution](./commands_overview.md)         |
| Callback batching, `pending_reply_count()`, `tcp::pipeline`, event-loop drain semantics | [Pipelining and `await()`](./pipeline_and_await.md) |
| `ok() == false` on Redis errors; no exceptions for command errors                       | [Error handling](./error_handling.md)               |

### Suggested reading order

1. **[A Redis actor](./actors.md).** Where the client lives decides which calls are legal in every page after this one.
2. **[Connection](./connection.md).** URIs, the connect awaiter, TLS, retry, and what a dropped link does to work in flight.
3. **[Command execution](./commands_overview.md).** How a method becomes RESP and how `Reply<T>` comes back.
4. **[Error handling](./error_handling.md).** Read it once you are past the happy path — Redis errors are `ok() == false`, never exceptions.
5. **[Pipelining and `await()`](./pipeline_and_await.md).** Only if you use the callback form outside an actor.

Then use the catalogue below as reference. You are not expected to read it.

## Command groups

Each group is a CRTP mixin composed into the client. Method names are lowercase Redis verbs, with a few deliberate
renames to avoid C++ standard-library and keyword collisions: `COPY` → `copyKey`, `SORT` → `sortKey` / `sortKeyStore` /
`sortKeyRo` (and `sortKeyGet` / `sortKeyRoGet` for `GET` patterns), `MOVE` → `move` (Redis `MOVE`, distinct from
`copyKey`).

| Group        | Page                                                   | Commands                                                                                                                                                                                                                                                                                                                                                                                                                                       |
|--------------|--------------------------------------------------------|------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------|
| Connection   | [connection.md](./connection.md)                       | `AUTH`, `ECHO`, `HELLO`, `PING`, `QUIT`, `RESET`, `SELECT`, `SWAPDB`                                                                                                                                                                                                                                                                                                                                                                           |
| String       | [string_commands.md](./string_commands.md)             | `APPEND`, `DECR`, `DECRBY`, `GET`, `GETDEL`, `GETEX`, `GETRANGE`, `GETSET`, `INCR`, `INCRBY`, `INCRBYFLOAT`, `LCS`, `MGET`, `MSET`, `MSETNX`, `PSETEX`, `SET`, `SETEX`, `SETNX`, `SETRANGE`, `STRLEN`, `SUBSTR`                                                                                                                                                                                                                                |
| Key          | [key_commands.md](./key_commands.md)                   | `COPY` (`copyKey`), `DEL`, `DUMP`, `EXISTS`, `EXPIRE`, `EXPIREAT`, `EXPIRETIME`, `KEYS`, `MIGRATE`, `MOVE`, `OBJECT`, `PERSIST`, `PEXPIRE`, `PEXPIREAT`, `PEXPIRETIME`, `PTTL`, `RANDOMKEY`, `RENAME`, `RENAMENX`, `RESTORE`, `SCAN`, `SORT` (`sortKey`/`sortKeyStore`/`sortKeyRo`/`sortKeyGet`/`sortKeyRoGet`), `TOUCH`, `TTL`, `TYPE`, `UNLINK`, `WAIT`, `WAITAOF`                                                                                                       |
| List         | [list_commands.md](./list_commands.md)                 | `BLMOVE`, `BLMPOP`, `BLPOP`, `BRPOP`, `BRPOPLPUSH`, `LINDEX`, `LINSERT`, `LLEN`, `LMOVE`, `LMPOP`, `LPOP`, `LPOS`, `LPUSH`, `LPUSHX`, `LRANGE`, `LREM`, `LSET`, `LTRIM`, `RPOP`, `RPOPLPUSH`, `RPUSH`, `RPUSHX`                                                                                                                                                                                                                                |
| Hash         | [hash_commands.md](./hash_commands.md)                 | `HDEL`, `HEXISTS`, `HGET`, `HGETALL`, `HINCRBY`, `HINCRBYFLOAT`, `HKEYS`, `HLEN`, `HMGET`, `HMSET`, `HSCAN`, `HSET`, `HSETNX`, `HSTRLEN`, `HVALS`                                                                                                                                                                                                                                                                                              |
| Set          | [set_commands.md](./set_commands.md)                   | `SADD`, `SCARD`, `SDIFF`, `SDIFFSTORE`, `SINTER`, `SINTERCARD`, `SINTERSTORE`, `SISMEMBER`, `SMEMBERS`, `SMISMEMBER`, `SMOVE`, `SPOP`, `SRANDMEMBER`, `SREM`, `SSCAN`, `SUNION`, `SUNIONSTORE`                                                                                                                                                                                                                                                 |
| Sorted set   | [sorted_set_commands.md](./sorted_set_commands.md)     | `BZMPOP`, `BZPOPMAX`, `BZPOPMIN`, `ZADD`, `ZCARD`, `ZCOUNT`, `ZDIFF`, `ZDIFFSTORE`, `ZINCRBY`, `ZINTER`, `ZINTERCARD`, `ZINTERSTORE`, `ZLEXCOUNT`, `ZMPOP`, `ZMSCORE`, `ZPOPMAX`, `ZPOPMIN`, `ZRANDMEMBER`, `ZRANGE`, `ZRANGEBYLEX`, `ZRANGEBYSCORE`, `ZRANGESTORE`, `ZRANK`, `ZREM`, `ZREMRANGEBYLEX`, `ZREMRANGEBYRANK`, `ZREMRANGEBYSCORE`, `ZREVRANGE`, `ZREVRANGEBYLEX`, `ZREVRANGEBYSCORE`, `ZREVRANK`, `ZSCAN`, `ZSCORE`, `ZUNIONSTORE` |
| HyperLogLog  | [hyperloglog_commands.md](./hyperloglog_commands.md)   | `PFADD`, `PFCOUNT`, `PFMERGE`                                                                                                                                                                                                                                                                                                                                                                                                                  |
| Bitmap       | [bitmap_commands.md](./bitmap_commands.md)             | `BITCOUNT`, `BITFIELD`, `BITFIELD_RO`, `BITOP`, `BITPOS`, `GETBIT`, `SETBIT`                                                                                                                                                                                                                                                                                                                                                                   |
| Stream       | [stream_commands.md](./stream_commands.md)             | `XACK`, `XADD`, `XAUTOCLAIM`, `XCLAIM`, `XDEL`, `XGROUP CREATE`, `XGROUP CREATECONSUMER`, `XGROUP DELCONSUMER`, `XGROUP DESTROY`, `XGROUP SETID`, `XINFO`, `XLEN`, `XPENDING`, `XRANGE`, `XREAD`, `XREADGROUP`, `XREVRANGE`, `XTRIM`                                                                                                                                                                                                           |
| Pub/Sub      | [publish_commands.md](./publish_commands.md)           | `PUBLISH`                                                                                                                                                                                                                                                                                                                                                                                                                                      |
| Subscription | [subscription_commands.md](./subscription_commands.md) | `SUBSCRIBE`, `PSUBSCRIBE`, `UNSUBSCRIBE`, `PUNSUBSCRIBE`, `SSUBSCRIBE`, `SUNSUBSCRIBE` — drive through `tcp::cb_consumer` or `tcp::co_consumer`                                                                                                                                                                                                                                                                                                                              |
| Transaction  | [transaction_commands.md](./transaction_commands.md)   | `MULTI`, `EXEC`, `DISCARD`, `WATCH`, `UNWATCH`                                                                                                                                                                                                                                                                                                                                                                                                 |
| Scripting    | [scripting_commands.md](./scripting_commands.md)       | `EVAL`, `EVALSHA`, `EVAL_RO` (`evalRo`), `EVALSHA_RO` (`evalshaRo`), `SCRIPT DEBUG`, `SCRIPT EXISTS`, `SCRIPT FLUSH`, `SCRIPT KILL`, `SCRIPT LOAD`                                                                                                                                                                                                                                                                                             |
| Function     | [function_commands.md](./function_commands.md)         | `FCALL`, `FCALL_RO`, `FUNCTION DELETE`, `FUNCTION DUMP`, `FUNCTION FLUSH`, `FUNCTION KILL`, `FUNCTION LIST`, `FUNCTION LOAD`, `FUNCTION RESTORE`, `FUNCTION STATS`                                                                                                                                                                                                                                                                             |
| Server       | [server_commands.md](./server_commands.md)             | `CLIENT`, `COMMAND`, `CONFIG`, `DBSIZE`, `DEBUG`, `FAILOVER`, `FLUSHALL`, `FLUSHDB`, `INFO`, `LATENCY`, `MEMORY`, `MONITOR`, `ROLE`, `SHUTDOWN`, `SLOWLOG`, `TIME`, and more                                                                                                                                                                                                                                                                   |
| ACL          | [acl_commands.md](./acl_commands.md)                   | `ACL CAT`, `ACL DELUSER`, `ACL DRYRUN`, `ACL GENPASS`, `ACL GETUSER`, `ACL LIST`, `ACL LOAD`, `ACL LOG`, `ACL SAVE`, `ACL SETUSER`, `ACL USERS`, `ACL WHOAMI`                                                                                                                                                                                                                                                                                  |
| Cluster      | [cluster_commands.md](./cluster_commands.md)           | `ASKING`, `CLUSTER` (ADDSLOTS, ADDSLOTSRANGE, COUNT-FAILURE-REPORTS, DELSLOTS, DELSLOTSRANGE, FLUSHSLOTS, INFO, KEYSLOT, LINKS, MEET, MYID, NODES, REPLICAS, RESET, SETSLOT, SHARDS, SLAVES, SLOTS), `READONLY`, `READWRITE`                                                                                                                                                                                                                   |
| Module       | [module_commands.md](./module_commands.md)             | `MODULE LIST`, `MODULE LOAD`, `MODULE UNLOAD`                                                                                                                                                                                                                                                                                                                                                                                                  |
| Geo          | [geo_commands.md](./geo_commands.md)                   | `GEOADD`, `GEODIST`, `GEOHASH`, `GEOPOS`, `GEORADIUS`, `GEORADIUSBYMEMBER`, `GEOSEARCH`                                                                                                                                                                                                                                                                                                                                                        |

## Pitfalls

- **Auto-reconnect does not replay work.** On disconnect, all pending replies fail and predicted subscription state is
  cleared. After a reconnect you must re-issue any in-flight commands yourself; the configured handshake and a consumer's
  confirmed subscriptions are what is replayed (`redis.h:3396-3459,5031-5032,5056-5072`).
- **`set_command_timeout` drops the connection.** It is a health watchdog, not a per-command deadline: because FIFO
  pipelining cannot fail one mid-queue command without desyncing later replies, tripping the deadline disconnects and
  fails every pending command (`redis.h:3278-3295,3233-3269`).
- **Auto-iterating scanners and `hvals` are callback-only.** All four no-cursor overloads — key-space `scan` plus
  `sscan` / `zscan` / `hscan` — and multi-key `hvals` buffer the whole result and fire the callback once; there is no
  coroutine form, so `co_await redis.scan("prefix*")` does not compile (only the cursor-taking
  `scan(cursor, pattern, count)` is awaitable), and a throwing callback is caught and logged, not propagated
  (`key_commands.h:627-636`, `:605`, `:112-116`, `set_commands.h:110-111`, `hash_commands.h:687-698,889-896`).
- **Empty required arguments resolve as a failed `Reply`, not a bad frame.** A required-variadic / required-collection
  command with nothing to act on (`del` / `exists` / `touch` / `unlink` with no keys, `lpush` / `rpush`, `sadd` / `srem`,
  `sdiffstore` / `sinterstore` / `sunionstore`, `hdel` / `hmget` / `hmset`, `zmpop` / `bzmpop`, `geoadd`, `pfcount` /
  `pfmerge`, `script exists`) sends no frame and resolves the callback / awaiter with `ok() == false` and a reason in
  `error()` via `fail_client` (`set_commands.h:163-164`, `reply.h:1770-1774`). Any other command (`mget`, `zadd`, `zrem`,
  `zunionstore`, `xdel`, `blpop`, …) is sent as given: the server answers its own error, and inside MULTI that error
  aborts the EXEC.
- **Every argument guard resolves the callback.** There is no silent no-op left: a command rejected client-side
  (empty key/member/field, empty key pack, a count below 1, …) invokes the callback — and resumes the coroutine —
  with `ok() == false` and a reason in `error()`, via `fail_client`. The single-argument guards on `scard` /
  `sismember` / `smembers` / `smove` / `spop` / `srandmember` / `{s,h,z}scan` / `lpos` used to return silently, which
  left the callback unfired and parked the coroutine form forever; they now behave like the rest.
- **Multi-stream `xread` / `xreadgroup` throw.** When `keys` is empty or `keys.size() != ids.size()` the callback form
  throws `std::invalid_argument` from the call, the coroutine form from its `co_await` — catch it; it is not delivered as
  a `Reply` error (
  `stream_commands.h:538-539,449-450`).
- **`GETEX` unit asymmetry.** The integer overload uses `EX` (seconds) while the `std::chrono::milliseconds` overload
  uses `PX` (milliseconds) — unlike `SET`, whose integer and chrono overloads both use milliseconds (
  `string_commands.h:594,890,906`).

## Examples as specification

The integration tests under [`../tests/`](../tests/) are executable documentation and run in both RESP2 and RESP3 modes.
When a signature or behavior is unclear, grep a test and read it — for example `integration/connection/pipeline.cpp` drives `connect` /
`flushall` through `qb::io::async::run_sync` (`tests/integration/connection/pipeline.cpp:432-433`).

## See also

- [`../README.md`](../README.md) — module positioning, build matrix, and quickstart.
- [`qb/README.md`](https://github.com/isndev/qb/blob/main/README.md) — the qb framework this module builds on.
- The qb framework [`readme/`](https://github.com/isndev/qb/tree/main/readme/) — `qb-io` async, coroutines, and `run_sync`.
