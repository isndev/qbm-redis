# Error handling

> **Audience:** Adopter · **Status:** stable · **Verified-against:** qbm-redis @ qb 3.3.0 (C++20 default, C++23
> supported)

How `qbm-redis` reports failures: the RESP reply model, the `Reply<T>` error result you check instead of catching, where
the few exceptions live (the parse seam), and the two protocol-level containment mechanisms — the `noexcept` `onMessage`
boundary and the sticky parser fault on a corrupt frame — that keep a hostile or misconfigured server from terminating
your actor.

**Prerequisites:** [connection.md](./connection.md) (you need a connected
client), [commands_overview.md](./commands_overview.md) (how commands run) — **See also:
** [pipeline_and_await.md](./pipeline_and_await.md), [subscription_commands.md](./subscription_commands.md), [transaction_commands.md](./transaction_commands.md)

**Include:** `#include <qbm/redis/redis.h>` — every type below lives in namespace `qb::redis` (the parser types in
`qb::redis::parser`).

`qbm-redis` is a compiled qb module (`qbm::redis`); pull it in with `add_subdirectory(qb)` →
`qb_load_modules("<path>/qbm")` → `target_link_libraries(app PRIVATE qbm::redis)`. Almost all of the surface is template
code in `<qbm/redis/redis.h>`; only `redis.cpp`, `reply.cpp`, `server_reply.cpp` and `metrics.cpp` compile into the
archive. Do not add the include directory by hand — link the target.

---

## Summary

`qbm-redis` does not throw for ordinary Redis failures. Every command — coroutine or callback — delivers its outcome
through a `qb::redis::Reply<T>`. You test `reply.ok()` (or `if (reply)`) and read `reply.error()` on failure; you never
wrap a `co_await` in `try`/`catch` to handle a `WRONGTYPE` or a dropped connection.

There are three places a failure can originate, and all three converge on the same `Reply<T>`:

- **Redis command errors** — the server answers a command with a RESP error frame (`-WRONGTYPE`, `-NOAUTH`,
  `-ERR syntax error`, a cluster `-MOVED`/`-ASK` redirect). The client translates this into `Reply{ok=false}` with the
  server's message in `reply.error()`. No exception is thrown.
- **Reply-shape and parse errors** — the reply arrives intact but does not match the C++ type you asked for (an
  `INTEGER` reply parsed as a `double`, a truncated array). The typed parsers throw `qb::redis::ProtoError` /
  `ReplyParseError` internally, but the dispatch layer catches them at the boundary and converts them to
  `Reply{ok=false}`. You still only check `ok()`.
- **Connection and timeout failures** — the socket drops, or a command exceeds `command_timeout`. Every pending reply is
  failed with `Reply{ok=false}` and an `error()` of `"disconnected"` or `"command timed out"`.

All three origins converge on the one `Reply<T>` channel — you only ever check `ok()`:

```mermaid
flowchart TD
    A["Redis command error<br/>(-WRONGTYPE, -NOAUTH, -MOVED…)"] --> X["Reply{ok=false}<br/>error() = message string"]
    B["reply-shape / parse mismatch<br/>(throws ProtoError / ReplyParseError…)"] --> CB["caught at parse seam<br/>(dispatcher catches const Error&)"] --> X
    C["connection drop / command_timeout"] --> X
    OK["successful decode"] --> Y["Reply{ok=true}<br/>result() = value"]
    X --> Z["caller: if (reply) / reply.ok()"]
    Y --> Z
```

Underneath, two containment mechanisms guarantee a server can never crash your process: the protocol `onMessage`
dispatch is `noexcept` and catches everything, and a structurally corrupt frame faults the streaming parser into a
sticky error state that tears the connection down instead of looping forever on a byte it cannot advance past.

The per-command failure message is a `std::string` you read through `reply.error()`. The exception classes (`Error`,
`ProtoError`, `CommandError`, …) exist for the internal parse seam; in adopter code you read strings, not catch types.
Do not confuse that string with `qb::redis::error` — a distinct struct (`src/qbm/redis/types.h:629-632`) that is the pub/sub consumer's
error *event* (`{std::string what; reply_ptr raw;}`), delivered to a consumer's `on_error` callback, not to a command
reply.

---

## Concepts

### The reply model: `Reply<T>`

<!-- src: qbm/redis/src/qbm/redis/reply.h:1345-1482 -->

Every command returns a `Reply<T>`, where `T` is the decoded result type (`long long` for `INCR`,
`std::optional<std::string>` for `GET`, `std::vector<std::string>` for `LRANGE`, and so on).

```cpp
template <typename T>
struct Reply {
    bool        _ok{};       // true if the command succeeded (no Redis error, no parse error)
    T           _result{};   // decoded value, or documented aggregate partial results
    reply_ptr   _raw{};      // the raw parser::Value, for advanced inspection
    std::string _error{};    // owned error message — never a dangling view
};
```

The accessors you use:

| Call                               | Returns                                 | Meaning                                                                      |
|------------------------------------|-----------------------------------------|------------------------------------------------------------------------------|
| `reply.ok()` / `if (reply)`        | `bool`                                  | `true` when the command produced a usable result                             |
| `reply.result()` / `reply.value()` | `T&`                                    | the decoded value; aggregates may retain partial results after failure                           |
| `reply.value_or(fallback)`         | `T` (or element type for `optional<T>`) | the value, or `fallback` when `!ok()` or the optional is empty               |
| `reply.error()`                    | `std::string&`                          | the failure message; empty when `ok()`                                       |
| `reply.raw()`                      | `reply_ptr&`                            | the underlying `parser::Value`, for pipeline sub-replies and custom decoding |
| `reply.attributes()`               | `const parser::Map *`                    | borrowed outermost RESP3 metadata, or null when absent                       |

`Reply<T>` is the *only* outcome channel. `reply.error()` is a `std::string` that the dispatch layer copies before any
internal buffer is moved or freed, so it is always safe to read and store — it is never a view into reclaimed storage (
`reply.h:1361`, `reply.h:1699`).

RESP3 attributes decorate the underlying value without changing its typed result. The dispatcher unwraps
attributes before error classification, and generic nested decoders unwrap them for container elements too.
`raw()` retains the complete original tree. `attributes()` borrows its outermost metadata map without
merging nested blocks or copying them; its lifetime follows the raw owner. Of a temporary reply both give what they
hold instead, moved out: a `reply_ptr` and a `std::optional<parser::Map>` (since 3.4). A present empty map is distinct
from an absent map. Attribute traversal is iterative; nesting admission remains the configurable wire
parser's responsibility. A manually constructed attribute with no payload still maps to null for the JSON
targets and fails non-JSON decoding.

Automatic SCAN/SSCAN stop at their first failed page, retaining its message and the items already received.
Multi-key HVALS waits for all sub-replies, retaining the first explicit failure and successful sibling values.
Those aggregate replies have no single raw value. CONFIG GET and coroutine TIME reshape one response and
preserve that source response's error and raw value.

### Coroutine and callback paths return the same `Reply<T>`

<!-- src: qbm/redis/src/qbm/redis/redis.h:2778-2781 -->

The coroutine awaiter's `await_resume()` returns `Reply<T>` by value (`redis.h:2778-2781`). The callback overload invokes your
handler with `Reply<T>&&`. The check is identical on both paths:

```cpp
#include <qb/io/async.h>
#include <qb/io/async/coroutine.h>
#include <qbm/redis/redis.h>

// Coroutine path
qb::redis::tcp::client redis{qb::io::uri{"tcp://127.0.0.1:6380"}};
if (!co_await redis.connect())
    co_return; // connect() yields bool — check it before issuing commands

auto reply = co_await redis.incr("counter");
if (!reply) {
    LOG_WARN("[app] INCR failed: " << reply.error());
} else {
    long long n = reply.result();
}
```

```cpp
// Callback path — same Reply<T>, same checks
redis.incr([](qb::redis::Reply<long long> &&reply) {
    if (!reply.ok()) {
        LOG_WARN("[app] INCR failed: " << reply.error());
        return;
    }
    long long n = reply.result();
}, "counter");
```

### RESP error replies become `ok() == false`, not exceptions

<!-- src: qbm/redis/src/qbm/redis/reply.h:1682-1702,1710-1715,1719-1729 -->

When the server returns a RESP error frame, the reply dispatcher (`TReply::operator()`) recognizes it, copies the
message, and constructs `Reply{ok=false}` — it does *not* throw. A decorated reply is routed through the private
cold dispatch member to `decode<true>`, which unwraps before classifying the inner error. That failure keeps the
server message and outer raw value. The ordinary error path is:

```cpp
// reply.h, TReply::operator()
if (raw->is_error()) {
    std::string err_msg{raw->get_error_message()};  // copy before raw is moved
    func(Reply<T>{false, {}, std::move(raw), std::move(err_msg)});
    return;
}
```

So a `WRONGTYPE` against a key, a `NOAUTH` before authentication, or a script syntax error all surface as
`reply.ok() == false` with the server's text in `reply.error()`. This is a documented, deliberate contract: callers
branch on `ok()`, never on a caught exception (`reply.h:1700`).

Every error frame, a Redis Cluster redirect included, surfaces as `ok() == false` with the server's text in
`reply.error()`. `qb::redis::error_type(reply.error())` classifies it as `ReplyErrorType::MOVED`, `ASK` or `ERR`, and
`qb::redis::parse_redirection(reply.error())` reads a redirect's slot, host and port — `MOVED <slot> <host>:<port>` or
`ASK <slot> <host>:<port>` (Huly QB-129). The plain client does not follow a redirect; the `following_redirects()`
view below does.
See [cluster_commands.md](./cluster_commands.md).

<!-- src: qbm/redis/src/qbm/redis/reply.h:59-93 (ReplyErrorType, redirection, error_type, parse_redirection) -->

### The parse seam: where exceptions live, and why you never see them

<!-- src: qbm/redis/src/qbm/redis/reply.h:1682-1707,1710-1715,1719-1752 -->

The private `decode<Attributed>(reply_ptr&)` template handles typed replies. Its default `false` instantiation
calls `parse<T>(*raw)` for an ordinary value. Its `true` instantiation unwraps attributes, classifies an inner server
error, and otherwise calls public `parse<T>` on the underlying value. Both instantiations return `Reply<T>` prvalues
and contain decoding exceptions in the same catch clauses, preserving existing parse customizations. The
ordinary path passes its already-checked non-Attribute fact to the optimizer before invoking
the public parser; it does not skip public specializations, ADL conversion, or checks on nested values.

Parsing and message construction complete before ownership of the raw reply moves. A decode failure therefore
retains the original raw value. The operator invokes the callback after ordinary decoding returns; its private
`QB_NOINLINE` member does the same for attributed replies:

```cpp
// Ordinary path in TReply::operator(), after null/attribute/server-error branches:
func(decode(raw));

// Private cold member selected by operator() for Attribute replies:
QB_NOINLINE void
dispatch_attributed(reply_ptr &raw) {
    func(decode<true>(raw));
}
```

Neither callback invocation is inside a decoder catch. A callback exception propagates to the dispatch boundary
without being interpreted as a decode failure or causing a second callback.

The exception hierarchy (all in `reply.h`, all deriving from `qb::redis::Error : std::exception`):

| Class                                          | Thrown by                                                                                  | Meaning                                                                                                                                                                                                    |
|------------------------------------------------|--------------------------------------------------------------------------------------------|------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------|
| `ProtoError`                                   | `parse<double>` (`reply.h:413-438`; its error raised by `parse_double_mismatch`, `reply.cpp:130-134`), `parse_scan_reply` (`reply.h:670-717`), container parsers | reply shape is wrong (e.g. "not a double reply", odd-length flat array)                                                                                                                                    |
| `ReplyParseError` (: `ProtoError`)             | the typed `parse()` overloads: the primitives through their cold mismatch tails (`reply.cpp:103-127`), the containers in place (`reply.h:533,…`) | reply type does not match the expected type; the message names both                                                                                                                                        |
| `CommandError`                                 | the JSON parsers, `parse<json_value>` / `parse<qb::json>` (`reply.cpp:618,696`)            | a JSON command's reply was a server error                                                                                                                                                                  |
| `SecurityError`                                | `to_redis_string` (`reply.h:881,891`)                                                      | an outbound argument exceeds `REDIS_MAX_STRING_SIZE` (512 MB); caught where the command is serialized (`redis.h:2049-2101`), so the command fails with `"String too large"` and nothing reaches your call site (Huly QB-255) |
| `ConnectionError`, `AuthError`, `TimeoutError` | nothing (declared, currently unthrown)                                                     | reserved lifecycle types; connect/auth/deadline failures reach you as `reply.error()` strings (`"disconnected"`, `"command timed out"`), never as these exceptions — do not write `catch` clauses for them |

Because the dispatcher catches `const Error&` — and, as a backstop, any other `std::exception` (e.g. a `std::bad_alloc`
while materializing a large reply) or even a non-standard throw — these names matter for *reading the message text*, not
for `catch` blocks in your code: nothing thrown while decoding a reply escapes to your call site, it always becomes a
failed `Reply`. A user callback that throws is invoked only once; the dispatch boundary contains its exception after
the handler has left the reply FIFO. In practice the parsers avoid throwing standard exceptions at all anyway (e.g.
stream-id decoding parses each half with `qb::to_number<std::uint64_t>`, which returns `std::nullopt` rather than throwing
on an out-of-range or malformed value, and the parser folds that `nullopt` into a `ProtoError`) (`reply.h:1719-1752`, `reply.cpp:274-298`
stream-id path).

### Numeric-parse strictness

<!-- src: qbm/redis/src/qbm/redis/reply.h:413-438,670-717; qbm/redis/src/qbm/redis/parser/parser.h:911-978 -->

Numeric decoding is strict on purpose, at two layers. The RESP parser validates integers and doubles as it reads the
wire, and the typed `parse()` overloads re-validate when converting a string reply to a number.

- **Integers** accept an optional sign followed by digits. The overflow check has one special case for the
  exact spelling `-9223372036854775808`. As in 3.3.0, an extra leading zero on that spelling gives
  `INVALID_INTEGER` (`src/qbm/redis/parser/parser.h:579-589`).
- **Doubles** accept `inf`, `+inf`, `-inf` and `nan` explicitly. Other inputs must pass `std::from_chars` with
  full consumption. For example, `1.5junk` gives `INVALID_DOUBLE` (`src/qbm/redis/parser/parser.h:596-606`).
  The typed `parse<double>` also requires full consumption (`reply.h:429-435`) and falls back to
  `ProtoError("not a double reply")`.
- **SCAN cursors** are unsigned 64-bit reverse-binary bucket indices that can legitimately set the high bit. The scan
  parser uses `std::from_chars` over the full unsigned range — a cursor above `INT64_MAX` is valid, not an error — and
  rejects any non-numeric cursor with `ProtoError("Invalid cursor")` (`reply.h:681-694`).

The practical consequence: a reply that is *almost* a number is treated as corrupt, not coerced. You get a clear
`Reply{ok=false}` rather than a plausible-looking wrong value.

### Containment 1 — the `noexcept` `onMessage` boundary

<!-- src: qbm/redis/src/qbm/redis/redis.h:191-225 -->

The protocol's `onMessage(std::size_t)` runs under the libev C callback and is declared `noexcept final` (
`redis.h:192`). An exception escaping it would call `std::terminate`. The framework provides defense in depth:

1. Each pending reply is dispatched to the owning IO handler inside a `try { … } catch (...) { … }`. The per-handler
   path already catches `std::exception` gracefully; this outer `catch (...)` is a backstop for anything it misses — for
   example, a user callback that throws a non-`std` type. A single bad reply or a throwing callback is logged and
   dropped; the remaining pending replies still dispatch (`redis.h:216-220`).
2. The command-reply dispatch in the client (`on(message&&)`) wraps the handler call in
   `try { … } catch (const std::exception&) { … }` for the same reason — it also runs under the libev read dispatch (
   `redis.h:3376-3380`).
3. The disconnect drain (`fail_next_in_flight_()`) catches both `const std::exception&` and `...`, because a failing
   callback may legitimately re-issue a command and that nested call could throw (`redis.h:3428-3459`).
4. The consumer's protocol-error fallback also catches and logs both exception kinds when completing
   its failed head callback. It then reports the original protocol error; later queued replies remain
   deliverable. This logging is compiled out when logging support is disabled (`redis.h:4912-4956`).

The contract for *your* callbacks: a throw will not crash the process, but it will cause that reply to be dropped with
only a log line. Handle your own errors inside the callback; do not rely on the backstop as control flow.

### Containment 2 — the sticky parser fault on a corrupt terminator

<!-- src: qbm/redis/src/qbm/redis/parser/parser.h:190-308,433-440; qbm/redis/src/qbm/redis/redis.h:147-225 -->

The streaming `RespParser` distinguishes a missing byte from a protocol error. Its result-returning
functions are templates with a default argument tied to the caller's `ParseResult<Value>`. This gives
C++20 and C++23 callers separate symbols (`parser/parser.h:251`, `:1526`). Direct calls keep their spelling.
Without a target type use
`auto p = &RespParser::parse<>`. A target such as `ParseResult<Value> (RespParser::*p)() = &RespParser::parse`
deduces the specialization. As in 3.3.0, `&make_parse_error<>` names the two-argument function
(`src/qbm/redis/parser/types.h:124-128`).

- **Incomplete input.** `parse()` returns `INCOMPLETE_DATA` and consumes no bytes. `parse_all()` returns and
  consumes the complete replies before the partial one. For example, `+\r\n+` returns one value and leaves
  the final `+`. The bytes of the incomplete reply stay buffered (`src/qbm/redis/parser/parser.h:403-419,276-308`).
- **Protocol error.** On `%-7\r\n`, `has_complete_value()` answers true, `parse()` returns `INVALID_LENGTH`
  and both leave a nonfaulted parser `READY`. Once `parse()` has returned the error, `has_complete_value()`
  answers false until `reset()`: `while (parser.has_complete_value()) parser.parse();` ends, and sees the error
  once. Only `parse_all()` sets `FAULT`, as in 3.3.0. Then `feed()` returns false and `parse()` returns
  `PROTOCOL_ERROR` with "Parser in error state". Call `reset()` to clear the fault and discard buffered input.
  Moving the parser transfers the fault and leaves the source empty and `READY`
  (`src/qbm/redis/parser/parser.h:175-179,214-216,252-256,295-298`).
- **Fixed terminators.** Bulk payloads (`$`, `!`, `=`), nulls and booleans require CRLF. A lone wrong byte
  still needs a successor. For example, `_x` needs more input and `_x\r` yields `PROTOCOL_ERROR`
  (`src/qbm/redis/parser/parser.h:433-440,104-111`). Only `-1` denotes a null length
  (`src/qbm/redis/parser/parser.h:640-647`).
- **Views.** `ViewBuffer::consume` saturates at the end even for `SIZE_MAX`
  (`src/qbm/redis/parser/buffer.h:481-484`). A probe or drain keeps input storage in place. A later
  `feed()` or `compact()` with held bytes can invalidate a view. Returned values own their data.

A probe continues the same decode as the drains, including open aggregates and pending bulk payloads.
Unlike the 3.3.0 scalar pre-check, it validates numbers and retains the line end or value. A line search
resumes at the first untested CR candidate, including on the second read. A known delimiter is reused
even for a malformed integer, and a valid integer is converted once. As in 3.3.0, allocation of a
standalone status string can fail in `parse()` or `parse_all()`, never in `has_complete_value()`.

With advancing reads and all complete replies drained, decoding takes amortized linear work per reply.
One read can still validate or copy the entire line, copy a pending bulk, grow a vector by moving its
existing entries or free a partial tree on error. Saved frames, owned values, diagnostics and the batch
result may allocate. If decoding throws, the input bytes for that call remain buffered for retry.

The protocol layer acts on the fault. After `parse_all()`, `getMessageSize()` checks `_parser.has_error()`; if set, it
calls `not_ok()`, clears the pending queue, and returns `0`, which tears the connection down instead of looping forever
on a byte the parser cannot advance past (`redis.h:177-181`). A feed failure (buffer overflow) takes the same
`not_ok()` + reset path (`redis.h:154-159`).

When the connection is torn down, every pending command fails. Auto-reconnect (if enabled)
re-establishes the connection and its handshake -- a consumer's confirmed subscriptions included -- but does **not**
replay in-flight commands — those callers already saw `Reply{ok=false}`, and your application must re-send (see
[connection.md](./connection.md)).
A command submitted while the client reconnects is held, not failed; one submitted to a client that is `down` fails
with the reason (`"disconnected"` after a ready session's loss, `"reconnection attempts exhausted -- the last attempt:
…"` after a spent run and `"connect failed -- the attempt: …"` after a `connect()` whose one attempt failed, each with
how that attempt ended, `"handshake refused: …"`).

### Reply size and depth checks

<!-- src: qbm/redis/src/qbm/redis/parser/parser.h:38-44,447-448,675-677,767-770,792-795,817-820,842-845,876-879,128-140,156-160 -->

The configuration defaults match 3.3.0. The protocol driver drains with `parse_all()`, which faults on
these errors. A direct `parse()` reports the code without faulting.

| Setting | Default | Error |
|---|---:|---|
| Value depth, starting at zero (`max_nesting_depth`) | 64 | `NESTING_TOO_DEEP` |
| Bulk, verbatim or error payload (`max_bulk_size`) | 512 MiB | `BUFFER_OVERFLOW` |
| Array, set or push elements (`max_array_size`) | 1,000,000 | `BUFFER_OVERFLOW` |
| Map or attribute pairs (`max_array_size / 2`) | 500,000 | `BUFFER_OVERFLOW` |

An attribute also requires its decorated value. At default depth, 64 nested `*1000000\r\n` headers
(640 bytes) are incomplete. The 65th requires a child at depth 65 and fails, as in 3.3.0.

For a nonnegative declaration the parser checks the configured limit, room for a bulk and its CRLF
after the preceding bytes of this reply, and representability in `std::size_t`. These checks use
`int64_t` before conversion. This avoids the 32-bit wrap in 3.3.0. The input buffer holds at most
512 MiB less one byte. With default settings `$536870897\r\n` can still fit. One more payload byte
gives `BUFFER_OVERFLOW` at the length line where 3.3.0 waits for data.

As in 3.3.0 the initial descent reserves at most 4,096 elements or pairs. It now waits
for the first complete slot. For a full resumed vector holding `s` slots, each explicit request adds
`min(owed, max(s, min(4096, 1 + remaining / width)))`. The current slot counts toward `owed`.
Divide the remaining wire bytes by 3 for elements or 6 for pairs, rounding down. One read may grow
the vector repeatedly. Doubling can add 8,192 slots at once. The library may supply extra capacity.
The input bound excludes this storage and the owned children.

`ParserConfig::strict_mode` (default `false`) is not a limit but the one-shot `parser::parse(data, config)`'s contract
for complete input: set, a byte left after the first value — a second value, a stray CRLF, garbage — makes the call
fail with `PROTOCOL_ERROR` instead of returning the first value; an unfinished value is still `INCOMPLETE_DATA`. The
streaming `RespParser` never applies it: there the bytes after a value are the next pipelined reply (Huly QB-633).

### Server-side reply types are a separate, non-throwing surface

<!-- src: qbm/redis/src/qbm/redis/server_reply.h:106-439 -->

`server_reply.h` defines a parallel, exception-free extraction surface used by server-side handlers and advanced
decoders. It does not interact with the client `Reply<T>` flow, but it shares the same philosophy:

- `ValueExtractor` wraps a `parser::Value` and returns `std::optional<…>` accessors (`as_string`, `as_integer`,
  `as_double`, `as_bool`, `as_array`, `as_map`, `as_set`) plus `is_null()` / `is_error()` / `get_error_message()`. A
  type mismatch is `std::nullopt`, never a throw (`server_reply.h:106-263`).
- The free `extract_*` helpers return `qb::expected<T, std::string>` — a value or an error message, with
  `unexpected("not a string")`-style diagnostics (`server_reply.h:290-344,496-528`). The compiled Redis functions
  pass values and errors through output references; each caller constructs its own `qb::expected`. This permits a
  C++20 archive with a C++23 consumer, and the reverse. In C++23 `qb::expected` remains an alias of
  `std::expected` when the standard library provides it; in C++20 it uses qb's fallback. Direct calls keep their
  spelling, and an address without a deducing target type uses a specialization such as `&extract_string<>`.
- `AsyncResult<T>` is a coroutine-friendly result wrapper with `is_ok()` / `has_error()` / `value()` / `error()`
  (`server_reply.h:362-439`). For `T=std::string`, a string constructor means success; use
  `AsyncResult<T>::from_error(std::string)` to construct an error explicitly. The factory is also available on
  `AsyncResult<void>` and an empty error message still means failure (`server_reply.h:392-395`, `:455-458`).
  Other supported payload types retain their existing string error constructor; the default `void` result succeeds.
  `value()` of a failure throws `std::logic_error`. For `AsyncResult<void>`, check `has_error()` before calling
  `error()`: the accessor throws `std::bad_optional_access` on a successful result. An empty stored error message
  remains a failure. An `AsyncResult` is one type in C++20 and in C++23, so two files of one program may hand one over,
  each compiled in its mode; the `extract_*` helpers return `qb::expected`, which is not.

Reach for these when you decode a `reply.raw()` by hand and want an optional/`expected` result instead of the typed
`parse<T>` path that throws-then-catches.

---

## Examples

### Distinguishing nil, error, and value on a `GET`

<!-- src: qbm/redis/src/qbm/redis/reply.h:521-526 (optional parser) -->

`GET` decodes to `std::optional<std::string>`: a missing key is a RESP nil that parses to `std::nullopt` with
`ok() == true`. Do not confuse "key absent" with "command failed":

```cpp
#include <qbm/redis/redis.h>

auto reply = co_await redis.get("session:42");
if (!reply) {
    // Command failed (connection lost, WRONGTYPE on a non-string key, …)
    LOG_WARN("[app] GET failed: " << reply.error());
} else if (!reply.result().has_value()) {
    // Command succeeded; key does not exist
} else {
    const std::string &value = reply.result().value();
}

// Equivalent one-liner: empty string on absent key OR failure
std::string value = reply.value_or(std::string{});
```

### Forcing a `WRONGTYPE`, then reading the server message

```cpp
co_await redis.set("k", "not-a-number");   // k holds a string
auto r = co_await redis.lpush("k", "x");   // list op on a string key
if (!r)
    LOG_WARN("[app] " << r.error());       // "WRONGTYPE Operation against a key holding the wrong kind of value"
```

### A command timeout surfaces as a failed reply

<!-- src: qbm/redis/src/qbm/redis/redis.h:3195-3198 (is_blocking_command), :3376-3441 (link-loss drain), :4055-4077 (set_command_timeout/getter) -->

`command_timeout` defaults to `qb::duration::zero()` (disabled). It is a connection-health watchdog, not a per-command
timer: when the deadline trips, the client drops the whole connection and fails **every** pending reply with
`"command timed out"` rather than the generic `"disconnected"` (a FIFO pipeline cannot fail one mid-queue command
without desyncing later replies). Blocking commands (`BLPOP`, `BRPOP`, `WAIT`, `XREAD`, …) suspend the deadline while in
flight, so their server-side timeout governs instead — do not rely on `command_timeout` to bound them.

```cpp
#include <chrono>
redis.set_command_timeout(std::chrono::milliseconds(500)); // qb::duration

auto r = co_await redis.get("session:42");
if (!r && r.error() == "command timed out") {
    // The local deadline tripped before the server answered.
}
```

The deadline and all retry/connect timings are `qb::duration` (the canonical `std::chrono`-based span). Redis *command
arguments* that carry time keep their native Redis units by design — `EXPIRE` takes seconds, `PEXPIRE` takes
milliseconds, exposed through `std::chrono`-unit overloads — and reply TTL values come back as plain integers. This
split is a documented boundary; see [key_commands.md](./key_commands.md).

---

## Pitfalls

- **Do not `try`/`catch` a `co_await` to handle Redis errors.** Command and parse failures arrive as `Reply{ok=false}`;
  a `catch` block will never fire for them. Check `reply.ok()` or `if (reply)`.
- **Read `result()` only after checking `ok()`.** On failure, `_result` is default-constructed (`reply.h:1359`); reading
  it is meaningless, not undefined, but still a bug.
- **`std::optional<T>` results have two falsy states.** `!reply.ok()` means the command failed;
  `reply.ok() && !reply.result().has_value()` means it succeeded with a nil (absent key). `value_or(fallback)` collapses
  both to `fallback` — use it only when you do not need to tell them apart.
- **A throwing callback is contained, not handled.** The `noexcept` boundary logs and drops the offending reply (
  `redis.h:216-220`); it is a process-safety backstop, not error handling. Catch your own exceptions inside the
  callback.
- **Auto-reconnect does not replay work.** On disconnect, every pending command is failed with `Reply{ok=false}`;
  in-flight commands are not re-issued -- only the configured handshake is, with a consumer's confirmed
  subscriptions. Re-send after you observe the failure (`redis.h:3396-3459`).
- **A batch fault persists until reset.** The protocol drops the connection when `parse_all()` faults on a corrupt frame. You
  cannot keep feeding the same socket. Reconnect (or rely on auto-reconnect) to get a fresh parser (
  `src/qbm/redis/parser/parser.h:215-216`, `redis.h:227-232`).
- **`reply.error()` is the per-command message; `qb::redis::error` is a different thing.** Command failures hand you a
  `std::string` through `reply.error()` — compare and log it as text. `qb::redis::error` (`src/qbm/redis/types.h:629-632`) is the pub/sub
  consumer's error event struct (`.what` message + `.raw` reply), routed to a consumer `on_error` callback, not to a
  command `Reply<T>`. The exception classes (`Error`, `ProtoError`, …) live only at the internal parse seam.
- **Cluster redirects are not automatic on the plain client.** `MOVED`/`ASK` arrive as `Reply{ok=false}` with the
  redirect in `error()`; send through `redis.following_redirects(nodes)` to have them followed.

---

## Retrying a command: `retrying()`

A failed `Reply` is a value, not an exception, so `qb::io::async::with_retry` -- which retries on an exception -- never
retries a Redis command. The client has its own: `redis.retrying(qb::redis::command_retry{...})` returns a view of the
client, with its whole command surface but the transaction commands (Huly QB-133). A command sent through it is
retried when two things hold:

- **the command is safe to send twice**: its verb is read-only (`qb::redis::command_traits_of(verb).read_only`), or an
  idempotent write and `idempotent_writes` is on -- a replay leaves the same state, though its reply may differ (a
  `DEL` that already deleted answers 0);
- **another attempt can help**: it failed with no answer (`"disconnected"`, `"command timed out"`) while the client can
  still carry it -- ready, or reconnecting, in which case the retry is held behind the handshake -- or the server
  answered `LOADING`, `BUSY`, `TRYAGAIN` or `MASTERDOWN`.

**Never retried:** non-idempotent writes (INCR and DECR families, APPEND, list pushes, pops and moves, SPOP, XADD, a relative EXPIRE, PUBLISH, EVAL, FCALL, ...), SET with NX, XX or GET, ZADD with INCR, blocking commands, anything inside MULTI, and anything on a client that is down or idle. The attempts and the waits between them are `command_retry::backoff`'s
(three attempts by default, the first included). The callback or the awaiter sees ONE outcome: the last, unchanged.
Every re-issue counts in `stats().retries`; `command_retry::backoff.on_retry` is called when one is scheduled, before
its wait. "Inside MULTI" is what was submitted: a command behind a `multi()` is never
retried, even before the MULTI is answered, and a retry waiting for its backoff when a `multi()` is submitted is not
issued -- its last failure is the outcome. `await()` and `pending_reply_count()` count a retry waiting for its
backoff.

```cpp
auto r = co_await redis.retrying().get("session:42");           // read-only: retried by default
qb::redis::command_retry writes;
writes.idempotent_writes = true;
writes.backoff           = qb::io::reconnect_policy{}.with_max_attempts(5).with_initial_delay(20ms);
co_await redis.retrying(writes).set("session:42", "v");          // opted in: SET without NX/XX/GET
co_await redis.retrying(writes).incr("visits");                  // never retried: passes through
```

The view is a pointer to the client, its liveness token and the policy: make it where it is used, and never keep it
past the client (a debug build asserts it). An awaitable made through it keeps a copy of the view: `auto get =
redis.retrying().get("k");` may be awaited in a later statement, once the view is gone -- the client must still live
(since 3.4; it wrote through the view that had ended). A retry still waiting when the client is destroyed is dropped, never
called -- as the client's own pending replies are. While it waits for its backoff the command is still the client's:
`await()` waits for it and `pending_reply_count()` counts it (since 3.4; `await()` returned during the wait before).
"Inside MULTI" is read from what was submitted: a command sent behind a `multi()` whose `+OK` has not arrived yet is
inside the transaction already, and passes through.

<!-- src: qbm/redis/src/qbm/redis/redis.h:269-279 (command_retry), :4134-4149 (retrying), :5833-5843 (what is retried), :5729-6009 (the view); qbm/redis/tests/system/connection/command-retry.cpp -->

## Following cluster redirections: `following_redirects()`

Against a Redis Cluster a command for a key another node serves comes back `MOVED <slot> <host>:<port>` — the slot
lives there now — or, while the slot migrates, `ASK <slot> <host>:<port>` — this one command goes there, preceded by
`ASKING`. `redis.following_redirects(nodes)` returns a view of the client, with its whole command surface but the
transaction commands, that follows both (Huly QB-129):

- **every command is followed** — a non-idempotent write and a blocking command included: a redirection means the node
  did NOT run the command, so sending it again is always safe;
- **a MOVED is sent again to the node it names; an ASK too, preceded by `ASKING`** back to back on that node's
  connection — `ASKING` holds for one command;
- **at most `redirect_policy::max_redirects` times** (5). A command that missed its `ASKING` is answered MOVED back to
  the source by the node importing the slot, and the bound ends such a loop: the last MOVED reaches the caller;
- **the caller's, unchanged**: a command inside MULTI (a submitted `multi()` not yet closed, its reply arrived or
  not), an ordinary error, a failure without an answer, a `?` endpoint (unknown to the server), a node the resolver
  does not have, a resolver that throws, and a node client with a `multi()` submitted (the command would be queued
  inside its transaction). An empty host is the host of the node that answered.

A command on another node is the seed's for `await()` and `pending_reply_count()`, until its outcome; a node client
destroyed with the command on it drops it, as that client's destructor drops its own, and the seed stops waiting.

The other nodes' clients come from a `qb::redis::node_pool<Client>`: it creates one on first use, hands it to its
`configure` callback — where the session a node needs is set, as on the seed: `with_auth`, `with_resp3`,
`set_verify_peer`, `set_handshake` — and connects it; commands sent to a node still connecting are held until it is
ready, and a node whose client went down is connected again the next time it is needed. A resolver of your own,
`std::function<Client *(host, port)>`, may take the pool's place. Every redirection followed counts in the seed's
`stats().redirects`.

```cpp
qb::redis::tcp::client                       seed{{"tcp://10.0.0.1:7000"}};
qb::redis::node_pool<qb::redis::tcp::client> nodes{[](auto &node) { node.with_auth("app", password); }};
// ... seed.with_auth("app", password); co_await seed.connect();
auto r = co_await seed.following_redirects(nodes).get("user:42");            // followed to the node serving the slot
co_await seed.following_redirects(nodes, {.max_redirects = 2}).incr("visits"); // a write: followed too
```

The view keeps no slot map: the seed is asked first every time, so a key another node serves costs one MOVED round
trip per command. A client that routes by slot is Huly QB-130. The view, like `retrying()`, is a pointer to the client
and its liveness token: never keep it past the client, nor past the pool it resolves through. An awaitable made
through it keeps a copy of the view, with its resolver and its bound, so it may be awaited in a later statement:

```cpp
auto op = seed.following_redirects(nodes).command<long long>("INCR", "visits"); // the view ends with this statement
auto r  = co_await op;                                                          // followed through the copy it kept
```

The seed and the pool -- or the clients a resolver of your own returns -- must still live when it is awaited.

A command redirected to another node is still the seed's: `await()` waits for it and `pending_reply_count()` counts
it. When the seed is destroyed with it in flight, the outcome is dropped, never called, as a destroyed client drops
its own pending replies; when the pool is destroyed instead, its node clients are disconnected first, so the command
fails with `"disconnected"` rather than vanishing. That failure is delivered inside the pool's destructor: a callback
or a hook that runs there and asks the pool for a node gets none -- `get()` returns `nullptr` once the pool is being
destroyed, as its resolver resolves nothing. A node pool is not thread-safe and keeps the clients it created for
its lifetime: one pool per client, on that client's thread.

<!-- src: qbm/redis/src/qbm/redis/redis.h:289-293 (redirect_policy), :4151-4183 (following_redirects), :6011-6299 (the view), :6350-6443 (node_pool); qbm/redis/tests/system/connection/cluster-redirects.cpp -->

---

## See also

- [actors.md](./actors.md) — what a dropped link and a `kill()` each do to a parked `co_await`
- [connection.md](./connection.md) — connect/retry lifecycle, `RetryPolicy`, auto-reconnect, the `disconnected` event
- [commands_overview.md](./commands_overview.md) — how commands map to `Reply<T>` across the coroutine and callback APIs
- [pipeline_and_await.md](./pipeline_and_await.md) — the reply queue, several commands in one write
- [transaction_commands.md](./transaction_commands.md) — `exec<pipeline_result>()`, a committed transaction's replies one by one
- [subscription_commands.md](./subscription_commands.md) — pub/sub message delivery and the consumer channel
- [cluster_commands.md](./cluster_commands.md) — running against Redis Cluster and handling redirects
- [key_commands.md](./key_commands.md) — the native time-unit boundary (`EXPIRE` seconds vs `PEXPIRE` milliseconds)
