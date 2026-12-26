# Changelog

All notable changes to the qbm-redis module are documented here. The format is based on
[Keep a Changelog](https://keepachangelog.com/en/1.1.0/); the module tracks the qb framework's
[Semantic Versioning](https://semver.org/). Framework-wide policy is in the qb
[VERSIONING](https://github.com/isndev/qb/blob/main/VERSIONING.md) document.

## [Unreleased]

### Added

- **A client, a consumer and a node pool kept in static storage are witnessed through process exit, and what they do
  there is written down (Huly QB-1246).** `exit()` destroys the main thread's event loop, a thread-local, before the
  objects with static storage, so a `static` client is destroyed after the loop it ran on, where a request for the
  loop stops the process on qb-io's named line. Nothing in this module's destructors asks for it, and
  `qbm-redis-test-system-client-static-exit` holds that: the plain client, the retrying view, the
  redirect-following view, `node_pool`, `cb_consumer` and `co_consumer`, each with static storage, run to the end of
  a child process. The client: never connected, a connect in flight, a handshake in flight, ready, a command in
  flight with its callback pending or a coroutine parked on it, a command a cluster redirected in flight on another
  node, disconnected, a reconnection run waiting for its next attempt, a command held by a run, the handshake of a
  run in flight, a retry of the view waiting. The consumers: never connected, ready, a `SUBSCRIBE` in flight,
  subscribed, a coroutine parked on `receive()`, disconnected, a reconnection run. The pool: empty, ready, a command
  in flight on a node, issued again from its failure callback or through the retrying view. They are ended from
  `main`, from a callback of the loop, from a reply's callback and from a coroutine. Each child must print its
  judge's line and nothing else; the judge, an `atexit` handler registered before the client, asserts that the client
  was destroyed after the loop, reads the end of the peer's stream (a clean EOF, never a reset) and asks
  LeakSanitizer. The peer is a scripted server, so the binary needs no daemon;
  `qbm-redis-test-integration-client-static-exit` is the same source with the relay in front of the live
  redis-server. The contract is stated where it lives -- a client destroyed is not disconnected, what was in flight
  or held is discarded and no callback runs; a pool destroyed disconnects its nodes first, and what was in flight on
  one fails with "disconnected" -- in `readme/connection.md` and the `llm/` reference.

- **A view that follows a cluster's redirections: `redis.following_redirects(nodes)` (Huly QB-129).** Against a Redis
  Cluster every command for a key another node serves came back `MOVED <slot> <host>:<port>` -- or `ASK` during a
  slot's migration -- and the caller had to read the error and re-issue the command itself, `ASKING` first for an ASK.
  `qb::redis::node_pool<Client>` now holds the clients of the other nodes, created on first use, handed to a
  `configure` callback (auth, RESP3, TLS, a handshake hook) and connected, and connected again when one went down; the
  view `redis.following_redirects(pool, qb::redis::redirect_policy{...})` -- the whole command surface but the
  transaction commands, coroutine and callback, like `retrying()` -- sends a command answered MOVED again to the node
  it names, and one answered ASK there too, preceded by `ASKING` back to back on that node's connection (it holds for
  one command). A redirection means the node did NOT run the command, so every command is followed, a non-idempotent
  write and a blocking command included, at most `max_redirects` times (5): a command that missed its ASKING is
  answered MOVED back to the source by the importing node, and the bound ends such a loop with the last MOVED as the
  error. A command inside MULTI, an ordinary error, a failure without an answer, a `?` endpoint and a node the
  resolver does not have reach the caller unchanged; an empty host is the answering node's. A resolver of one's own
  may take the pool's place. The view keeps no slot map: the client is asked first every time, so a key served by
  another node costs one MOVED round trip per command (a client that routes by slot is Huly QB-130). Every redirection
  followed counts in `stats().redirects` (`qb_redis_redirects_total`). `qb::redis::error_type(error)` now produces
  `ReplyErrorType`, and `qb::redis::parse_redirection(error)` reads the slot, the host and the port of a redirection
  (an unbracketed IPv6 host, an empty one, `?`; a slot past 16383, a port 0 or a trailing word are no redirection);
  it reads a bracketed IPv6 host inside its brackets and refuses a host made only of colons. A command the view sends
  to another node is the seed's until it ends, however it ends: `await()` waits for it and `pending_reply_count()`
  counts it, once, a redirection back to the seed itself included; a destroyed seed drops it, as it drops its own
  queue; a destroyed pool disconnects its nodes first, and a command in flight on one fails `"disconnected"`, inside
  the pool's destructor -- where a callback or a hook that asks the pool for a node is refused: `get()` returns
  `nullptr` once the pool is being destroyed, and neither makes a node's client nor connects one again; a node
  client of one's own resolver destroyed with a command on it ends the seed's hold with that command. A resolver that
  throws hands the redirection to the caller; one that destroys the seed, asked about another node's answer, drops the
  command with it. "Inside MULTI" is read from what was submitted: a command pipelined
  behind a `multi()` not yet answered reaches the caller unfollowed, and so does a redirection to a client with a
  `multi()` submitted. Held by `qbm-redis-test-system-cluster-redirects` (loopback nodes) and
  `qbm-redis-test-unit-redirection`.
- **Commands sent without their replies: `qb::redis::oneway_batch` and `redis.send_oneway(std::move(batch))` (Huly
  QB-902).** `client_reply("OFF")` and `"SKIP"` fail locally since 3.3.0 -- Redis answers nothing to them, not even to
  the mode command, and a `Reply<status>` could prove nothing -- which left no way to send a command without paying
  for its reply. A batch now serializes its commands as they are added, apart from any client, and `add()` says why
  one was refused, keeping nothing of it: the verbs the server answers, or acts on, past a suppressed reply (measured
  on Redis 8.10.2: a `CLIENT REPLY` after `MULTI` is queued, `HELLO 3` and `RESET` change the connection unseen, a
  `SUBSCRIBE` confirmation is pushed regardless) -- ACL, ASKING, AUTH, CLIENT, HELLO, MONITOR, PSYNC, QUIT, READONLY,
  READWRITE, REPLCONF, RESET, SELECT, SYNC, the transaction and subscription commands --, every blocking command, and
  an argument that cannot be serialized; ACL because an `ACL SETUSER` in a batch could revoke the batch's own
  `CLIENT REPLY ON`. `send_oneway` writes `CLIENT REPLY OFF`, the batch and `CLIENT REPLY ON` in
  one piece, behind every command submitted before it and ahead of every one after, and completes at the ON's `+OK`
  with a `Reply<oneway_result>`: the server processed every command, and sent none of their replies -- errors
  included. It is refused while MONITOR owns the connection and after a `multi()` whose `exec()` or `discard()` has
  not been submitted; held while the client connects; failed when the link is lost first, at the command timeout, or
  when the server answers the ON otherwise than `+OK` -- it did not honour OFF (a proxy, an ACL, a raw
  `command("MULTI")`), so the link is dropped and the commands behind the batch fail as on a lost connection instead
  of taking its replies. The transaction commands now also track a submitted MULTI: that marker clears on the
  MULTI's own failure (never on the nested-MULTI error, never for a MULTI submitted after it), on RESET -- the
  client's own or through a view -- and on the loss of the link the MULTI was sent on; a MULTI held for the next link
  keeps it. `stats().oneway` (`qb_redis_oneway_total`) counts the commands of the batches the server confirmed.
  `redirects` and `oneway` stand behind the ten members `qb::redis::stats` has in 3.3.0: an initializer by position
  fills what it filled; a structured binding of a `stats` names twelve members now.
  `qbm-redis-bench-oneway-batch` (client, loopback and an in-process peer) counts 2.07--2.31 allocations per SET sent
  the usual way and 0.03--0.25 per SET of a batch of 256 or 16 (the batch's completion handler and buffers, once),
  and times both. A server that rejects the ON after applying the OFF (`-BUSY` while another client's script outlasts
  `lua-time-limit`) sends that rejection under replies off: only `set_command_timeout()` recovers the silent link,
  which the docs say. Held by `qbm-redis-test-unit-oneway-batch`, `qbm-redis-test-system-oneway-batch` (a scripted
  loopback server) and `qbm-redis-test-integration-oneway-batch` (against the server, RESP2 and RESP3).

### Changed

- **The reply parsers take RESP3 attributes themselves; `reply::parse<T>` is a plain forward for them (Huly QB-1086).**
  Since 3.3.0 the facade tested `is_attribute()` and kept a cold unwrap site at every element of every container, and
  MSVC no longer inlined it: the JSON parser called it out of line at each map entry. The module's own parsers -- the
  primitives (`std::string_view`, `std::string`, `long long`, `double`), `qb::json` and `json_value`, `score_member`
  and its vector, `stream_entry` and its lists, `std::vector<char>` -- now handle a decorated value as one more case
  of their own type test, on a cold out-of-line mismatch path (`parse_*_mismatch` in `reply.cpp`), and
  `attribute_aware_v<T>` names them so the facade enters them directly; every other `parse(ParseTag<T>{}, ...)`
  overload, a user's included, still receives the decorated value unwrapped first. Same results on every input,
  pinned by seven new `ReplyAttributes` cases in `unit/reply/reply-parse.cpp` that also pass on 3.3.0. Read on
  MSVC 19.51: the JSON parser's six out-of-line facade calls and every per-element unwrap site are gone
  (`stream_entry_list` 219 -> 113 instructions, `score_member` 118 -> 82, the string parser 40 instructions and
  inlined into its callers); counted on g++ 14 under callgrind, per reply: JSON map of 100 fields 143 118 -> 141 545
  instructions (-1.1 %), score-member vector of 100 36 272 -> 35 365 (-2.5 %), four stream lists 77 811 -> 75 181
  (-3.4 %). On the module's reply benchmarks, against 3.3.0: MSVC 19.51 `ReplyParse_JsonWideMap/100` -1.5 %,
  `MapStreamEntryList/4` -1.6 %, `ScoreMemberVector/100` -7.0 %, `PubSubMessage/16` -13.1 %,
  `TReply_SuccessDispatch` -1.1 %; g++ 14 `JsonWideMap/100` -2.4 %, `MapStreamEntryList/4` -4.3 %,
  `ScoreMemberVector/100` and `PubSubMessage/16` level.

- **A client that ends its connection keeps no half-closed descriptor (qb-io, Huly QB-1270).** Since 3.3 a
  `disconnect()` shut the sending side down and the client kept the descriptor until it was destroyed or connected
  again: nothing read it, so a server that went on writing to it blocked for as long as the object lived. The
  descriptor now leaves the client when its teardown completes: the thread's loop sends the FIN -- the server reads
  EOF and drops the client at once, as before --, reads and drops what the server still sends, and closes the
  descriptor on the server's EOF, a socket error or qb-io's close bound (2 s by default). The change is qb-io's and
  is described in qb's CHANGELOG; this module's sources are untouched and its reference says the new behaviour
  (`llm/qbm-redis.llm.api.md`, `disconnect`).

- **The streaming parser shows the progress of a split reply (Huly QB-1284).** In 3.3.0 `state()` reports
  only `READY` or `FAULT`. During a partial decode it now reports `PARSING_LENGTH`, `PARSING_SIMPLE`,
  `PARSING_BULK` or `PARSING_AGGREGATE` according to what the next byte continues. Use `is_parsing()` to
  detect a partial reply and `has_error()` to check for a fault.

- **`has_complete_value()` answers whether `parse()` can return a value or a protocol error (Huly QB-1284).**
  In 3.3.0 the scalar probe looks for CRLF without validating numbers or remembering the end. The probe now
  shares the decode, keeps the line end or decoded result and marks a complete value `COMPLETE`. On malformed
  input it answers true as soon as the error is decidable, until `parse()` has returned that error once, then
  false until `reset()`: `while (parser.has_complete_value()) parser.parse();` ends, and sees the error, which
  `parse()` answers each time it is asked. A faulted parser answers the same way. The probe leaves the parser `READY`; as in 3.3.0, only `parse_all()` sets `FAULT`.
  As in 3.3.0, allocating the string for a standalone status can fail in `parse()` or `parse_all()`, never in the
  probe.

- **The input buffer holds at most 512 MiB minus one byte of unread data (Huly QB-1284).** Input storage is capped at
  `InputBuffer::MAX_CAPACITY` (512 MiB), including the spare byte. A constructor request above that capacity
  selects the maximum. A bulk payload and its CRLF must fit after the preceding bytes of the same reply.
  At the length line `$536870898\r\n`, for example, 3.3.0 with default settings returns `INCOMPLETE_DATA`.
  The parser now returns `BUFFER_OVERFLOW`.

- **The input buffer exposes all unread bytes in one span (Huly QB-1284).** `readable_span_second()`
  returns an empty span. Probes and drains leave input storage in place. `compact()` moves held bytes
  to the front. A view from `readable_span()` or `unparsed_data()` stays valid across drains until the
  next append or compaction of held bytes. Never pass the buffer's own storage to `append()` or `feed()`.

- **An append decides whether to move unread bytes or resize storage (Huly QB-1284).** As in 3.3.0,
  `available()` reports how many bytes fit without growth. When the tail runs out of room, the buffer
  can move unread bytes to the front. Leaving a backlog can repeat this cost on every append. Growth
  requests twice the required space including the spare byte, capped at 512 MiB. At a storage decision
  the buffer compares recent peak usage with the new requirement and discounts the larger by one eighth
  for the next decision. If the larger is at most one eighth of current capacity, the buffer can shrink
  to twice that measure, down to the larger of the initial capacity and the 16 KiB default. An append to
  an empty buffer above that floor also makes this decision. If shrinking fails, the append proceeds in
  the existing storage.

- **Split replies take amortized linear decoding work (Huly QB-1284).** Unlike 3.3.0, the parser retains
  completed children, bulk lengths and the first untested CR position from the first incomplete read.
  With each nonempty feed drained, a reply takes linear work across calls. A probe and its drain share
  the delimiter even on invalid input and convert an integer once. One call can still validate a whole
  number, copy a line or bulk, move an entire vector on growth or destroy a partial tree on error.
  The input cap does not bound the combined size of owned values, result vectors and parser frames.

- **Aggregate storage grows as children arrive (Huly QB-1284).** On initial descent the first complete
  element or pair triggers a request for the declared slot count capped at 4,096, the same cap as 3.3.0.
  A header alone can allocate saved frames but skips that reservation. A full resumed vector of size
  `s` requests `min(owed, max(s, min(4096, 1 + remaining / width)))` extra slots. Here `owed` includes the
  current slot, `remaining` counts bytes after it and integer division uses width 3 for elements or 6 for
  pairs. A read can trigger several requests. Doubling 8,192 slots can add 8,192 in one request. The
  last request can add just one. The library determines actual capacity.

- **The parser keeps the 3.3.0 error helper signature (Huly QB-1284).** `&make_parse_error<>` selects the
  function taking an error code and a message. The message defaults to an empty view on direct calls.
  `ParseError(code)` is `noexcept` and default-constructs its empty message string.

- **Moving a parser transfers the pending reply and any fault (Huly QB-1284).** Both moves are `noexcept`,
  as in 3.3.0. The source keeps its configuration and becomes empty and `READY`. In 3.3.0 a faulted
  source remains faulted. Self-move preserves the state.

- **A batch releases bytes only when its result is ready (Huly QB-1284).** If allocation throws during
  `parse_all()`, every byte of the call remains available for retry. A successful return consumes only
  the complete replies in the result. Single-value `parse()` consumes no bytes on an incomplete or
  invalid reply.

- **Upgrade note: a call that takes a callback keeps a copy of one given by name (Huly QB-1284).** This changes what a
  program written for 3.3.0 does, and one of the two changes says nothing at compile time. In 3.3.0 `auto callback = ...;
  redis.get(callback, "k");` kept a reference to the caller's object, which had to outlive the reply, as the reference
  said; the function that sent the command has usually returned by then. A callback is now kept until it has been called:
  a temporary is moved in, one given by name is copied.
  1. The state is no longer shared. A callback with a state of its own -- a function object, a `mutable` lambda -- given
     by name to two commands counts from the start in each, and the caller's object stays as it was; what is assigned to
     that object after the call is not seen either. `std::ref(callback)` shares the object, as 3.3.0 did: it must then
     outlive the reply.
  2. A type that declares a copy it cannot make -- a closure that holds a `std::vector<std::unique_ptr<T>>` -- no longer
     compiles when it is given by its name. `std::move(callback)` or `std::ref(callback)` does.

  One given by name whose type cannot be copied, or whose class is polymorphic and not `final`, is kept by reference, as in
  3.3.0. The calls that copied a name already do what they did: the scanners, multi-key `hvals`, `connect`, `multi`, `exec`,
  `discard` and a command that `retrying()` may send again. A callback given as a temporary is never copied. Held by
  `qbm-redis-test-system-named-callbacks` and `qbm-redis-test-system-copied-callbacks`.

- **`enable_auto_reconnect()` is not `noexcept` (Huly QB-1284).** It keeps the policy, which asks for memory: refused, the
  program ended. It throws `std::bad_alloc`, and the policy before it stays.

### Removed

- **`src/qbm/redis/parser/README.md` (Huly QB-1284).** It described a `RedisProtocolParser`, a `StreamingParser` and a
  `<qb/redis/parser.h>` header that the module never had. The parser's reference is `llm/qbm-redis.llm.api.md`
  (Protocol & parser) and `readme/error_handling.md`.

### Fixed

- **A coroutine type of the program may be destroyed at any moment of a command or of a `connect()`, its wake queued too (Huly
  QB-1292).** The module wakes the coroutine that waits by queuing it, and the loop resumes it later. Destroyed in between,
  a `qb::io::async::task` leaves the queue; a coroutine of another type stayed there and the loop resumed freed memory; in
  3.3.0 too. The wait now takes back the wake it queued, and only that one: a coroutine that goes on after it and queues
  itself keeps its own. Witnessed in `qbm-redis-test-system-queued-wake-teardown`.

- **Wire lengths and counts are checked before conversion to the host size (Huly QB-1284).** For a
  nonnegative declaration the parser checks the configured limit, the space left in the reply for
  a bulk including its CRLF, and representability in `std::size_t`, all in `int64_t`. Only then does
  it convert. On a 32-bit size type, `*4294967296\r\n` and `$4294967296\r\n\r\n` now return
  `BUFFER_OVERFLOW` where 3.3.0 can accept empty values.

- **A run that spends its policy, and a connect() that fails, say how the attempt ended (Huly QB-1283).** A run
  (`connect_with_retry()`, an armed reconnection run) that spent its policy failed the work it held, and the work
  submitted after it, with the bare words `"reconnection attempts exhausted"`: a run against a server that kept
  answering `-LOADING`, or that no connection reached, could not say why. A plain `connect()`, or a
  `setup_connection()`, whose one attempt failed said `"disconnected"` -- a loss, for a link that was never there too.
  Every attempt now says how it ended -- `"connection / TLS handshake failed"` (no link), `"disconnected"` (its link
  lost under the handshake), `"protocol error in the server's answer"` (this side ended the link, on bytes the parser
  refuses), the server's transient refusal (`"LOADING ..."`, `"BUSY ..."`, `"TRYAGAIN ..."`, `"MASTERDOWN ..."`),
  `"handshake timed out"` (the attempt's deadline), `"command timed out"` (`set_command_timeout()`, met by a command of
  the handshake) -- and the work fails with those words: a
  spent run's with `"reconnection attempts exhausted -- the last attempt: <those words>"`, the words alone for a policy
  of zero attempts, which makes none; a failed connect()'s with `"connect failed -- the attempt: <those words>"`. A
  ready session's loss still fails it with `"disconnected"`. Code that compared a spent run's error with the bare
  words must compare its beginning now, and a failed connect()'s error no longer reads `"disconnected"`. `down_reason()`
  stays `retries_exhausted` for the run and the link's cause (`peer`, `protocol`) for the connect, as qbm-pgsql's spent
  run carries its last attempt's error. `qbm-redis-test-system-reconnect-contract` holds it.

- **A link is no longer installed over the one a handler has just ended (Huly QB-1278).** A reply handler runs
  inside the read dispatch of the client's own link. `disconnect()` called there cannot tear that link down under
  the handler: its teardown -- the failure of what was in flight, `on_disconnected` -- runs when the handler
  returns. Two ways of beginning the next connection from the same handler installed its link before that:
  `setup_connection()`, which installed the socket it was given at once; and `connect()`, when the handler then ran
  the loop itself (a synchronous wait on other work), because the attempt's transport completed under it. The new
  link took the place of the old one under the dispatch that was still reading it, and installing it reset the io
  state the pending disconnect was kept in: the teardown never ran, so the command in flight was never failed and
  `on_disconnected` never fired -- and a build with assertions stopped in qb-io
  (`io::reset_io_state() while a disconnect() is pending`).
  The same held for a link the peer closed, when a failure callback connected again and ran the loop: the new link
  was installed inside the teardown of the old one, which then stopped its watcher and ended its transport. Now no
  link is installed while the last link's teardown is owed or running. An attempt that finds one waits for its end
  (`on(event::dispose&&)`), then looks again at who owns the client. `setup_connection()` installs its link before
  it returns, as it always did, except in that one case: it keeps the socket, the client reads `connecting`, and
  the link is installed from the loop once the teardown is over; a `disconnect()` made meanwhile closes the socket.
  `await()` called from that handler, or from a failure callback or the hook of a lost link, does not wait for that
  end, it makes it: what was in flight fails, `on_disconnected` fires, each once, then the next link comes up and is
  served until the wait is over -- `disconnect(); connect(); get(k, f); await();` returns with both answered. In 3.3.0
  that wait returned too, but over the link still being read, and the new link was lost when the handler returned. The
  replies the same read had brought for the ended link are dropped. What the wait reads and writes itself counts in
  `bytes_read()`, `bytes_written()` and `messages_processed()`, as what the loop does. A handler that runs the loop
  itself (`async::run()`,
  `run_sync()`) sees the link come up only once it has returned, and no `connect(timeout)` bounds that wait.
  What is told of a lost link -- the failures, the hook -- is told once its transport has ended, where 3.3.0 told it just
  before. `qbm-redis-test-system-await-under-a-handler` holds the wait, for the client and both consumers.
- **A consumer's callback that ends its link is no longer handed the rest of that link's read (Huly QB-1278).** One
  read can bring several pushes. When the callback of the first called `disconnect()`, the teardown waited for the
  read dispatch to return and the dispatch went on: the callback received the next message of the link it had just
  ended -- and, when it had also begun a new connection, that message was delivered within the new lifecycle. The
  client has always dropped the frames of a link whose teardown has begun; `cb_consumer` and `co_consumer` now do
  the same. A frame that is told in several calls ends there too: after a `disconnect()` made by `on_gap`, neither the
  gap marker nor the message behind it is delivered, queued or told dropped; after one made by the callback given the
  marker, the message is not; after one made by the callback of a command that an unreadable reply failed, `on_error`
  is not called.
- **`setup_connection()` given a socket that is no link is a failed attempt, no longer a client that waits for ever
  (Huly QB-1284).** A socket whose connect had been refused was lost before the handshake began, and a handshake of no
  step made the client `ready` over it; one that was closed or never connected reports nothing to the loop. What was
  asked of that client was never answered. Now the client goes `down` from the loop, with `down_reason::peer`, and each
  command fails once with `"connect failed -- the attempt: "` and how it ended: `"disconnected"` for a socket that its
  peer has left, `"connection / TLS handshake failed"` for one that is closed or was never connected. A refused one
  reads as the system tells it: the second on Linux and Windows, the first on macOS. On Windows a socket that was never
  connected is not told apart from one whose connect is in progress, and only `set_command_timeout()` bounds what is
  asked of it. `qbm-redis-test-system-reconnect-contract` holds it.
- **A `disconnect()` made by a callback of a lost link starts no run, whatever policy that callback arms (Huly
  QB-1278).** `disconnect()` is terminal: no reconnection run starts, whatever the policy. On a client the loss had
  already left `down` -- no policy armed when the link was lost -- it only forgot that a link had been lost: a
  policy the same failure callback or `on_disconnected` hook armed then started a run, and the client came back by
  itself. `disconnect()` on a client that is `down` now keeps it down until the next `connect()`.
  The client stays `down` with the reason the loss gave it.
  `qbm-redis-test-system-lifecycle-in-reply-handler` holds the three entries.
- **A client may be destroyed by what it tells (Huly QB-1284).** The callback of a command that ends without a reply,
  `on_disconnected`, `on_down`, `on_connected`, `on_retry` (of a run, of a `retrying()` command that ended without a
  reply) and a `connect(callback)`'s verdict may each destroy the client that runs it, also inside `disconnect()`, which
  read the client again behind them. What the client had left to tell is discarded with it. The callback of a reply and a
  consumer's `on_message` still may not: the read below them is the client's own. They hand the client to the loop
  (`qb::io::async::defer`). The same suite and `qbm-redis-test-system-command-retry` hold it.
- **A callback may own the last reference to its client and end inside the call it is given to (Huly QB-1284).** A call
  moves its callback to where it is kept, and the one it was moved from may end there: a temporary, or the small target
  of a `std::function` whose library ends it as it moves it, as Microsoft's does. A setter ends the callable it replaces.
  When that end destroyed the client, the call went on with it. Every call that takes a callback -- the commands, the
  subscriptions, `connect()`, `connect_with_retry()`, `retrying()`, `following_redirects()`, a handshake's handle, the
  setters of a hook, a sink or a policy -- now touches nothing of the client once it is gone, and the callback is dropped
  uncalled. A hook that takes itself off its client while it runs keeps what it holds until it returns.
  `qbm-redis-test-system-callback-ends-in-the-call` holds each call, given its callback in each way.
- **A callback may own the last reference to its client and end after its reply (Huly QB-1284).** With
  `client->get([keep = client](auto &&) {}, key)` a client lives as long as its last command. The callback ended
  inside the client's own read, and the client with it, while that read went on. What the end of a callback, a hook, a
  sink or a policy may release now outlives the read: told a reply, or replaced by a handler of the client, it ends in
  the same pass of the loop, after the pass's other handlers, before what `qb::io::async::defer()` queued and before
  `await()` returns. One whose type is trivially destructible -- no capture, `this`, pointers -- and an awaited command
  end as before; no command allocates more. `qbm-redis-test-system-callback-ends-in-the-loop` holds each way for a
  callback to end.
- **A command refused its memory is not sent, and the replies keep their commands (Huly QB-1284).** A command was written
  in the connection's buffer, then a place taken for its reply. Where that place asked for memory and was refused, the call
  threw `std::bad_alloc` and the command left all the same: its reply went to the command behind it, and so on, each
  command given the reply of another. 3.3.0 reads the same (not run there). A call that throws now leaves nothing of its
  command, whose callback is not called: a command, awaited or not, sent or held until the client is ready, a
  subscription, a `monitor()`, a batch. `qbm-redis-test-system-refused-allocations` refuses each allocation in turn, here
  and in the five entries below.
- **A `multi()`, an `exec()`, a `discard()` or a `reset()` that never left leaves the transaction as it was (Huly
  QB-1284).** Refused within the call, by an exception or by its callback -- its memory refused, a `MONITOR` that owns the
  connection --, it was recorded as sent all the same: `is_in_multi()` said `false` of a transaction the server still had
  open, in 3.3.0 too, and what followed was not known to be queued in it. The callback told within the call already reads
  the transaction as it is, and may close it, open another or destroy the client.
  `qbm-redis-test-system-transaction-replies` holds it too.
- **An awaited command whose argument there is no memory to copy throws (Huly QB-1284).** A command keeps its arguments --
  a key, a value, a list -- until it is awaited. Built by cl as C++20, that copy was made where no exception may leave:
  refused, the program ended, in 3.3.0 too. The call throws `std::bad_alloc` and nothing was sent, as with every other
  compiler. And a command that is moved moves what it keeps, where it copied it again.
- **A `cluster_node` is read whole or refused (Huly QB-1284).** It was read by a `std::istringstream`, which keeps a refused
  allocation to itself: a CLUSTER NODES line was then a `ProtoError`, or a node that serves fewer slots than it does. The
  `std::bad_alloc` now goes to who reads it, as for every other type. Cases: `ReplyAllocFailure`, each allocation of the
  reading of a node, a list, scores and streams refused in turn.
- **A reply there is no memory for ends the connection, not the program (Huly QB-1284).** Reading what arrived asked for
  memory in functions that throw nothing: refused, `std::terminate`, in 3.3.0 too. The link ends as on a frame that is not
  valid, and each command in flight is told `disconnected`. So does a command timeout whose watcher there is no memory for,
  to start it or to let it wait: the commands in flight, and those sent after them, stayed without a deadline. What is held
  then fails with `no memory for the deadline of the commands held`, and a handshake ends its attempt, where a server that
  never answered kept both for good. Telling a loss asks for no memory. An `await()` made in a callback of a link that ended
  returns when a read of the next link is refused its memory: no later wait served that link.
- **A connect refused its memory is told (Huly QB-1284).** An allocation refused in a connect, a handshake or a
  reconnection left the client `connecting` for good: no verdict, no `on_down`, and what was held never told. It is now an
  attempt that failed: a run makes its next one, and a client with none left is `down`. A `connect()`, a
  `setup_connection()` that throws in the call leaves the client as it was, and the server without a link.
- **A retry or a redirection there is no memory for ends with the failure it has (Huly QB-1284).** The command of a
  `retrying()` or a `following_redirects()` view whose next try could not be made was never told. A consumer's message that
  cannot be kept is counted among the dropped ones and in the gap `on_gap` tells; it was lost unsaid.
- **What a view or a handshake's handle starts may outlive it (Huly QB-1284).** `redis.retrying().scan(callback, "user:*")`
  asked for its second page through the view, a temporary that had ended with the statement: a read of freed memory, in
  3.3.0 too. The four scans that ask for every page by themselves -- `scan`, `hscan`, `sscan`, `zscan` -- keep the view, or
  the handle, they were started from. A `multi()`, an `exec()` or a `discard()` that a handshake's hook does not wait for is
  answered once the handle has ended, and wrote where it had been. `qbm-redis-test-system-view-ends-first` holds both.
- **`await()` relays a `break_parent()` asked while it spins (Huly QB-1246).** `await()` -- the client's and the
  consumer's -- pumps the loop with non-blocking passes until the replies are in, and the loop forgets a break at
  every pass: called from a watcher's handler of a main loop (`async::run()`), a `break_parent()` that another handler
  asked meanwhile was lost, and the main loop went on. Both now end their pump with qb-io's
  `listener::relay_break()` (qb 3.4): the main loop ends when the handler that awaited returns. Called from a
  deferred callback `await()` needed nothing: there qb's loop says a kept break again by itself. Held by
  `CommandRetry.ABreakAskedWhileAwaitSpinsEndsTheLoopItWasAskedOf`.

- **The reconnect suite's in-flight disconnect case holds its reply instead of racing it, and the command-timeout
  case sizes its stall from the fastest of five probes (Huly QB-1272).** `DISCONNECT_WITH_SLOW_COMMAND_IN_FLIGHT`
  could go red on a loaded host: it needed a Lua `EVAL` busy-loop's reply not to arrive within a 50 ms send-flush
  settle, and the stall was sized from one probe timed on the test's clock -- a descheduled test process reads the
  probe slow, the stall comes out short and the reply beats the disconnect. The case sends a `BLPOP` on a key nobody
  pushes now and waits until a second connection's `CLIENT LIST` shows the server holding it blocked (`flags=b`,
  `cmd=blpop`): in flight by construction, answered only by the disconnect (`"disconnected"`).
  `COMMAND_TIMEOUT_DROPS_CONNECTION` keeps the stall -- the client deadline applies to `EVAL`, not to `BLPOP` -- sized
  from the fastest of five small probes and never fewer than 2e7 iterations, and a stall that comes out under the
  50 ms deadline fails with how long the command took and what sized it.

- **The retrying view: `await()` waits for a retry in its backoff, and a command behind an unanswered `multi()` is
  never retried (Huly QB-129).** A retry waiting for its backoff sat outside the client's queues, so `await()`
  returned before the command was done and `pending_reply_count()` said 0; it is the client's now, for both. "Inside
  MULTI" was read from MULTI's reply, so a read pipelined behind `multi()` before its `+OK` was retried outside the
  transaction; it is read from what was submitted. A retry waiting for its backoff when a `multi()` is submitted is
  not issued at all -- it would be queued inside that transaction, `+QUEUED` coming back as its value -- and its last
  failure is the outcome; a retry dropped with the loop ends its hold; and `reset()` through either view clears the
  client's transaction marker, as the client's own `reset()` does. `is_in_multi()` is set by a MULTI's `+OK` only when
  no EXEC, DISCARD or RESET was submitted after it (`multi(); reset();` pipelined left it `true`). `stats().retries`
  counts the commands issued again -- a retry a `multi()` cancels is not one -- and `on_retry` announces each one
  scheduled. Held by `qbm-redis-test-system-command-retry` (a scripted loopback server).
- **A completion delivered after the thread's loop is destroyed is dropped (Huly QB-1246).** The three completions
  of the client (`redis.h`: the connect slot, the transport connect, `redis_awaiter`) resumed their coroutine through
  `coro_scheduler().schedule_resume()`; from the destructor of a client with static storage, after the main thread's
  `listener::current`, that reached the destroyed listener. They go through
  `qb::io::async::resume_via_current()`: queued on the thread's current scheduler while the loop lives -- the rule
  of qb-io's own wakers; it was the thread's listener's scheduler, which is the same one on a core -- and dropped
  once it is gone. A client with static storage that never connected -- the two unit tests `empty-arg-guards` and
  `transaction-args-validation` hold one -- is also released without reading the destroyed listener
  (`listener::release()`, in qb), a read that was silent on 3.3.0. Requires qb of the same version.
- **An awaited variadic command takes a string literal, and keeps its text (Huly QB-1284).** `co_await redis.xdel("s",
  "1-0")`, and the same for `xack`, `cluster_addslots` and `cluster_delslots`, did not compile: the 28 variadic commands
  take a literal, a `const char *`, a `std::string`, a `std::string_view` or a number in both forms. An awaitable that
  is awaited later wrote whatever a `std::string_view` or a `const char *` it was given pointed at by then; the 28
  commands and the raw `command<Ret>(name, args...)` copy that text, inside a pair, a tuple, an optional or a container
  too. The callback form writes its arguments inside the call and copies nothing. Held by
  `qbm-redis-test-system-variadic-commands`.
- **`exec<qb::redis::pipeline_result>()` reads a committed transaction of mixed replies as committed (Huly QB-1284).**
  The call the pages give for mixed replies decoded each command's reply as a list of its own, so a transaction with one
  `SET` or `INCR` in it read `ok() == false`, as an aborted one does, and a program that retries on that ran it twice.
  It is `ok()` now whenever the server committed, one command's error included. Its type is unchanged,
  `Reply<std::vector<pipeline_result>>`: one summary a command, the values in `raw()`. An aborted transaction is not
  `ok()`, and its raw value is null. `exec<Result>()` with a type of one's own decodes as it did. Held by
  `qbm-redis-test-system-transaction-replies`.
- **`AsyncResult<T>` is one type in C++20 and in C++23 (Huly QB-1284).** It held a `qb::expected`, which is
  `std::expected` in C++23 and qb's own type in C++20: an `AsyncResult` handed from a file compiled in one mode to a
  file compiled in the other read a value as an error, and an error as a value. It has its own storage now, the size is
  the one it had, and `value()` of a failure throws `std::logic_error` in both modes, as it did in C++20; in C++23 it
  threw `std::bad_expected_access<std::string>`. One C++20 case changes: `AsyncResult<qb::unexpected<std::string>>`
  made from a string is an error, as for every other `T`; it was a value, and C++23 refused the type.
- **An awaited command that throws as it starts unwinds its coroutine rightly under MSVC (Huly QB-1284).** MSVC 19.51,
  optimising, unwinds a coroutine wrongly for an exception that leaves an `await_suspend` returning `void`: it can destroy
  objects declared after the `co_await`, which nothing had constructed. In 3.3.0 as well. The awaiters of the module --
  the command's, the connect's, the teardown's -- return `bool`, always `true`, which means the same and is unwound
  rightly.

## [3.3.0] - 2026-10-26

### Added

- **Explicit Redis metrics adapters (Huly QB-154).** Include `<qbm/redis/metrics.h>`
  to describe lifetime counters and a separate bounded command-family breakdown.
  An additional overload exports an explicitly enabled latency histogram with 31 exact
  inclusive finite bounds, an unbounded final bucket and no invented duration sum.
  Registration enables no clocks or hooks; disabling client latency discards its distribution.

- **Per-command retry: `redis.retrying(qb::redis::command_retry{...})` (Huly QB-133).** A view of the client -- its
  whole command surface but the transaction commands, coroutine and callback -- whose commands are retried when they
  are safe to send twice (a read-only verb, or an idempotent write with `idempotent_writes` on) and another attempt
  can help (no answer while the client is ready or reconnecting -- the retry is then held behind the handshake -- or
  LOADING / BUSY / TRYAGAIN / MASTERDOWN). **Never retried:** non-idempotent writes, SET with NX, XX or GET, ZADD with
  INCR, blocking commands, anything inside MULTI, anything on a client that is down or idle. Attempts and waits come
  from `command_retry::backoff`, a `qb::io::reconnect_policy` (3 attempts, 50 ms then 100 ms by default); the callback
  or awaiter sees one outcome, the last, unchanged -- `qb::io::async::with_retry` was not used: it retries on an
  exception, throws `retry_exhausted` when spent and loses the last `Reply`. Each re-issue counts in the new
  `stats().retries`. The command table's `idempotent` flag now describes a verb's plain form (ZADD is), the view
  refusing the options that break it. Pinned by `system/connection/command-retry.cpp`.

- **Sharded pub/sub: `ssubscribe`, `sunsubscribe`, `spublish` (Huly QB-127; Redis 7+).** A consumer subscribes to shard
  channels and receives their `smessage` frames as `qb::redis::message`s, through `on_message` or `receive()`; a client
  publishes with `spublish`. The (P|S)(UN)SUBSCRIBE commands share one counting path, keyed by
  `qb::redis::subscription_kind` (`channel`, `pattern`, `shard`): an unsubscribe-all of the shard channels resolves on
  the last confirmation; the confirmed shard channels are replayed on reconnection, one `SSUBSCRIBE` each (a cluster
  refuses several slots in one call), and a successful `RESET` forgets them. On a cluster the client follows no
  redirect: talk to the node that owns the channel's slot. An `smessage` used to be dropped as an unknown push. Pinned by
  `integration/pubsub/pubsub-sharded.cpp` (RESP2 and RESP3), `system/connection/co-consumer-lifecycle.cpp` (the replay,
  the unsubscribe-all count) and `system/connection/consumer-unknown-push.cpp` (an `smessage` is delivered).

- **Client observability: `stats()`, per-family latency, `on_command_complete` (Huly QB-134).** `qbm/redis/stats.h`,
  the mirror of qbm-pgsql's `stats()` / `on_query_complete`. `stats()` returns monotonic counts since construction: a
  client's `commands` (each counted once, when it completes, whatever way -- as many as the callbacks called), `errors`,
  `failed` (no answer), `held`, `by_family`; `reconnects` (ready connections reached after a lost one; `disconnect()`
  ends the session); a consumer's `gaps`, `messages_received`, `messages_dropped`. `set_latency_stats(true)` allocates
  21 per-family log2 histograms as one block, with a ring of send times kept in step with the replies, and times each
  command send to completion (`latency(family)`, `percentile(0.50/0.95/0.99)`); off, no clock is read for it and a
  reply's completion costs its counts and two predictable branches, inline. `on_command_complete(hook)` receives a
  `qb::redis::command_info` -- verb, family, outcome (`ok`, `error`, `failed`), error text, duration -- before the
  command's callback; without a hook a completion costs one branch. The verbs' families and flags
  (`blocking`, `read_only`, `idempotent`) live in one hand-maintained table (`command_traits_of`), which now also gives
  the command watchdog its blocking set. A command group's verb is resolved to its row at compile time
  (`detail::verb<"GET">`; a verb with no row does not compile): no lookup at all on that path, where the command
  watchdog's blocking set was hashed per command before; a verb named at run time (`command<T>(name, ...)`) is looked
  up once. `tests/unit/stats/command-traits.cpp` reads the command groups' sources and refuses any drift. Pinned by `system/connection/client-stats.cpp`.

- **The consumers' side of the reconnect contract (Huly QB-126b, QB-1091).** `qb::redis::message` gains
  `kind` (`message_kind::data` or `message_kind::gap`), `gap` (a `qb::io::gap_info`: `reason`, `lost`) and `is_gap()`;
  both consumers gain `on_gap(cb)`, told each time a gap marker enters the stream. A consumer keeps the subscriptions the
  SERVER confirmed (a confirmation frame adds or removes a name; a successful RESET forgets them all) and its handshake
  replays them on every reconnection; ONE gap marker -- an empty channel, which a published message never has -- is
  queued before the new connection's first message, and a message that arrives during the replay queues behind it. A
  full `co_consumer` queue is a gap too: `on_message_dropped` still fires for each loss, and one coalesced marker carries
  the count. Markers are always on. Pinned by `system/connection/co-consumer-lifecycle.cpp` (replay on the wire, marker
  order, overflow count, the stream's end) and `reconnect-disconnected-callback.cpp` (the callback consumer's marker).

- **The connector's side of the reconnect contract (Huly QB-126a, QB-1090; `qb/io/reconnect.h`).** Every client and
  consumer reports where it stands and why it went down in qb-io's vocabulary: `state()` (`idle`, `connecting`,
  `handshaking`, `ready`, `reconnecting`, `down`), `down_reason()` (`user`, `peer`, `protocol`, `retries_exhausted`,
  `handshake_refused`), and three hooks, empty until set and read only on those transitions -- `on_connected()` each
  time the client becomes ready, `on_disconnected(down_reason)` once for every ready connection lost (the two strictly
  alternate), `on_down(down_reason)` when it reaches `down`. The handshake a connection needs is configured once and
  run on EVERY connection, the first one included, before any held command: `with_resp3()` (HELLO 3, which then also
  carries the credentials), `with_auth(password)` / `with_auth(user, password)`, `with_select(db)`, and
  `set_handshake(hook)`, a `task<bool>(handshake_client &)` whose handle writes on the link only while that handshake
  runs (a leaked copy fails with `"handshake over"`), so no other coroutine can slip a command past the gate. A refusal
  -- an error reply, or the hook returning `false` -- is terminal (`handshake_refused`); LOADING, BUSY, TRYAGAIN and
  MASTERDOWN, a link lost during the handshake, or a handshake past the attempt's connect timeout are one more attempt.
  Pinned by `system/connection/reconnect-contract.cpp` (a loopback peer that reads every command off the wire) and the
  live `HANDSHAKE_*` cases of `integration/connection/connection-commands.cpp` (an ACL user created on the server under
  test: WRONGPASS and NOPERM refuse, the user, database and protocol are replayed after a `CLIENT KILL`).

- **A daemon-free client round-trip instrument (Huly QB-248).** `qbm-redis-bench-client-roundtrip`
  measures complete callback GET batches over persistent loopback connections, including the event loop and
  in-process peer. The peer reads and verifies commands before answering; every batch checks reply identity,
  payload, counts and an empty pending-reply FIFO outside timing. This is a benchmark instrument, not a client
  latency result or a completed Windows performance baseline.

- **RESP3 metadata is available through `Reply<T>::attributes()` (Huly QB-136).** It returns a borrowed
  `const parser::Map *` to the outermost attribute block, or null when absent. The map lives with `raw()`;
  nested metadata blocks remain separate. The accessor adds no reply state or metadata copy.

- **`sortKeyGet` / `sortKeyRoGet` read `SORT ... GET` replies that hold a missing key (Huly QB-644).** A `GET` pattern
  whose referenced key does not exist answers nil for that element; `sortKey`'s `std::vector<std::string>` cannot hold
  it, so the whole reply failed with a decode error. The new pair sends one `GET <pattern>` per pattern after the
  options and returns `Reply<std::vector<std::optional<std::string>>>` -- one entry per pattern per sorted element,
  `std::nullopt` for a missing key, distinct from an empty string. `sortKey` and `sortKeyRo` keep their type for 3.x
  source compatibility: their elements are strings, and a nil there still fails the reply instead of becoming `""`.
- **`xclaim_justid` returns claimed stream IDs without entry fields (Huly QB-677).** Both coroutine and callback forms
  return `Reply<std::vector<std::string>>`, keeping the server's ID strings intact. The existing `xclaim` keeps its
  `Reply<stream_entry_list>` contract for field-bearing claims and rejects a `JUSTID` option locally before Redis can
  transfer ownership and leave the client with a decode error. Other XCLAIM modifiers remain available in either form.
- **A coroutine parked on Redis says so in qb's `CoroutineScheduler::dump()` (Huly QB-71).** `redis_awaiter` (every
  command) and `connect_awaiter` begin their `await_suspend` with `qb::io::async::track_suspension(h, ...)`: with
  suspension tracking on, the dump shows the coroutine waiting on `"redis"` or `"redis connect"`, for how long. An
  awaiter without the call would leave the coroutine with the record of its previous wait, ageing. Off -- the default
  -- the call is one predictable branch. Pinned by `THE_DUMP_SAYS_A_COROUTINE_WAITS_ON_A_CONNECT_THEN_A_COMMAND` in
  `tests/integration/connection/connection-commands.cpp`; qb's `scripts/check-awaiter-tracking.py`, run over this
  module from the superproject, refuses an awaiter without it.

### Changed

- **Reuse the ordinary reply's dispatch precondition (Huly QB-1086).** The private decoder exposes the
  already-checked non-Attribute root to the optimizer, avoiding a redundant attribute branch while retaining
  public parser customizations, attributed errors, original reply ownership and once-only callback delivery.
  Nested values still pass through their own attribute checks. No API or object-layout change.

- **Behaviour change -- a consumer's stream ends only when the consumer is down, and says where it has holes (Huly
  QB-126b).** A `co_consumer` closed its queue on every lost connection, so `while (auto m = co_await receive())` ended
  on a server restart even with a reconnection run armed, and the subscriptions were gone; the receive loop now stays
  parked across a reconnection, the confirmed subscriptions are replayed, and `receive()` yields `std::nullopt` only once
  the consumer is `down` (`disconnect()`, a loss with no run, a run that gave up) -- `down_reason()` says why. Both
  consumers now deliver gap markers: a receive loop or an `on_message` callback must test `is_gap()` (or read an empty
  channel) before using `channel`.

- **Behaviour change -- an explicit `disconnect()` is terminal, and only a peer's loss is recovered (Huly QB-126a,
  QB-1090).** With a `RetryPolicy` armed, `disconnect()` used to start the reconnection run too -- the opposite of the
  qbm-http clients. It now leaves the client `down` with `down_reason::user`, whatever the policy; a run starts only for
  a loss the client did not ask for: the peer closed or reset the link, a frame the parser refused, or the command
  watchdog's own drop. A program that called `disconnect()` to force a reconnection calls `connect()` again. What a
  failure callback run by a loss decides stands: a `disconnect()` there is terminal too, and a `connect()` there owns
  the client -- the loss neither starts a run nor takes the client down behind it.
- **Behaviour change -- `connect()` resolves, and `is_connected()` is true, only once the handshake ran (Huly
  QB-126a).** `_connected_flag` used to be set as soon as the transport was up, before anything the session needed.
  `connect()`, `connect_with_retry()` and the callback form now resolve when the configured handshake succeeded (`true`)
  or the attempt failed, was refused or superseded (`false`); a connect while a connection, a handshake or a run is in
  progress resolves `false` at once. `setup_connection()` adopts the socket and runs the handshake on it.
- **Behaviour change -- work is held while the client is not ready, and nothing waits for ever (Huly QB-126a).** A
  command submitted during a disconnect used to be written at once and leave first on the next connection, ahead of any
  `auth()` the program sent after reconnecting (`-NOAUTH` on a protected server); with no run armed, or after the run
  gave up, it never completed. Now a command submitted while `connecting`, `handshaking` or `reconnecting` is HELD and
  leaves, in submission order, after the handshake; it fails once with the reason when the client goes `down`
  (`"disconnected"`, `"reconnection attempts exhausted"`, `"handshake refused: <server text>"`), or with
  `"command timed out"` once it waited `set_command_timeout()`. A command submitted while the client is `idle` or
  already `down` fails on the next loop pass (`"not connected"` or the down reason) -- never inside the call, so a
  failure callback that submits again cannot recurse. In-flight work still fails once with `"disconnected"` (or
  `"command timed out"` from the watchdog) and is never replayed. `await()` and `pending_reply_count()` count held
  commands too; from inside a coroutine, `co_await` the command instead of calling `await()`, since the connection, its
  handshake and the reconnection run are coroutines that wait for that body to yield.
- **Source change -- `cb_consumer::on_disconnected` takes `std::function<void(qb::io::down_reason)>` (Huly
  QB-126a).** It was `void(qb::io::async::event::disconnected &&)`, called on every transport loss; it is now the
  connector's hook, shared by the client and both consumers, called once per ready connection lost with its cause
  (`user`, `peer` or `protocol`), after the work in flight failed and before the reconnection decision -- disarming the
  policy there still prevents the run (QB-663). The constructor's fourth argument changed with it.
- **`qb::redis::...::connect_awaiter` is neither copyable nor movable (Huly QB-1000, the redis part).** A copy shared
  its completion flag with the original, and destroying the copy cancelled the original's connect. Every use returns it
  as a prvalue or awaits it where it was named; `system/connection/reconnect-contract.cpp` holds the property with a
  `static_assert`.

- **`qb::redis::RetryPolicy` is qb-io's `qb::io::reconnect_policy` (Huly QB-126).** One reconnection policy for
  qbm-redis, qbm-pgsql and the qbm-http clients (`qb/io/reconnect.h`); every field and builder keeps its name, and
  `connect_with_retry()` now takes its waits from the policy's own `next_delay()`. Three readings change, none in a
  sane policy: `RetryPolicy{}.connect_timeout` reads `0` where it read 3 s -- zero means "the client's own", and the
  client's own is still the 3 s of a plain `connect()`, so each attempt's deadline is unchanged; an `initial_delay`
  above `max_delay` now waits `max_delay` (it waited the larger value once, then the cap); a `multiplier` below 1
  reads as 1 (the waits used to shrink).

- **Source change -- `client_unblock()` replies `Reply<bool>`, was `Reply<status>` (Huly QB-652).** `CLIENT UNBLOCK`
  answers the integer `1` when it unblocked a blocked client and `0` when the ID names none; a status cannot decode
  either, so every call -- whatever happened on the server -- reached its caller as a failed reply. Both forms now
  yield `true` / `false` (the module's type for a 1/0 outcome, as `expire` or `sismember`). No program ever received a
  successful `Reply<status>` from this command; a callback spelled `Reply<status>&&` now fails to compile and moves
  to `Reply<bool>&&`.
- **Source change -- `command_info()` replies `Reply<qb::json>`, was `Reply<std::vector<std::map<std::string,
  std::string>>>` (Huly QB-653).** COMMAND INFO answers each name with a positional array of mixed types (flags,
  key specifications and subcommands are nested aggregates); the old decoder paired neighbouring positions as
  string keys and values, failed outright on Redis 7+ and on RESP3, and dropped the failure's reason. The reply is
  now a JSON array with one object per requested name -- `name`, `arity`, `flags`, `first_key`, `last_key`, `step`,
  `acl_categories`, `tips`, `key_specifications`, `subcommands` (each subcommand the same object), as far as the
  server sends them, native types kept and key specifications objects in RESP2 and RESP3 alike -- or `null` for a
  name the server does not know. Failures keep their reason and raw reply. The old type never carried a correct
  entry, so only code written against it needs the new type.
- **The maintainer approved the limited 3.3 source exception for result-function addresses (Huly QB-286).**
  Ordinary calls are unchanged; an untyped helper or parser-member address can require `<>` to select the
  caller-side template. This prevents mixing C++20/C++23 result representations and inline bodies.
  The general source-compatibility policy remains in force; Huly QB-1019 tracks restoring the former
  syntax without losing ABI correctness or ordinary-path performance.

### Fixed

- **Wall-clock timing for batched reply dispatch (Huly QB-1116).**
  `BM_TReply_SuccessDispatchBatch` selects `UseRealTime()` for its 64- and 128-reply batches.
  Durations and rates use the instrumented wall-clock windows, avoiding rate calculations from
  CPU fragments rounded to zero. Work, pauses and validation stay unchanged; timing-boundary
  overhead remains, so this is not a pure callback cost. Historical CPU results remain separate.

- **Automatic ZSCAN retains the failed page's error (follow-up to Huly QB-645).**
  A server error or disconnect now reaches the final callback with its diagnostic and
  any previously collected member/score pairs. The aggregate still has no single raw
  reply. The existing command-reply suite covers first-page and later-page failures,
  successful pagination and an empty intermediate page.

- **The BITPOS warning note separates history from current source (Huly QB-1102).** Remove
  an unpinned former line number and retain the verified optional-decoder reference. The
  command, conversion and emitted arguments are unchanged.

- **Report callback failures while rejecting a malformed consumer reply (Huly QB-1099).**
  The protocol-error fallback now logs both standard and non-standard callback exceptions
  before reporting the original protocol error. The failed callback still runs once and the
  next queued reply remains deliverable. Named-callback lifetime and move-only temporary
  callback behavior are pinned on the live pipeline; no command-forwarding policy changes.
  `AsyncResult<void>::error()` is documented to throw `std::bad_optional_access` on success;
  check `has_error()` first.

- **The reconnect tests assert what happened, not a state that may already be over (Huly QB-1090, with qb's
  QB-1103).** `RECONNECT_THEN_PING` killed the client from a second connection through `run_sync()`, then polled for
  `is_reconnecting() || !is_connected()`. A run's first attempt is immediate, and a RESP2 client with nothing to
  handshake is ready again a loop pass or two after the loss: once qb's `run_sync()` parked in the backend instead of
  sleeping 1 ms, the client was usually back before the poll began, and the RESP2 case failed 438 runs in 500 (WSL2,
  g++-14 release, a live Redis 8.0.2) while the hooks and `stats()` recorded the loss, one reconnection and a PING
  answered. The PING is now submitted from `on_disconnected`, where the client reads `reconnecting`, and the case
  asserts it was held, then answered after exactly one counted reconnection, in both protocols.
  `system/connection/reconnect-carries-nothing.cpp` waited on `is_reconnecting() || is_connected()`, already true
  before the client read the drop, so its pending-reply check counted the command still in flight; it now waits for
  that command's failure. `readme/connection.md` says to observe a run through its hooks or `stats().reconnects`.
- **Scheduled tests and documentation checks select their intended inputs (Huly QB-558–560, QB-621).**
  Nightly uses paired `develop` branches, doc-lint triggers on checker and workflow edits,
  the pull request template points to the public superbuild recipe, and clang-tidy includes
  module headers. The qbm-http and qbm-pgsql lanes had these since the same tickets; this
  repository had been left out. clang-tidy 22 over the module's 53 translation units now shows
  357 warnings in its own headers that the old filter hid, 353 of them one class (a forwarding
  reference passed to `std::move`), tracked as Huly QB-1099.
- **Typed replies accept RESP3 attributes at every generic decode level (Huly QB-136).** Decorated scalars,
  strings, optional values and container elements decode their underlying value; decorated errors preserve the
  server's message. `raw()` retains the complete original reply, and callbacks still complete once even if they
  throw. Attribute traversal is iterative and introduces no fixed limit beyond the configured wire parser.
  Attributed reply dispatch is isolated in a private out-of-line member. Both decoder instantiations retain
  public parse customizations and direct result construction, with each callback invoked after decoding returns
  and outside the catch boundary.
- **SCAN, SSCAN and multi-key HVALS retain their failure reason (Huly QB-645).** Automatic scans keep the
  failed page's error alongside accumulated items; HVALS retains the first explicit error and successful sibling
  values. Aggregates keep `raw()` empty. CONFIG GET and the coroutine TIME adapter preserve the error and raw
  value of their single source response on both success and failure.

- **`disconnect()` ends the connection for the server too (with qb's Huly QB-1060).** qb-io's standalone
  `dispose()` left the socket untouched, so the server kept listing the client until the object was
  destroyed. With qb's fix the sending side is shut down at teardown and the server drops the client at
  once; the descriptor is released at destruction or the next connect. Pinned, RESP2 and RESP3, by
  `DISCONNECT_ENDS_THE_CONNECTION_FOR_THE_SERVER` in `tests/integration/connection/connection-commands.cpp`.
- **A missing key's nil is a successful reply for counted `LPOP` / `RPOP` and `MEMORY USAGE` (Huly QB-655).** Redis
  answers nil when the key does not exist -- never written, emptied by the last pop, expired -- and the
  `std::vector<std::string>` / `long long` decoders refused it, so the normal outcome surfaced as a failed reply,
  indistinguishable from a real error. The commands now decode `std::optional` and deliver the nil as an empty vector
  and `0` bytes; `raw()` keeps the server's nil. With a count above zero an empty vector means the key was absent.
  The reply types are unchanged for 3.x source compatibility (an optional result is the 4.0 shape).
- **`ParserConfig::strict_mode` is honoured (Huly QB-633).** It was declared and read nowhere. The one-shot
  `parser::parse(data, config)` -- the entry point whose input is complete -- now fails with `PROTOCOL_ERROR` when a
  byte is left after the value; an unfinished value stays `INCOMPLETE_DATA`, and the default (`false`) keeps the
  first value as before. The streaming `RespParser` never applies it: its next bytes are the next pipelined reply.
- **A moved-from `InputBuffer` is an empty ring that grows again (Huly QB-631).** The constructor already turned a
  zero capacity into one byte, but the defaulted move left the source's cursors over storage it no longer owned:
  `size()` reported phantom bytes, `consume()` divided by a zero capacity and the next `append()` wrote through a
  null pointer (or, with the write guarded, doubled a zero capacity forever). The moves now reset the source's
  cursors, and zero storage is a valid empty buffer whose next append grows from one byte.
- **The TLS connection recipe selects a TLS transport before using `rediss://` (Huly QB-696).**
  The plaintext `tcp::client` and `tcp::ssl::client` are distinct aliases; the URI alone cannot upgrade one.
  The example keeps peer verification enabled with a private CA and identifies disabling verification as a separate choice.
- **The Redis references describe the values and units callers actually receive (Huly QB-658, QB-697, QB-700, QB-702, QB-707, QB-694).**
  INFO and CLIENT LIST return raw text boxed in a JSON string; HELLO RESP2's flat map becomes a JSON object; LREM
  distinguishes positive, negative, and zero counts. The time table separates relative durations, absolute expiry
  instants, and raw millisecond integers. The integration guide covers both source builds and installed CMake packages,
  and no longer suggests separate GET and SET as an atomic replacement.
- **Redis coroutine command guides identify their lazy start (Huly QB-699).** Constructing a
  command awaiter captures arguments but does not enqueue a request. Multi-stream XREAD
  validation in the coroutine form runs at `co_await`, while callback forms validate at the call;
  local `invalid_argument` remains separate from Redis errors carried in `Reply<T>`.
- **The shipped API documentation guard checks code names and every citation (Huly QB-561, QB-562).**
  It ignores comments and literals when indexing C++ identifiers, and a valid first
  citation cannot hide an invalid later one.
- **The CI guide reports the current Redis test roster by capability (Huly QB-688).**
  It distinguishes registered tests from each run's executed and skipped counts.
- **String-valued `AsyncResult` distinguishes success from failure (Huly QB-638).**
  `AsyncResult<std::string>` now accepts its string value without colliding with the error
  constructor. `AsyncResult<T>::from_error(std::string)` and its `void` specialization
  explicitly construct a failure, including an empty error message. Existing valid
  constructors keep their meaning and result storage is unchanged.
- **Coroutine key/module wrappers accept string literals (Huly QB-642).** `exists`, `touch`,
  `unlink` and variadic `module_load` forward the values held by their captures instead of
  reapplying the original array type. Owning lvalues are still copied, rvalues moved, and
  pointers and string views remain borrowed until command serialization.
- **HSCAN carries its requested output container through every page (Huly QB-643).**
  The coroutine cursor form and callback-only automatic form preserve `Out`; maps and
  sequences use their corresponding insertion operation. Automatic scans retain terminal
  page errors and complete once after ordinary page setup or accumulation failures;
  a throwing completion callback cannot cause a second completion. Automatic output must
  own its data: nested standard containers/wrappers of `std::string_view` are rejected at
  compile time. Use cursor pages and retain their replies for borrowed views; custom
  parse-result types remain responsible for their ownership.
- **Score-member extraction rejects oversized pair indices (Huly QB-637).** A supplied
  index such as `SIZE_MAX` now returns the existing short-pair error before array access,
  instead of overflowing the `index + 1` bounds check.
- **View-buffer skips saturate without cursor overflow (Huly QB-632).** A large `consume()` count no longer
  wraps a positive cursor backwards; ordinary streaming consumption retains its existing bounds.
- **Unsigned numeric JSON command arguments retain their decimal value (Huly QB-639).** Values above
  `INT64_MAX` are formatted from their unsigned subtype, including nested JSON arguments. Integer JSON
  formatting uses a local character buffer rather than a temporary string; the RESP argument count is unchanged.
- **`CLIENT KILL` honors `skipme=false` (Huly QB-654).** Both boolean values now emit an explicit `SKIPME yes/no`
  filter, preserving the integer-count reply and allowing the calling client to be included when requested.
- **`ROLE` retains its positional Sentinel reply (Huly QB-656).** All roles keep native arrays, integer offsets
  and opaque string names. Command-specific decoding leaves the generic JSON flat-map policy unchanged.
- **`command_stats()` reads the native INFO section (Huly QB-657).** It issues `INFO commandstats` and returns
  an object of exact native `cmdstat_*` keys and complete text values. Native and decode errors retain their
  reason and raw reply; generic `info()` keeps its raw JSON-string result.

- **Stream IDs round-trip across the full Redis unsigned 64-bit domain (Huly QB-640).** Typed `XADD` and `XRANGE`
  no longer report a local decode error after Redis accepts an ID component above `INT64_MAX`; both RESP2 and RESP3
  preserve values through `UINT64_MAX`. The reply parser and server-side extractor reject numeric overflow and
  negative components; the static helper retains its best-effort fallback to zero for invalid components.
  `stream_id` keeps its two public `long long` fields and 16-byte aggregate layout
  for 3.x source compatibility, while `from_unsigned`, `timestamp_u64` and `sequence_u64` expose the native domain.
  Raw signed fields may read as negative for high IDs; `to_string` and ordering interpret their bits as unsigned.
- **`MONITOR` keeps its callback for the full stream (Huly QB-651).** The initial `+OK` is followed by each observed
  command on a dedicated connection; the stream no longer consumes ordinary FIFO replies. `RESET` or `QUIT` ends it at
  its own reply, and disconnect reports one terminal failure without replaying MONITOR on reconnect. Other commands
  on that connection fail locally until the stream ends. A disconnect requested from inside a line callback stops
  delivery before any other line already parsed from the same read batch; a pending `RESET` or `QUIT` callback fails
  on disconnect instead of consuming one of those leftover stream lines.
- **A throwing consumer disconnect callback no longer suppresses auto-reconnect (Huly QB-663).** The connector contains
  standard and non-standard exceptions from the disconnect notification, logs them, and then checks the current retry
  policy. A callback may still disable that policy before the decision; pending replies fail once and no old subscription
  is replayed.
- **RESP argument counts now match the emitted bulks (Huly QB-634).** A `std::vector<char>` is one binary bulk string even
  when empty or longer than one byte. Containers of optional values and nested pairs/tuples count each present value,
  so the announced array length remains correct without changing the omitted-optional wire contract.
- **A throwing success callback is invoked once (Huly QB-635).** Only decoding exceptions become failed `Reply` values;
  callback exceptions reach the existing dispatch boundary after the reply has left the FIFO. A later pipelined reply
  still reaches its own callback. The decoder constructs the successful `Reply` directly from the parsed value,
  without an intermediate optional; decoding failures keep the original raw reply and resolve the callback once.
- **Floating command arguments retain their significant digits (Huly QB-636).** Locale-independent `std::to_chars`
  emits a round-trip representation for `double`, including small `INCRBYFLOAT` and `HINCRBYFLOAT` increments that
  previously rounded to `0.000000` before reaching Redis. Numeric `json_value` and `qb::json` arguments to raw commands
  use the same floating path; integer argument formatting is unchanged.
- **Server-side `extract_*` helpers preserve their result across C++20/C++23 library and consumer builds (Huly QB-286).**
  A C++20 Redis archive returned qb's variant-backed `expected`, while a C++23 consumer interpreted the same
  symbol and bytes as `std::expected` (and vice versa). The compiled functions now exchange values and errors
  through stable output references; caller-side templates construct the mode's `qb::expected`. The public alias
  still selects `std::expected` when available. Ordinary calls keep their source spelling, but code taking a
  helper's address must name its template specialization (for example, `&extract_integer<>`); rebuild consumers.
- **The inline RESP parser keeps C++20 and C++23 result bodies separate (Huly QB-286).** Its public
  `parse()` methods, `parse_all()`, `has_complete_value()` and internal result helpers are now templates keyed
  by the caller's `ParseResult<Value>` type. Mixed-language translation units no longer fold a C++20 body into a
  C++23 call (or the reverse). Direct calls retain their spelling; code taking a function or member address needs
  an explicit specialization such as `&RespParser::parse<>`.
- **`RESET` on a Pub/Sub consumer resets the predicted subscriptions at its reply (Huly QB-641).** A later
  unsubscribe-all now expects the server's one empty-state confirmation rather than the old channel/pattern count;
  it cannot consume the next subscription's reply. While RESET is pending, Pub/Sub commands fail locally instead
  of predicting from an uncertain state. RESP2 and RESP3 integration cases cover both kinds of subscription.
- **`CLIENT REPLY OFF/SKIP` no longer orphan a typed reply handler (Huly QB-650).** Redis acknowledges neither mode,
  so the callback/coroutine API now fails locally before sending either command. `ON` still awaits the server's reply;
  a later command keeps its own FIFO slot. A one-way command API, if added, must distinguish local enqueue from a
  server acknowledgement.
- **An exact-capacity RESP reply is consumed once (Huly QB-623).** The input ring now reserves its sentinel
  on an append equal to its storage capacity and wraps the write cursor when an append ends at the physical boundary.
  Previously a 16 KiB reply could be decoded repeatedly without progress; the same stale-data state could follow a
  partial read near the end of a smaller ring. Unit controls cover exact/neighbor sizes, fragmented input and a
  complete parser drain.
- **A reconnection no longer carries anything of the connection that dropped (Huly QB-202).** The connector failed
  every pending handler on a disconnect but left the bytes of the commands not yet flushed in its output buffer: they
  went out first on the next connection, and their replies were handed to whichever commands were then first in line
  -- the reply FIFO off by one for the life of the connection. The buffers are now emptied where the commands are
  failed, before the handlers run, so a command a failing callback re-issues still leaves, in order, with the next
  connection.
- **`disconnect()` completes the teardown before it returns (Huly QB-202).** It used to defer it to the io watcher's
  next dispatch; a `connect()` completing first (libev runs pending watchers last-in, first-out) restarted the watcher,
  which cancelled the teardown: the commands in flight were never failed and received the new connection's replies.
  It now runs on the spot, through qb-io's new `disconnect_now()` -- without a loop pass, so a `disconnect()` called
  from a coroutine resumes nothing under it.
- **Destroying a client right after a command no longer reads freed memory when a command timeout is set (Huly
  QB-202).** The deadline watcher a command arms is a lazy coroutine: it first runs at the scheduler's next drain, and
  it read the client there before checking that the client was still alive. It now checks first -- and so does the
  auto-reconnect task, which `disconnect()` now spawns from inside the call. Both found under AddressSanitizer.
- **`co_consumer::receive()` ends when the consumer disconnects, and serves the next connection (Huly QB-252).**
  The consumer's `event::disconnected` handler was private and befriended only the base that routes the event, not
  the detector the route goes through, so it never ran: `while (auto msg = co_await consumer.receive())` stayed
  parked after `disconnect()` and after a peer drop, ending only when the consumer was destroyed -- the README's
  shutdown pattern rests on it. And a queue, once closed, stayed closed. Now a disconnect closes the queue:
  `receive()` yields what was already received, then `std::nullopt` while the consumer stays disconnected; after a
  reconnect it serves the new connection, starting with what was received and not yet read. (Since QB-126b the queue
  closes when the consumer goes down, a recoverable loss keeps it open, and the subscriptions are replayed: see
  Changed.)
- **A command whose arguments cannot be serialized leaves nothing behind (Huly QB-255).** `command()` queued the reply
  handler, then serialized the command, and an argument over 512 MiB (`REDIS_MAX_STRING_SIZE`) throws `SecurityError`
  halfway through the frame: the throw left an orphan handler at the tail of the reply FIFO and a partial RESP frame in
  the outbound pipe, so the next command went out behind the truncated one and the replies were handed to the wrong
  handlers -- and the exception reached the caller, the module's only one. A command is now serialized first, the pipe
  rolled back if that fails, and only then is its handler queued; the callback receives a failed `Reply`
  (`"String too large"`) before `command()` returns. The consumer's command and (un)subscribe paths do the same, and a
  subscription prediction is advanced only for a command that will reach the server.
- **`await()` from a coroutine body no longer aborts a debug build (Huly QB-253).** Documented as safe -- on a second
  client, say -- its nested loop pass re-entered the coroutine scheduler. Fixed in qb-io, where a nested pass now
  leaves the coroutines to the enclosing drain; a test pins it here. `readme/pipeline_and_await.md` now says what a
  coroutine body gives up: the `set_command_timeout()` watcher is a coroutine too, so there `await()` returns on the
  replies or a disconnect, never on the deadline.

### Documentation

- **Command and Pub/Sub documentation now preserves reply states and native Redis semantics (Huly QB-678, QB-679, QB-698, QB-701, QB-703–706, QB-708, QB-709, QB-695).** Examples distinguish failed replies, nil values, and empty values before dereference; HyperLogLog documents supported string vectors; hash migration no longer invents a variadic named `hset`; XGROUP/ZDIFF comments describe their real results; Pub/Sub distinguishes RESP2 restrictions from RESP3 and counts remaining channels plus patterns. The quickstart points `main.cpp` at the complete standalone program.

- **`ROADMAP.md` removed (Huly QB-137).** It described a hiredis-based parser (`redisReaderGetReply`) and a
  `*_async` API this module never shipped, listed the shipped pipelining as still to do, and `llms.txt`
  linked it, so agents were served it as current. The CHANGELOG and the published milestones are where
  what is planned and what shipped live.
- **`ReplyErrorType` is documented as what it is (Huly QB-142).** `readme/error_handling.md` said the parser
  classifies error frames into `ERR` / `MOVED` / `ASK`; nothing does yet -- every error, a Cluster redirect
  included, is `ok() == false` with the server's text in `reply.error()`, and the page now says to read
  its prefix.
- **Keyspace notifications (Huly QB-140)** -- a section of `readme/subscription_commands.md`: switching them
  on with `config_set`, subscribing with a pattern, and the three things to know (fire-and-forget,
  `CONFIG SET` refused on managed offerings, the subscription lost on a reconnect).
- **Six `readme/` citations re-derived (Huly QB-254).** Four ranges started one line early (`connection.md`,
  `server_commands.md`, `sorted_set_commands.md`, `transaction_commands.md`), and two cited `qb/json.h:283` -- the
  include spelling, which names no file in the tree -- now `qb/src/qb/json.h:283`; found by the strengthened
  `scripts/cite-check.py`, which also resolves another project's file against the sibling checkout in the
  superproject.

## [3.2.1] - 2026-09-24

Lockstep release with the qb 3.2.1 train; no change in this repository (the version says compatible, this section says unchanged).

## [3.2.0] - 2026-09-21

### Fixed

- **`Reply<T>::value_or` accepts a literal default.** The function was `auto`-returning with
  `return` statements that deduced different types for a literal (`const char *` against
  `std::string`, `int` against `long long`), so the idiom every doc taught -- `r.value_or("")`,
  `(co_await redis.zrevrank(k, m)).value_or(-1)` -- failed to instantiate and only a typed
  default (`value_or(std::string{})`, `value_or(-1LL)`) compiled; the unit test had only ever
  passed typed ones. The return type is the value's type on every path now (`T::value_type` for
  an optional `T`, `T` otherwise) and `qbm-redis-test-unit-reply-wrapper` pins the literal forms.

- **A RESP3 PUSH frame of a kind the consumer does not know no longer pops the reply FIFO (Huly
  QB-141).** `invalidate` (client-side caching on the tracking connection), `smessage` /
  `ssubscribe` (sharded pub/sub) and any future push kind fell through `RedisConsumer::on`'s
  dispatch to the command-reply path and resolved the handler at the head of the FIFO -- a
  permanent reply/command desynchronisation the moment such a frame arrived. They are dropped
  with a warning now, like every push the plain client already discards; a RESP2 ARRAY reply
  whose first element is not a pub/sub kind (`PING`'s `["pong",""]` in subscriber mode) keeps its
  path, since that IS the reply to the FIFO head. `qbm-redis-test-system-consumer-unknown-push`:
  no daemon -- the test is the server, a loopback listener it `accept()`s and writes raw RESP3
  into, so the frames cross the real socket, parser and dispatcher.

## [3.1.0] - 2026-08-30

Lockstep release with the qb 3.1.0 train. In this repository only one auction-house citation
re-keyed (its header tag was retired upstream).

## [3.0.1] - 2026-08-29

Lockstep patch with the qb 3.0.1 train (cut for qb-examples, Huly QB-4). In this repository only
tooling: a nightly CI run against qb's `develop` of the day, and `scripts/gen-llms-txt.py` strips
HTML comments by scanning rather than by regex; the one hyphenless `Verified against` marker in
`readme/module_commands.md` joins the corpus form.

## [3.0.0] - 2026-08-20

Tracks changes not yet part of a tagged release. Since 2026-08-11 that is **both** branches:
`main` was fast-forwarded to `develop` for the release, so the module version is **3.0.0** on either,
in lockstep with the qb framework; see the qb CHANGELOG for what makes that release major.

### Fixed

- **The reconnect suite's server stall was an iteration count, so its duration scaled with the
  host — and overrunning it was silent.** `reconnect-resilience.cpp` occupied the single-threaded
  server with a fixed 2e8-iteration Lua `EVAL` on a comment claiming *"measured ~0.6s for 2e8 on
  this box… it can never wedge the server indefinitely"*. The 0.6s was right and the conclusion was
  not: an iteration count is a WORK budget. Measured on one macOS box (Redis 8.10.0), same count:
  **601 ms** idle, **52 820 ms** under 20 CPU spinners — 10.5x past the server's 5000 ms
  `busy-reply-threshold`, past which the server answers `-BUSY` to every other client, the next
  case's connect times out and `GTEST_SKIP`s, **and ctest still reports the binary `Passed`**.
  The count is now calibrated against the server under test (`calibrated_stall_iterations`): a small
  probe `EVAL` is timed once per process and the real stall sized from the measured rate, making it
  a DURATION on any host — under that same load, a 1977 ms probe chose 4.0e6 iterations and stalled
  1188 ms. Bounding it from inside the script is not an option and the comment now records why:
  Redis freezes a script's view of the clock, so `redis.call('TIME')` returns the value cached at
  script start and only advances once the busy-script watchdog fires — a loop written to stop after
  300 ms of TIME measured **5033 ms**, i.e. exactly the overrun it was meant to prevent.
- **`CMakeLists.txt` had no `cmake_minimum_required()`, and a standalone configure died on an
  unhelpful error.** CMake reported `No cmake_minimum_required command is present` alongside
  `Unknown CMake command "qb_status_message"` — which reads like a missing include rather than
  "wrong entry point". This module is built from the qb-dev superproject, which loads qb's CMake
  helpers first; an *installed* qb ships none of them (`lib/cmake/qb/` carries only `qbConfig`,
  `qbConfigVersion`, `qbTargets` and the `Find` modules), so pointing `CMAKE_PREFIX_PATH` at one
  does not help — the exact mistake the old error invited. There is now a
  `cmake_minimum_required(VERSION 3.24)` and a guard that names the constraint and points at the
  superproject root and the `package` preset.

- **[`redis.h` L1631](https://github.com/isndev/qbm-redis/blob/cf80b8948ef7eb1aabc941a83bc32e90fbb3788e/src/qbm/redis/redis.h#L1631) broke any `-Werror` consumer**: `RedisCoroConsumer::on(disconnected &&e)`
  never used `e`, so a consumer building with `-Wall -Wextra -Werror` failed on
  `unused parameter 'e' [-Wunused-parameter]`. Nothing here saw it because CMake puts `-isystem` on an
  IMPORTED target, which silences every `-W*` inside the module's headers — for the one configuration
  CMake generates automatically. The parameter is now unnamed.
- **6 installed headers were not self-contained** — each compiled only because something else was
  included first: the four SCAN command headers (`hash`, `key`, `set`, `sorted_set`) call
  `QB_LOG_WARN` in their scanner-callback guard without `<qb/io.h>` (the macro then survives as an
  unexpanded call and the diagnostic is a baffling *invalid operands to binary expression*),
  `server_commands.h` takes a `qb::duration` and calls `qb::detail::to_ev_seconds` without
  `<qb/system/time.h>`, and `types.h` uses `qb::unordered_map` without
  `<qb/system/container/unordered_map.h>`.
  Both classes are now gated: the superproject's `package-consume.yml` runs
  `qb/scripts/check-installed-headers.sh` over the `qbm` tree, once plainly and once with `--hostile`
  (`-I` instead of `-isystem`, `-Wall -Wextra -Werror`).

### Changed

- **BREAKING — `client_kill()` now replies `Reply<long long>`, was `Reply<status>`.** `CLIENT KILL`
  answers with an *integer count of connections killed* in every form this wrapper can send: called
  with no arguments it sends `SKIPME yes`, so the filter form — which is the integer-replying one —
  is the only form reachable. Typing it as `status` mis-decoded that reply. The coroutine overload
  changed at [`server_commands.h` L162](https://github.com/isndev/qbm-redis/blob/72f58e74a219354270c3c7e632c48eb5e3050419/src/qbm/redis/commands/server_commands.h#L162)
  (`make_coro_command<status>` → `make_coro_command<long long>`) and the callback overload's SFINAE
  guard moved with it, so **an existing caller does not get a converted value — it gets no matching
  function, a hard compile error.** Migrate by changing the awaited/handled type:
  `auto n = co_await redis.client_kill(addr);` now yields a count, not a status. Found by
  `tests/integration/resilience/`, the first test to call it.

- **Logging call sites use qb's prefixed `QB_LOG_*` macros** (28 sites). qb 3.0.0 renamed
  `LOG_DEBUG` / `LOG_VERB` / `LOG_INFO` / `LOG_WARN` / `LOG_CRIT` to `QB_LOG_*` because the
  unprefixed spellings — three of which are also POSIX `<syslog.h>` names — reached every consumer
  of this module's umbrella header and silently replaced a consumer's own. qb still defines the
  unprefixed names as `#ifndef`-guarded aliases, and that guard is exactly why these call sites had
  to move: a consumer who defines `LOG_INFO` first now keeps their definition, and this module's
  headers would otherwise have started logging through *it*.

- **BREAKING — the public include prefix is now `<qbm/redis/...>`** (was `<redis/...>`). Every consumer
  edits its `#include` lines: `#include <redis/redis.h>` becomes `#include <qbm/redis/redis.h>`. The CMake
  target is unchanged (`qbm::redis`), and so is the installed location `<prefix>/include/qbm/redis/`.
  The old spelling existed only because `qb_register_module` made this module's include root its
  PARENT directory — the superproject's `qbm/`, which does not exist in this repository at all — and
  mirrored it with `<prefix>/include/qbm` on the consumer's include path. That put the maximally
  generic top-level name `redis` in every consumer's include namespace. Now the module's own `src/`
  IS the include root and is copied verbatim to `<prefix>/include`, so `<qbm/redis/...>` is the same
  string in this tree and in an installed prefix, and the two cannot drift.
- **The source tree moved to `src/qbm/redis/`** — one pure `git mv`, 100 % rename detection, zero
  content change, so `git blame` and every line-numbered citation survive intact. `commands/` and `parser/` moved with the root headers; nothing was renamed inside them, so
  `<qbm/redis/commands/string_commands.h>` is the old `<redis/commands/string_commands.h>` with one
  prefix changed.
  `tests/`, `readme/` and `scripts/` live BESIDE `src/`, never inside it, which is what
  makes a stray `#include <tests/fixture.h>` impossible rather than merely unlikely.
  The test suite now includes the shipped spelling instead of resolving `"../redis.h"` by string
  concatenation onto a `-I <mod>/tests` flag.
- **`project(qbm-redis VERSION ...)` is now `3.0.0`**, tracking `QB_FRAMEWORK_VERSION`. It had been
  left at `2.6.0` while the framework moved on. The module is not standalone-configurable (it calls
  `qb_register_module` / `qb_add_test`, which an installed qb does not ship), so its version can only
  ever mean "the qb this was built against" — and the structural breaks queued for 3.0.0 land hardest
  in the modules, where a package still claiming `2.6.0` would be actively misleading.
- **`scripts/doc-lint.sh` now validates the *value* of the `Verified-against:` markers**, not just
  their presence. It previously checked only that the marker existed, which is how every page in this
  module sat at `qb 2.6.0` across two version bumps unnoticed. The expected version is read from
  `project(qbm-redis VERSION ...)` — the one authoritative version available when this repo is checked
  out alone, as it is in its own CI — and cross-checked against `QB_FRAMEWORK_VERSION` whenever a qb
  tree is reachable. A version it cannot determine is a hard stop, never a skip.

## [2.6.0] - 2026-08-02

Aligned with the qb 2.6.0 framework release.

### Changed

- Test suite restructured into tiered `unit/` / `system/` / `integration/` / `benchmark/` directories.

### Fixed

- RESP3 map decoding, several reply-type conversions, and `MULTI` / `EXEC` transaction handling corrected.

### Documentation

- Narrative and reference docs overhauled; every page carries code-verified `src:` citations enforced by
  `scripts/doc-lint.sh`.

## [2.0.0]

Aligns qbm-redis with the qb 2.0 framework (C++20 baseline) and hardens the RESP protocol paths.

### Changed

- Time handling migrated to the canonical chrono model: connect and command timeouts, the `RetryPolicy`
  delays (initial / max / on-retry), and `debug_sleep` are `qb::duration`. Redis command arguments keep
  native units by design — `EXPIRE` takes seconds and `PEXPIRE` takes milliseconds, exposed through
  `std::chrono`-unit overloads — and reply TTL values stay integers. The retired `qb::Timestamp` /
  `qb::Duration` types are gone.
- Adapted to the qb C++20 baseline (`QB_CXX_STANDARD=20`, optional 23).

### Fixed

- Use-after-free of the connector in the auto-reconnect connect path.
- `parse<double>` now rejects trailing garbage (requires full consumption).
- Robust reply decoding: `uint64` `SCAN` cursor and non-throwing transforms.
- An over-counting server can no longer cross-resolve a command via a stray confirmation.

### Security

- Contain non-`std` handler exceptions at the `noexcept` `onMessage` boundary.
- Contain a throwing pub/sub message callback so the reply FIFO cannot desynchronize.
- Overflow-safe `ViewBuffer` length bounds (defense in depth).
- Fault on a corrupt RESP terminator and drop the dead destructive parse path.

[Unreleased]: https://github.com/isndev/qbm-redis/compare/v3.3.0...HEAD
[3.3.0]: https://github.com/isndev/qbm-redis/compare/v3.2.1...v3.3.0
[3.2.1]: https://github.com/isndev/qbm-redis/compare/v3.2.0...v3.2.1
[3.2.0]: https://github.com/isndev/qbm-redis/compare/v3.1.0...v3.2.0
[3.1.0]: https://github.com/isndev/qbm-redis/compare/v3.0.1...v3.1.0
[3.0.1]: https://github.com/isndev/qbm-redis/compare/v3.0.0...v3.0.1
[3.0.0]: https://github.com/isndev/qbm-redis/compare/v2.6.0...v3.0.0
[2.6.0]: https://github.com/isndev/qbm-redis/releases/tag/v2.6.0
