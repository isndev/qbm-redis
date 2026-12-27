# Transaction commands (MULTI/EXEC)

> **Audience:** Adopter · **Status:** stable · **Verified-against:** qbm-redis @ qb 3.3.0 (C++20 default, C++23
> supported)

Reference for the transaction command group — `MULTI`, `EXEC`, `DISCARD`, `WATCH`, and `UNWATCH` — together with the
client-side `is_in_multi()` hint that tracks whether a transaction is open.

**Prerequisites:** [connection.md](./connection.md) (you need a connected
client), [commands_overview.md](./commands_overview.md) (coroutine vs. callback forms) — **See also:
** [pipeline_and_await.md](./pipeline_and_await.md), [scripting_commands.md](./scripting_commands.md), [error_handling.md](./error_handling.md)

**Include:** `#include <qbm/redis/redis.h>` — every type below lives in namespace `qb::redis`.

`qbm-redis` is a compiled qb module (`qbm::redis`); pull it in with `add_subdirectory(qb)` →
`qb_load_modules("<path>/qbm")` → `target_link_libraries(app PRIVATE qbm::redis)`. The transaction surface is template
code in `qb::redis::transaction_commands<Derived>`, mixed into the client through `<qbm/redis/redis.h>`; link the target
rather than adding the include directory by hand.

---

## Summary

A Redis transaction batches a set of commands so the server runs them sequentially and atomically: once `EXEC` starts,
no other client's command interleaves. You open a transaction with `multi()`, send the commands you want to queue, then
close it with `exec<Result>()` (run the batch) or `discard()` (drop the batch). `watch()`/`unwatch()` add optimistic
locking: if a watched key changes before `EXEC`, the whole transaction is aborted and `EXEC` reports failure.

Every method in this group exists in two forms, like the rest of the client:

- **Coroutine** — `co_await redis.multi()` yields a `Reply<status>`; `co_await redis.exec<Result>()` yields a
  `Reply<std::vector<Result>>`.
- **Callback** — `redis.multi(cb)` and `redis.exec<Result>(cb)` take an invocable receiving the same `Reply` by rvalue
  and return the client by reference (chainable, pipelined).

The client also exposes `is_in_multi()`, a **client-side** boolean it sets on a successful `MULTI` and clears on `EXEC`/
`DISCARD`. It is a local hint, not a server query — see [Client-side MULTI state](#client-side-multi-state).

<!-- src: qbm/redis/src/qbm/redis/commands/transaction_commands.h:263-486 -->

---

## Concepts

### Transaction lifecycle

The client moves through three states; `is_in_multi()` is `true` only in the middle one:

```mermaid
stateDiagram-v2
    [*] --> Idle
    Idle --> Watching: WATCH key(s)
    Watching --> Idle: UNWATCH
    Idle --> InMulti: MULTI — is_in_multi() = true
    Watching --> InMulti: MULTI (watch set carries in)
    InMulti --> InMulti: queued command (server replies QUEUED)
    InMulti --> Idle: EXEC ok / EXEC aborted / DISCARD — is_in_multi() = false
    note right of InMulti
        Aborted EXEC = a watched key changed; Reply.ok() == false, retry the block
    end note
```

### Atomicity and queuing

After a successful `MULTI`, the commands you send are **queued on the server** rather than executed. Redis answers each
queued command with a `+QUEUED` status; the real per-command results arrive as one array when `EXEC` runs. `EXEC`
executes every queued command in order, with no other client's command interleaved. `DISCARD` throws the queue away
without running anything.

This client pipelines over a single connection (see [pipeline_and_await.md](./pipeline_and_await.md)), so "send the
commands you want to queue" means: issue the ordinary command calls (`redis.set(...)`, `redis.lpush(...)`, …) between
`multi()` and `exec<Result>()`. Each enqueues its reply handler as usual; while the transaction is open those
intermediate replies are the `QUEUED` acknowledgements.

### Optimistic locking with WATCH

`watch()` marks keys for conditional execution. If any watched key is modified by **another** client between the `WATCH`
and the `EXEC`, the server aborts the transaction: `EXEC` returns a nil array and the resulting `Reply` has
`ok() == false`. This is check-and-set (CAS) without holding a lock — you retry the whole sequence on abort.
`unwatch()` (or any `EXEC`/`DISCARD`) clears the watched set for the connection.

<!-- src: qbm/redis/tests/integration/transaction/transaction-multi-exec.cpp:149-193 -->

### Reply types

| Command        | Coroutine yields             | Callback receives               |
|----------------|------------------------------|---------------------------------|
| `multi`        | `Reply<status>`              | `Reply<status> &&`              |
| `exec<Result>` | `Reply<std::vector<Result>>` | `Reply<std::vector<Result>> &&` |
| `discard`      | `Reply<status>`              | `Reply<status> &&`              |
| `watch`        | `Reply<status>`              | `Reply<status> &&`              |
| `unwatch`      | `Reply<status>`              | `Reply<status> &&`              |

`qb::redis::status` (defined in `src/qbm/redis/types.h:564`) wraps a Redis simple-string reply such as `"OK"`. It converts to `bool` (
`true` when the string is `"OK"`), to `std::string`, and exposes `.str()` and `.ok()`. Read the outcome through the
surrounding `Reply`: `reply.ok()` for success, `reply.result()` (alias `reply.value()`) for the payload, `reply.error()`
for the message on failure.

For `exec<Result>`, you pick `Result` to match what your queued commands return. A transaction of `SET` commands returns
status strings, so `exec<std::string>()` yields a `std::vector<std::string>` of `"OK"` values — one element per queued
command, in order.

<!-- src: qbm/redis/src/qbm/redis/types.h:564-615, qbm/redis/src/qbm/redis/reply.h:1345-1675 -->

> **Time units:** No method in this group takes a time argument. Connect and command timeouts and the `RetryPolicy`
> delays are `qb::duration` and live on the client, not here. Redis command arguments that *do* carry time (for example
`EXPIRE` in seconds, `PEXPIRE` in milliseconds) keep their native units when queued inside a transaction, exactly as
> they do outside one — see [key_commands.md](./key_commands.md). That native-unit split is a documented boundary, not
> an
> inconsistency.

---

## Commands

### `MULTI`

Marks the start of a transaction block. Commands sent afterward are queued, not executed. O(1).

```cpp
// Coroutine
auto multi();                                  // -> Reply<status>

// Callback (Func invocable with Reply<status>&&); returns Derived&
template <typename Func> Derived &multi(Func &&func);
```

A successful `multi()` sets the client-side `is_in_multi()` flag. The callback overload sets the flag from `reply.ok()`
*before* invoking your callback.

<!-- src: qbm/redis/src/qbm/redis/commands/transaction_commands.h:272-292 -->

### `EXEC`

Executes every command queued since `MULTI`, atomically, and clears the client-side transaction flag. Returns one reply
per queued command, in order. O(N) for N queued commands.

```cpp
// Coroutine
template <typename Result> auto exec();        // -> Reply<std::vector<Result>>

// Callback; returns Derived&
template <typename Result, typename Func> Derived &exec(Func &&func);
```

If `WATCH` detected a change, the server aborts and `EXEC` yields a `Reply` with `ok() == false`; inspect
`reply.error()` and retry the sequence.

```cpp
#include <qbm/redis/redis.h>
#include <qb/io/async.h>
#include <qb/io/async/coroutine.h>

qb::io::async::task<void> run_tx(qb::redis::tcp::client &redis) {
    // Open the transaction.
    auto multi_reply = co_await redis.multi();        // Reply<status>
    if (!multi_reply.ok()) {
        qb::io::cout() << "MULTI failed: " << multi_reply.error() << '\n';
        co_return;
    }
    // is_in_multi() is now true; these are queued server-side (QUEUED acks).
    (void)co_await redis.set("k1", "value1");
    (void)co_await redis.set("k2", "value2");

    // Run the batch. Two queued SETs -> two status replies.
    auto exec_reply = co_await redis.exec<std::string>();  // Reply<std::vector<std::string>>
    if (exec_reply.ok()) {
        const auto &results = exec_reply.result();   // {"OK", "OK"}
        qb::io::cout() << "executed " << results.size() << " commands\n";
    } else {
        // Aborted (e.g. a watched key changed) or a protocol error.
        qb::io::cout() << "EXEC failed: " << exec_reply.error() << '\n';
    }
}
```

<!-- src: qbm/redis/tests/integration/transaction/transaction-multi-exec.cpp:54-108, 344-360 -->

> **Mixed replies.** `exec<Result>()` decodes the EXEC array into a homogeneous `std::vector<Result>`, which is the
> right shape when every queued command returns the same type: one reply that is no `Result`, a command's error
> included, makes the whole reply `ok() == false`, although the server committed the transaction. When the replies
> differ, or a command may fail, call `exec<qb::redis::pipeline_result>()`: it is `ok()` whenever the transaction was
> committed, with one summary a command, in order (`size`, `error_count`, `all_succeeded`).

The values themselves are move-only and stay in the EXEC array, at the same index:

```cpp
auto ran = co_await redis.exec<qb::redis::pipeline_result>();  // SET, INCR, LPUSH on a string
if (ran.ok()) {                                                // committed: do not run it again
    const auto &values = ran.raw()->as_array();
    if (ran.result()[1].all_succeeded)
        qb::io::cout() << "counter: " << values[1]->as_integer().value << '\n';
    if (!ran.result()[2].all_succeeded)
        qb::io::cout() << "LPUSH: " << values[2]->get_error_message() << '\n';
} else if (ran.raw() && ran.raw()->is_null()) {
    // aborted: a watched key changed, nothing ran
}
```

<!-- src: qbm/redis/src/qbm/redis/types.h:457-469, qbm/redis/src/qbm/redis/reply.cpp:570-610 -->

### `DISCARD`

Flushes the queued commands without executing them, and clears the client-side transaction flag. O(1).

```cpp
// Coroutine
auto discard();                                // -> Reply<status>

// Callback; returns Derived&
template <typename Func> Derived &discard(Func &&func);
```

```cpp
auto multi_reply = co_await redis.multi();
(void)co_await redis.set("k", "value");        // queued, never applied

auto discard_reply = co_await redis.discard(); // Reply<status>
// discard_reply.ok() == true; redis.is_in_multi() == false; "k" unchanged.
```

<!-- src: qbm/redis/tests/integration/transaction/transaction-multi-exec.cpp:110-147 -->

### `WATCH key [key ...]`

Marks keys for optimistic execution. If any watched key changes before `EXEC`, the next `EXEC` aborts. O(1) per key. Two
argument shapes: a single key, and a vector of keys.

```cpp
// Coroutine
auto watch(const std::string &key);                  // -> Reply<status>
auto watch(const std::vector<std::string> &keys);    // -> Reply<status>

// Callback; returns Derived&
template <typename Func> Derived &watch(Func &&func, const std::string &key);
template <typename Func> Derived &watch(Func &&func, const std::vector<std::string> &keys);
```

**Client-side validation.** An empty key (or an empty key list) is rejected *before* any request is sent: the call
completes immediately with `ok() == false` and `error()` containing `"empty"`. This never reaches the server and never
throws — it is delivered as a failed `Reply`.

```cpp
// Single key
auto w1 = co_await redis.watch("balance");           // Reply<status>

// Multiple keys
auto w2 = co_await redis.watch(std::vector<std::string>{"balance", "ledger"});

// Empty key -> failed Reply, no request sent.
auto bad = co_await redis.watch("");
// bad.ok() == false; bad.error() == "Key cannot be empty"
```

<!-- src: qbm/redis/src/qbm/redis/commands/transaction_commands.h:361-433, qbm/redis/tests/integration/transaction/transaction-multi-exec.cpp:149-193 -->

The full CAS loop — watch, read, transact, retry on abort:

```cpp
auto w = co_await redis.watch("balance");
if (!w.ok()) { /* empty key, etc. */ co_return; }

// ... read "balance", compute the new value ...

auto m = co_await redis.multi();
(void)co_await redis.set("balance", new_value);
auto ex = co_await redis.exec<std::string>();
if (!ex.ok()) {
    // Another client changed "balance" after WATCH: aborted. Retry the whole block.
}
```

<!-- src: qbm/redis/tests/integration/transaction/transaction-multi-exec.cpp:149-291 -->

### `UNWATCH`

Clears all watched keys for the connection. O(1). `EXEC` and `DISCARD` also clear the watch set, so an explicit
`UNWATCH` is only needed when you decide not to run a transaction after watching.

```cpp
// Coroutine
auto unwatch();                                // -> Reply<status>

// Callback; returns Derived&
template <typename Func> Derived &unwatch(Func &&func);
```

```cpp
auto w = co_await redis.watch("balance");
// ... decide not to proceed ...
auto u = co_await redis.unwatch();             // Reply<status>; "balance" no longer watched
```

<!-- src: qbm/redis/src/qbm/redis/commands/transaction_commands.h:435-461, qbm/redis/tests/integration/transaction/transaction-multi-exec.cpp:293-342 -->

### Callback form

The callback overloads mirror the coroutine ones; they take the callback first and return the client for chaining.
Who drains the queue depends on whose thread the loop is on: **inside an actor, nobody — the `VirtualCore`'s own loop
pass does it, and calling `await()` there stops every actor on the core** ([actors.md](./actors.md#callbacks-inside-an-actor)).
In a `main()`, a test or a script, `await()` is the drain (see [pipeline_and_await.md](./pipeline_and_await.md)).

```cpp
#include <qbm/redis/redis.h>

redis.multi([](qb::redis::Reply<qb::redis::status> &&r) {
    // r.ok() is true once MULTI succeeded.
});
redis.set([](qb::redis::Reply<qb::redis::status> &&) {}, "k1", "a");  // queued
redis.exec<std::string>([](qb::redis::Reply<std::vector<std::string>> &&r) {
    if (r.ok()) { /* r.result() holds one status per queued command */ }
});
redis.await();   // main/test/script only: spins the loop until every handler has fired
```

<!-- src: qbm/redis/src/qbm/redis/commands/transaction_commands.h:285-292,320-327 -->

---

## Client-side MULTI state

The client keeps a private boolean, set on a successful `MULTI` and cleared on `EXEC`/`DISCARD`, surfaced through two
members:

```cpp
bool is_in_multi() const;                 // true while a transaction is open (client-side hint)
void reset_transaction_state() noexcept;  // force-clear the hint
```

`is_in_multi()` is a **local hint**, not a round-trip to the server. The client sets it from the `MULTI` reply's `ok()`
-- unless an `EXEC`, a `DISCARD` or a `reset()` was submitted after that `MULTI` -- and clears it when `EXEC`/`DISCARD`
is issued; it does not re-query Redis. When the link is lost the client clears it before it fails the pending reply
handlers, so the flag does not linger as stale `true` after the server-side transaction is gone, and `reset()` clears it
too -- on the client or through `retrying()` / `following_redirects()` -- since the server discards an open transaction
on `RESET`. After a reconnect, treat the connection as having **no** transaction open — re-issue `MULTI` if you need
one.

A `MULTI`, an `EXEC`, a `DISCARD` or a `RESET` **refused within its call** -- `std::bad_alloc` thrown, or the callback told
before the call returns, as while a `MONITOR` owns the connection -- never left: the transaction is as it was, open or
not, and `is_in_multi()` says so, in that callback already (3.4, Huly QB-1284). End it with another `exec()` or
`discard()`.

> `reset_transaction_state()` is one of three same-named `reset` surfaces in the client; do not confuse it with the
> others: the protocol-level `redis<IO_>::reset()` (parser reset, `redis.h:227-230`) and the server-facing `RESET` command
> in [connection.md](./connection.md) (`connection_commands.h:308-333`). This one only clears the client-side MULTI flag.

<!-- src: qbm/redis/src/qbm/redis/commands/transaction_commands.h:250-260,474-486, qbm/redis/src/qbm/redis/redis.h:3398-3399 -->

---

## Pitfalls

- **An aborted `EXEC` is not an exception.** When a watched key changed, `exec<Result>()` returns a `Reply` with
  `ok() == false`, not a thrown error. Branch on `reply.ok()` and retry the whole watch/multi/exec block; do not assume
  success.
- **`is_in_multi()` can lie after a drop.** It is a client-side hint. The client clears it when the link is lost, but
  never assume the *server* still holds a transaction after a reconnect — re-issue `MULTI`.
- **`exec<Result>()` is homogeneous.** It decodes every sub-reply as `Result`, and one that is not fails the whole
  reply although the transaction was committed: a program that retries on `ok() == false` runs it twice. For mixed
  types, or commands that may fail, use `exec<qb::redis::pipeline_result>()` and read the values from `raw()`.
- **Empty `WATCH` is a failed reply, not a throw.** `watch("")` and `watch(std::vector<std::string>{})` short-circuit to
  `ok() == false` with `error()` mentioning `"empty"`, sending nothing. Check `ok()` rather than relying on an
  exception.
- **The client is not thread-safe.** A transaction spans several round-trips on one connection. Drive a given client
  from a single I/O thread / strand; concurrent accessors corrupt the reply FIFO and the MULTI state.
- **Queued commands report `QUEUED`, not their final result.** Between `MULTI` and `EXEC`, the intermediate replies are
  server acknowledgements. The real results arrive only in the array from `EXEC`.
- **`+QUEUED` breaks a typed reply in three different ways, and two of them are silent.** `+QUEUED` is a RESP
  *SimpleString*, and nothing in the client special-cases it, so what a queued command's `Reply<T>` reports depends
  entirely on whether `T` can be built from a string:
  - `std::string` and `std::optional<std::string>` (`get`, `getset`, …) — **`ok() == true`, carrying the literal
    `"QUEUED"`**. Silent: there is no signal at any level.
  - `qb::redis::status` (what `set`, `mset`, … return) — **`Reply::ok() == true`** as well. Only the *inner*
    `status::ok()` is false, because `"QUEUED" != "OK"`, so it is silent unless you check that second level.
  - `long long`, `bool`, `double`, and any container — `ok() == false` with a parse error. Loud.
  Do not read an intermediate reply's value. `is_in_multi()` tells you whether you are looking at one.
- **An aborted `EXEC` is not distinguishable from a decode error by `ok()` alone.** A WATCH abort answers RESP Null,
  which is not an array, so `exec<Result>()` fails to decode it and produces exactly the same `ok() == false` shape a
  malformed reply would. The discriminator is the raw value: `reply.raw() && reply.raw()->is_null()`. The null check on
  `raw()` is not optional — it is `nullptr` on the disconnect and client-failure paths, where dereferencing it crashes.

---

## See also

- [pipeline_and_await.md](./pipeline_and_await.md) — the reply queue that `MULTI`/`EXEC` build on.
- [scripting_commands.md](./scripting_commands.md) — `EVAL`/Lua scripts, the atomic alternative when you need
  server-side logic.
- [key_commands.md](./key_commands.md) — `EXPIRE` (seconds) vs. `PEXPIRE` (milliseconds), the native-unit boundary
  referenced above.
- [error_handling.md](./error_handling.md) — `Reply::ok()`, `Reply::error()`, and disconnect semantics.
- [connection.md](./connection.md) — the client `RESET` command and connection lifecycle.
