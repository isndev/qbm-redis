# Changelog

All notable changes to the qbm-redis module are documented here. The format is based on
[Keep a Changelog](https://keepachangelog.com/en/1.1.0/); the module tracks the qb framework's
[Semantic Versioning](https://semver.org/). Framework-wide policy is in the qb
[VERSIONING](https://github.com/isndev/qb/blob/main/VERSIONING.md) document.

## [Unreleased]

### Added

- **A client destroyed by its own callback stops a Debug build (Huly QB-1363).** A client destroyed directly from its
  own callback is undefined behaviour, as in 3.3.0: let the callback own the last reference, or call `disconnect()` and
  destroy the client once the callback has returned. A Debug build of the module stops there and says so.
  That callback is one that a read of the client runs: the callback of a reply, a consumer's `on_message`, `on_error` or
  `on_gap`. Outside that read, the callback of a command that ends without a reply, `on_disconnected`, `on_down`,
  `on_connected`, `on_retry` and the callback of a `connect(callback)` may still destroy it (an entry below, QB-1284).
  Any callback may still call `exit()` when the client is `static`. When it is `thread_local`, an `exit()` called by
  one of those callbacks can stop there too. A release build is unchanged.

- **An `await()` that cannot end stops a Debug build (Huly QB-1363).** It is one made from a coroutine while a command
  is held until the client is ready. The connection is a coroutine too, and waits for the one that runs: the command
  never leaves, and the program hangs, as in 3.3.0. `co_await` the command instead: the message says so. An `await()`
  whose commands have left still returns there. A release build is unchanged.

- **What a client, a consumer and a `node_pool` kept in static storage do at process exit is documented (Huly
  QB-1246).** `exit()` destroys the main thread's event loop before the objects with static
  storage, so a `static` client ends after the loop it ran on. No destructor of the module asks for that loop. A client
  or a consumer destroyed is not disconnected: what was in flight or held is discarded, and none of its callbacks runs.
  If they must run, call `disconnect()`, then `await()`, before the process exits. That also waits for what a view
  retries or has sent to another node, but not for the callback of a `connect()` in progress: run the loop until it is
  called. A `node_pool` destroyed disconnects its nodes first, and what was in flight on one fails with
  `"disconnected"`. See `readme/connection.md`.

- **A view that follows a cluster's redirections: `redis.following_redirects(nodes)` (Huly QB-129).** A command for a
  key that another node of a Redis Cluster serves is answered `MOVED <slot> <host>:<port>`, or `ASK` while the slot
  migrates. In 3.3.0 the caller reads that error and issues the command again itself. The view does it, as in
  `co_await redis.following_redirects(pool).get("k")`. A command answered `MOVED` is sent to the node it names, and
  one answered `ASK` is sent there with `ASKING` before it. The node that redirects a command did not run it, so
  writes and blocking commands are followed too. The view has the commands that `retrying()` has, in the coroutine and
  the callback form. Call the transaction commands, `monitor()` and `send_oneway()` on the client itself.
  See `readme/error_handling.md`.

- **`redirect_policy::max_redirects` bounds the redirections of one command, 5 by default (Huly QB-129).** Past it,
  the last redirection is the command's error. A bound of zero or less follows none. Set it with
  `redis.following_redirects(pool, qb::redis::redirect_policy{.max_redirects = 3})`. The view keeps no slot map: every
  command goes to the client first, so a key that another node serves costs at least one `MOVED` round trip per
  command.

- **What the view does not follow reaches the caller unchanged (Huly QB-129).** This is an ordinary error, a failure
  without an answer, a redirection whose host is `?`, a node the resolver does not have, a resolver that throws, and a
  command inside `MULTI`. "Inside `MULTI`" is read from what was submitted: a command pipelined behind a `multi()` not
  yet answered is not followed, nor is a redirection to a client with a `multi()` submitted. An empty host is the host
  of the node that answered.

- **`qb::redis::node_pool<Client>` holds the clients of the cluster's other nodes (Huly QB-129).** Construct it with
  `node_pool<Client> nodes{configure, connect_timeout}`. `configure` receives each new client before its first
  connection and sets what the node needs: credentials, RESP3, TLS, a handshake hook. `connect_timeout` is 3 s by
  default. `get(host, port)` creates the client on first use, connects it, and connects it again when it is down.
  `find(host, port)` creates nothing. Once the pool is being destroyed, `get()` returns `nullptr`. A resolver of the
  program may take the pool's place: `std::function<Client *(std::string const &host, std::uint16_t port)>`. A pool
  keeps the clients it created for its lifetime: use one pool for each client, on that client's thread.

- **A command that the view sends to another node still belongs to its client (Huly QB-129).** While the command is on
  another node, `await()` on the client waits for it and `pending_reply_count()` counts it once. When that node
  redirects it back to the client's own, neither sees it until the loop has submitted it there, and `await()` may
  return in between. An `ASKING` counts as one more reply on the client that sends it. When the client is destroyed,
  the command is dropped uncalled, as those of its own queue are. When the pool is destroyed, its nodes are
  disconnected first and the command fails with `"disconnected"`, inside the pool's destructor. A node's client
  destroyed with the command on it drops the command, and the client stops waiting for it. Destroyed before the
  command is sent to it, it fails the command with `"the redirection's node is gone"`.

- **`qb::redis::error_type(error)` and `qb::redis::parse_redirection(error)` read a redirection (Huly QB-129).** Both
  take `reply.error()`. The first reads the first word only, and returns `ReplyErrorType::MOVED`, `ASK`, or `ERR` for
  any other. Use the second to check the rest. It returns a `std::optional<qb::redis::redirection>` with `kind`,
  `slot`, `host` and `port`. The host may be empty or `?`, and an IPv6 address comes without its brackets. The result
  is empty for an error that is no redirection, a slot past 16383, a port that is not between 1 and 65535, a trailing
  word, and a host made only of colons.

- **Commands sent without their replies: `qb::redis::oneway_batch` and `redis.send_oneway(std::move(batch))` (Huly
  QB-902).** `client_reply("OFF")` and `client_reply("SKIP")` fail locally since 3.3.0, because Redis answers nothing
  to them. A batch collects commands with `add(verb, args...)`. Send it with
  `co_await redis.send_oneway(std::move(batch))` or `redis.send_oneway(callback, std::move(batch))`. The first form
  sends nothing until it is awaited. The client writes `CLIENT REPLY OFF`, the batch and `CLIENT REPLY ON` in one
  piece, behind the commands submitted before and ahead of those after. The `Reply<oneway_result>` comes at the
  server's answer to `ON`. `ok()` then says that the server processed every command, and `result().commands` how many
  there were. The replies are never sent, errors included: send only what may fail silently. An empty batch sends
  nothing and succeeds at once, its callback called inside the call. See `readme/pipeline_and_await.md`.

- **`oneway_batch::add()` says why it refuses a command (Huly QB-902).** It returns a `std::optional<std::string>`,
  empty when the command joined the batch, and keeps nothing of a refused one. Refused are the verbs that the server
  answers or acts on although replies are off (`ACL`, `ASKING`, `AUTH`, `CLIENT`, `HELLO`, `MONITOR`, `PSYNC`, `QUIT`,
  `READONLY`, `READWRITE`, `REPLCONF`, `RESET`, `SELECT`, `SYNC`), the transaction and subscription commands, every
  blocking command, an empty verb, and an argument that cannot be serialized. `XREAD` and `XREADGROUP` are refused
  even without `BLOCK`. A verb the client does not know, such as a module's, is accepted: check yourself that it
  neither blocks nor changes the state of the connection.

- **A one-way batch that fails says whether it may be sent again: `oneway_result::safe_to_send_again` (Huly
  QB-1284).** It is a `bool`, `true` only when no octet of the batch left the client: refused (MONITOR, an open
  `multi()`), the client idle or down, or the batch held and failed while it waited. It is `false` once a link took the
  batch: lost or timed out there, how much of it ran is unknown, and sending it again may run an `INCR` twice. It is
  `false` too when the `ON` was answered otherwise than `+OK`, and on success. Read it, not the text of the error, which
  can be the same in both cases. `IReply` gains `fail_unsent()`, which calls `fail()` unless overridden.

- **A connect awaiter says why it answered `false`: `error()` and `message()` (Huly QB-1308).** `co_await
  redis.connect()` gave a `bool`, and the cause was to be read on the client, which may describe another attempt by
  then. A named awaiter now keeps it, as `qb::io::async::tcp::connect`'s does: `auto connecting = redis.connect(); if
  (!co_await connecting) log(connecting.message());`. `message()` is what the work the client held fails with --
  `connect failed -- the attempt: ...`, `handshake refused: ...`, `disconnected` after a `disconnect()` --, with
  OpenSSL's or the resolver's reason behind it when there is one, or why the call was refused at once. `error()` is the
  transport's own `std::error_code` when the transport is what failed, and empty otherwise: a handshake refused or
  timed out, a refusal of the call itself. Both are empty after `true`.

- **When a one-way batch is refused, held or failed (Huly QB-902).** This is for a batch that holds a command. It is
  refused while a `MONITOR` owns the connection, and after a `multi()` whose `exec()`, `discard()` or `reset()` is not
  submitted yet. It is held while the client connects, as any command is. It fails when the link is lost first, at the
  command timeout, and when the server's next reply is not `+OK`. That last one also drops the link, and the commands
  behind the batch fail. A server that refuses `ON` after it applied `OFF`, as with `-BUSY` during a long script,
  sends nothing: only `set_command_timeout()` ends that wait. It is off by default, and is suspended while a blocking
  command is in flight, so keep those on another connection. A transaction opened with
  `co_await redis.command<qb::redis::status>("MULTI")` is not tracked: send no batch in it.

- **`qb::redis::stats` has two more members, at its end (Huly QB-129, QB-902).** `redirects`
  (`qb_redis_redirects_total`) counts the redirections that the client's `following_redirects()` views decided to
  follow. It includes one that was then not sent, its node being gone or inside a `MULTI`. `oneway`
  (`qb_redis_oneway_total`) counts the commands of the batches the server confirmed. They stand behind the ten members
  of 3.3.0, so an initialisation by position fills what it filled. A structured binding must name them (the last entry
  of Changed).

### Changed

- **Rebuild every file that includes the Redis client (Huly QB-129, QB-902, QB-1284).** An object compiled against the
  headers of 3.3.0 must not be linked with this library: the classes changed size. Each with the qb of its version,
  `qb::redis::tcp::client` is 1928 bytes against 1640, `qb::redis::parser::RespParser` 376 against 96 and
  `qb::redis::stats` 256 against 240 (g++ 14, x86-64).

- **The reply parsers take RESP3 attributes themselves; `reply::parse<T>` is a plain forward for them (Huly
  QB-1086).** A program changes nothing: `reply::parse<T>` still gives the value that the attributes decorate. The
  parsers of the module's own types now read such a value without its help, as those of `qb::json` and `json_value`
  already did. These types are `std::string_view`, `std::string`, `long long`, `double`, `qb::json`, `json_value`,
  `score_member` and its vector, `stream_entry` and its lists, and `std::vector<char>`. `attribute_aware_v<T>` names
  them. Every other `parse(ParseTag<T>{}, ...)` overload, one of the program included, still receives the value
  without its attributes. Two types do read differently, attributes or not: `cluster_node` and
  `std::vector<pipeline_result>` (entries of Fixed).

- **A client that ends its connection keeps no half-closed descriptor (qb-io, Huly QB-1270).** In 3.3.0 a
  `disconnect()` shut the sending side down, and the client kept the descriptor until it was destroyed or connected
  again. The descriptor now leaves the client when its teardown completes. The server still reads the end of the
  stream at once. The thread's loop drops what the server goes on sending, and closes the descriptor at the first of
  these: the server's EOF, a socket error, more than 16 MiB read, or qb-io's close bound (2 s by default). A loop
  keeps 64 such descriptors at most, and closes the oldest to make room. `redis.set_linger(qb::duration::zero())`
  closes at once instead. The change is qb-io's and is described in qb's CHANGELOG.

- **The streaming parser shows the progress of a split reply (Huly QB-1284).** In 3.3.0 `state()` reports only `READY`
  or `FAULT`. When a decode stops for want of bytes, it now reports `PARSING_LENGTH`, `PARSING_SIMPLE`, `PARSING_BULK`
  or `PARSING_AGGREGATE` according to what the next byte continues. When `has_complete_value()` has found a value, it
  reports `COMPLETE` until `parse()` or `parse_all()` takes that value: `is_complete()` is then `true` and
  `is_ready()` is `false`. `feed()` alone decodes nothing. Use `is_parsing()` to detect a partial reply and
  `has_error()` to check for a fault: `is_ready()` no longer says that there is none.

- **`has_complete_value()` answers whether `parse()` can return a value or a protocol error (Huly QB-1284).** In 3.3.0
  it answers `true` for a simple value as soon as a CRLF is there, without reading it, and `false` for an aggregate or
  a bulk that is malformed. It now decodes, and `parse()` uses what it decoded. On malformed input it answers `true`
  until `parse()` has returned that error once, then `false` until `reset()`. Read what `parse()` returns:

  ```cpp
  while (parser.has_complete_value()) {
      auto result = parser.parse();
      if (!result) {
          parser.reset(); // drops the bytes still buffered
          break;
      }
  }
  ```

  `parse()` returns that error each time it is asked, until `reset()`. The probe never sets `FAULT`: only
  `parse_all()` does, as in 3.3.0, and `parse()` then answers `PROTOCOL_ERROR`.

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

- **Split replies take amortized linear decoding work (Huly QB-1284).** 3.3.0 decodes a reply again from its start at
  each read. The parser now keeps what the reads before gave: the children that are complete, the length of a bulk, and
  the place where the search for the end of a line stopped. When each read is drained, the work for a reply is linear in
  its size, however it is cut. A probe and the drain after it search and convert once. One call can still copy a line or
  a bulk, move a whole vector as it grows, or destroy a partial tree on an error. The input cap does not bound the
  combined size of the values, the result vectors and the parser's frames.

- **Aggregate storage grows as children arrive (Huly QB-1284).** In 3.3.0 the header of an aggregate reserves the
  declared count, 4,096 slots at most. A header alone now reserves none. When the read that brings the header also
  brings a complete element or pair, the first one reserves that count, with the same cap. When a later read continues
  the aggregate and its vector is full, the vector asks for more slots: as many as it has, or, if that is more, one
  plus what the bytes left can hold (3 bytes for an element, 6 for a pair), 4,096 at most. It never asks for more than
  the declared count. The library decides the actual capacity.

- **`ParseError(code)` is `noexcept` (Huly QB-1284).** A constructor of its own takes the code alone and leaves the
  message empty. `ParseError(code, message)` copies the message, as in 3.3.0.

- **Moving a parser transfers the pending reply and any fault (Huly QB-1284).** Both moves are `noexcept`,
  as in 3.3.0. The source keeps its configuration and becomes empty and `READY`. In 3.3.0 a faulted
  source remains faulted. Self-move preserves the state.

- **A batch releases bytes only when its result is ready (Huly QB-1284).** If allocation throws during
  `parse_all()`, every byte of the call remains available for retry. A successful return consumes only
  the complete replies in the result. Single-value `parse()` consumes no bytes on an incomplete or
  invalid reply.

- **Upgrade note: a call that takes a callback owns it, or does not compile (Huly QB-1284, QB-1362).** In 3.3.0
  `auto callback = [](auto &&) {}; redis.get(callback, "k");` kept a reference to the caller's object, which had to
  outlive the reply. The function that sends the command has usually returned by then. The call now owns the callback
  until it has been called (`qb/utility/owned_callable.h`). A temporary, or `std::move(callback)`, is moved in, or
  copied if its type has no move. A name is copied. `std::ref(callback)` shares your object, which must then outlive the
  reply. The next three entries say which names no longer compile, what changes without a word from the compiler, and
  which calls have always copied. `readme/commands_overview.md` has the rules.

- **A callback given by name whose copy may not be the same callback no longer compiles (Huly QB-1362).** The message
  says what to write. Write `std::ref(callback)`, which keeps the state in your object, or `std::move(callback)`, which
  hands it over, for a `mutable` lambda with a capture, a `std::function`, a class that does not copy, or another class
  with a state and a call operator that is not const. Write `std::ref(callback)` for a polymorphic class that is not
  `final`, a CRTP base, or a class that shares itself (`std::enable_shared_from_this`). This holds for each command of a
  client, a consumer, a pipeline, a handshake or a view. A command that `retrying()` may send again copied such a name in
  3.3.0: it refuses it too. So do `send_oneway()` and `following_redirects()`, new in this version.

- **A callback given by name is the copy made by the call, not your object (Huly QB-1284).** This change says nothing at
  compile time. What the program changes in its own object after the call is not seen by the reply. A state the compiler
  cannot see is copied too: a class with a `mutable` member, or an object that holds a `std::function`.
  `std::ref(callback)` shares the object, as 3.3.0 did: it must then outlive the reply.

- **Some calls copy a callback given by name whatever its class, as in 3.3.0 (Huly QB-1284).** They are `connect()`,
  `multi()`, `exec()`, `discard()`, `config_get()`, the scans that ask for every page by themselves, and `hvals()` with
  several keys. A name of a base class is copied as that base. To share the object there, give `std::ref(callback)`, and
  keep the object alive until it has been called.

- **The connect timeout bounds one attempt whole, from its beginning to ready (Huly QB-1308).**
  `RetryPolicy::connect_timeout`, and the timeout of `connect()`, was given whole to the transport, then whole again
  to the handshake, with an unbounded wait between them while the previous link's teardown was owed: an attempt
  bounded by 2 s could take more than 4. One clock now runs an attempt, from the moment it is accepted -- the
  transport, that wait, the handshake --, and each later attempt of a run starts its own after the back-off. A
  handler that ends its link, connects and runs the loop past that deadline is told `false`, what was held failing
  with `connect failed -- the attempt: connect timed out: ...`; it waited without bound. `setup_connection()` has
  its 3 s the same way. Zero or less still means the 3 s of `connect()`.

- **`connect()` on a client that is already ready answers `true`, and one given another address is refused (Huly
  QB-1284, QB-1308).** A ready client answered `false` to every connect form: `if (!co_await redis.connect())
  redis.disconnect();` dropped a healthy session. `connect()`, `connect(timeout)`, `connect(callback)` and
  `connect_with_retry()` now answer `true` there and start nothing. A form given an address answers `true` only when
  it is the one the session was made for -- its host and port, or its Unix socket --, else `false`, logged, the session
  left as it is. Each await of a named connect answers of the client as it is then, and dials the address it was given.
  That address becomes the client's when the attempt begins; `connect(uri)` moved `uri()` at the call. One made while
  an attempt is in progress is refused until the client is ready. The awaitable forms are `[[nodiscard]]`.

- **A reply that is a temporary gives what it holds by value (Huly QB-1308).** `auto const &why = (co_await
  redis.get(k)).error();` and `for (auto const &m : (co_await redis.smembers(k)).result())` kept a reference into a
  reply destroyed with the statement. `error()`, `result()`, `value()` and `raw()` return a reference only of a reply
  that has a name; of a temporary one they return the object itself, moved out, and `attributes()` returns a
  `std::optional<parser::Map>` in place of a pointer. A const temporary's result and error are copied; its `raw()` and
  `attributes()` do not compile. A program written for 3.3.0 can see three things: `auto v = (co_await
  redis.get(k)).result();` moves where it copied; a non-const reference bound to such a call -- `std::string &e =
  f().error();`, a `T &` parameter -- no longer compiles: name the reply first; and the type of a pointer to these
  members has changed.

- **The setter of a hook may throw, `enable_auto_reconnect()` may not (Huly QB-1308).** `on_connected()`,
  `on_disconnected()`, `on_down()`, `set_handshake()` and `on_command_complete()` now ask for memory to keep the hook,
  and so do a consumer's `on_message()`, `on_error()`, `on_gap()` and `on_message_dropped()`. When that is refused, they
  throw `std::bad_alloc` and the hook set before stays. A program that calls one of them from a `noexcept` function must
  catch there. `enable_auto_reconnect()` is `noexcept`, as in 3.3.0, and asks for no memory. The policy that it replaces,
  or that `disable_auto_reconnect()` removes, ends with the call, or once the read is over when a callback of that read
  made the call. Its `on_retry` may own the last reference to the client.

- **What no longer compiles from 3.3.0 (Huly QB-129, QB-902, QB-1284, QB-1292).** `co_await` and the calls of a
  command are written as before. These do not compile any more:
  - `&A::await_suspend`, `A` being the type of an awaitable command or `connect()`: it is a template now, and the
    command's returns `bool`. Call it with the handle, as `co_await` does;
  - `await_resume()` on a `const` awaitable of `connect()`: it is no longer `const`;
  - a structured binding of `qb::redis::stats` with the ten names of 3.3.0: name `redirects` and `oneway` after them;
  - a callback given by name whose copy may not be the same callback (an entry above);
  - a non-const reference to what a temporary reply holds, or a pointer to its `attributes()`: name the reply first.

### Removed

- **`src/qbm/redis/parser/README.md` (Huly QB-1284).** It described a `RedisProtocolParser`, a `StreamingParser` and a
  `<qb/redis/parser.h>` header that the module never had. The parser's reference is `llm/qbm-redis.llm.api.md`
  (Protocol & parser) and `readme/error_handling.md`.

### Fixed

- **`<qbm/redis/redis.h>` compiles after `<sys/param.h>` (Huly QB-1404).** That header defines a macro `setbit(a, i)`,
  the name of a command: in 3.3.0 a program that included it first did not compile. The macro is set aside in the
  module's header and put back at its end. Such a program calls `(client.setbit)(key, offset, value)`.

- **A coroutine type of the program may be destroyed at any moment of a command or of a `connect()`, its wake queued too
  (Huly QB-1292).** The module wakes the coroutine that waits by queuing it, and the loop resumes it later. A
  `qb::io::async::task` destroyed in between leaves the queue. A coroutine of another type stayed there, in 3.3.0 too,
  and the loop resumed freed memory. The wait now takes back the wake it queued, and only that one: a coroutine that
  goes on and queues itself keeps its own.

- **Wire lengths and counts are checked before conversion to the host size (Huly QB-1284).** For a
  nonnegative declaration the parser checks the configured limit, the space left in the reply for
  a bulk including its CRLF, and representability in `std::size_t`, all in `int64_t`. Only then does
  it convert. On a 32-bit size type, `*4294967296\r\n` and `$4294967296\r\n\r\n` now return
  `BUFFER_OVERFLOW` where 3.3.0 can accept empty values.

- **A run that spends its policy, and a connect() that fails, say how the attempt ended (Huly QB-1283).** In 3.3.0 the
  work of a spent run, a `connect_with_retry()` or an armed reconnection, failed with
  `"reconnection attempts exhausted"` alone. It now fails with
  `"reconnection attempts exhausted -- the last attempt: <how it ended>"`. The work of a `connect()` or a
  `setup_connection()` that failed read `"disconnected"`. It now reads
  `"connect failed -- the attempt: <how it ended>"`. A program that compares the text of `reply.error()` changes: test
  `error.starts_with("reconnection attempts exhausted")` for the first, which also takes the bare words of a policy of
  zero attempts, and `error.starts_with("connect failed -- the attempt: ")` for the second. Two texts stay:
  `"disconnected"` for the loss of a ready session, and `"handshake refused: ..."`. `down_reason()` does not change:
  `retries_exhausted` for the run, `peer` or `protocol` for the connect.

- **How an attempt ended reads, most often, as one of these texts (Huly QB-1283).**
  `"connection / TLS handshake failed"`: there was no link. `"disconnected"`: the link was lost during the handshake.
  `"protocol error in the server's answer"`: the parser refused what the server sent, its size included.
  `"LOADING ..."`, `"BUSY ..."`, `"TRYAGAIN ..."` or `"MASTERDOWN ..."`: a refusal of the server that may pass.
  `"handshake timed out"`: the handshake took longer than the attempt's timeout. A transport that took longer reads as
  the first text. `"command timed out"`: a command of the handshake met `set_command_timeout()`.
  `"no memory for the deadline of the handshake"`: memory was refused. The list is not closed: an attempt that an
  exception ended reads as its `what()`. A handshake that the server or the hook refuses, a hook that throws included,
  still fails its work with `"handshake refused: ..."`.

- **A link is no longer installed over the one a handler has just ended (Huly QB-1278).** A reply handler may call
  `disconnect()` and begin the next connection, with `setup_connection()` or with `connect()` and a run of the loop. In
  3.3.0 the new link was installed before the teardown of the old one, which then never ran: the command in flight was
  never failed, and `on_disconnected` never fired. A failure callback of a link that the server closed, when it
  connected again and ran the loop, installed the new link inside that teardown. No link is installed now while the last
  link's teardown is owed or running. The attempt waits for its end, within its one deadline (see Changed),
  and then looks again at who owns the client. See `readme/connection.md`.

- **`setup_connection()` called from a handler that has ended its link keeps the socket (Huly QB-1278).** The call
  returns `true`, the client reads `connecting`, and the link is installed from the loop once the teardown is over. A
  `disconnect()` made meanwhile cancels that, and the loop closes the socket when it ends the attempt. Otherwise the
  link is installed before the call returns, as in 3.3.0, and the client reads `handshaking`, unless the socket is no
  link (an entry below). A client that is connected or connecting still returns `false`, and leaves the socket to the
  caller.

- **`await()` called from a handler that has ended its link ends that link itself, then serves the next one (Huly
  QB-1278).** This holds in a reply handler, in a failure callback and in the hook of a lost link. What was in flight
  fails and `on_disconnected` fires, each once. Then the next link comes up and is served until the wait is over:
  `redis.disconnect(); redis.connect([](bool) {}); redis.get(f, k); redis.await();` returns once `f`, a callback, has
  the answer of the new link for the key `k`, or its failure. A `connect()` without a callback starts only when it is
  awaited. In 3.3.0 the new link was lost when the handler returned. The replies that the same read had brought for
  the ended link are dropped. In a coroutine, `co_await` the `connect()` and the commands instead: `await()` cannot
  bring a link up from there.

- **A handler that runs the loop itself sees the next link only after it has returned (Huly QB-1278).** This is for
  `async::run()` and `run_sync()` in a handler that has ended its link. The timeout given to `connect()` does not
  bound that wait, which may not end. Return from the handler instead, or submit a command for the next link and call
  `redis.await()`: it waits for commands, not for a `connect()` alone.

- **What is told of a lost link is told once its transport has ended (Huly QB-1278).** This is for the failures of the
  work in flight and for `on_disconnected`. 3.3.0 told them just before.

- **A consumer's callback that ends its link is no longer handed the rest of that link's read (Huly QB-1278).** One read
  can bring several pushes. In 3.3.0, when the callback of the first called `disconnect()`, a `cb_consumer` or a
  `co_consumer` went on with the others, even when that callback had begun a new connection. They are dropped now, as a
  client drops the replies of a link it has ended. When an unreadable reply fails a command and that command's callback
  disconnects, `on_error` is not called.

- **A `disconnect()` made around a gap marker ends the delivery there (Huly QB-1278).** With a `cb_consumer`, neither
  the marker nor the message behind it is delivered after `on_gap` disconnects, and the message is not after the
  callback given the marker disconnects. A `co_consumer` queues its marker before it calls `on_gap`: `receive()` still
  returns the marker, and the message behind it is neither queued nor told as dropped.

- **`setup_connection()` given a socket that is no link is a failed attempt, no longer a client that waits for ever
  (Huly QB-1284).** This is a socket that is closed, was never connected, was refused, or that its peer has left. In
  3.3.0 the client could read `ready` over it, and what was asked of it was never answered. The call still returns
  `true`: the client has taken the socket, and looks at it then. When it is no link, the client goes `down` from the
  loop with `down_reason::peer`, and each command fails once with `"connect failed -- the attempt: "` and how it
  ended, which depends on what the system reports. On Windows a socket never connected is not told apart from one
  whose connect is in progress: set `set_command_timeout()` on the client to bound what is asked of it. A consumer has
  no such timeout.

- **A `disconnect()` made by a callback of a lost link starts no run, whatever policy that callback arms (Huly
  QB-1278).** With no policy armed at the loss, the client is already `down` when the failure callback or
  `on_disconnected` runs. In 3.3.0 a `disconnect()` made there only forgot that a link had been lost, and a policy that
  the same callback armed then started a run. `disconnect()` on a client that is `down` now keeps it down until the next
  `connect()`. `down_reason()` stays the one of the loss.

- **A client may be destroyed by what it tells (Huly QB-1284).** These may destroy the client that runs them, inside
  `disconnect()` too: the callback of a command that ends without a reply, `on_disconnected`, `on_down`,
  `on_connected`, `on_retry` (of a run, or of a `retrying()` command that ended without a reply) and the callback of a
  `connect(callback)`. In 3.3.0 several of these paths read the client again after them. What it had left to tell is
  discarded with it. The callback of a reply still may not, nor may a consumer's `on_message` or `on_gap`, nor any
  callback that runs inside one of these. Hand the client to the loop there, `client` being a `std::shared_ptr`:
  `qb::io::async::defer([last = std::move(client)] {})`. Then return without running the loop, `await()` included: it
  would destroy the client under the handler.

- **A callback may own the last reference to its client and end inside the call it is given to (Huly QB-1284).** A
  call moves its callback to where it is kept, and the one it was moved from may end there. A setter ends the callable
  it replaces. In 3.3.0, when that end destroyed the client, the call went on with it. A call now stops there, and
  drops the callback uncalled. This holds for the commands, the subscriptions, `connect()`, `retrying()`,
  `following_redirects()`, a handshake's handle, the setters of a hook, a sink or a policy, and
  `connect_with_retry()`, whose callback is the policy's `on_retry`. A command or a setter still returns a reference
  to the client: do not chain another call on it when the callback may have destroyed the client. A hook that takes
  itself off its client while it runs keeps what it holds until it returns.

- **A callback may own the last reference to its client and end after its reply (Huly QB-1284).** With
  `client->get([keep = client](auto &&) {}, key)` a client lives as long as its last command. In 3.3.0 the callback
  ended inside the client's own read, and the client with it. A callback that was told a reply, and a hook, a sink or
  a policy that a handler of the client replaces, now end once that read is over: in the same pass of the loop, after
  its other handlers and before what `qb::io::async::defer()` queued. An `await()` made outside a handler returns
  after that. One made inside a handler may return before, with the callback still there. The callbacks of a `MONITOR`
  that goes on stay with it. A callback whose type is trivially destructible, and an awaited command, end as before.

- **A command refused its memory is not sent, and the replies keep their commands (Huly QB-1284).** In 3.3.0, when
  memory was refused for the place of its reply, a command's call threw `std::bad_alloc` and the command left all the
  same. Its reply went to the command behind it, and so on. A command whose call throws for want of memory now leaves
  nothing, and its callback is never called. This holds for a command, awaited or not, sent or held until the client
  is ready, for a subscription and for a `monitor()`, as for the new one-way batch. A call that submits several
  commands, such as `hvals()` with several keys, leaves those it had submitted before.

- **A `multi()`, an `exec()`, a `discard()` or a `reset()` that never left leaves the transaction as it was (Huly
  QB-1284).** Such a call is refused before it returns, by an exception or through its callback: its memory was
  refused, or a `MONITOR` owns the connection, which `reset()` ends instead. In 3.3.0 `is_in_multi()` then read
  `false` after an `exec()` or a `discard()`, for a transaction the server still had open. All four now leave it as it
  was, and the callback told within the call reads it so. It may close the transaction, open another or destroy the
  client. `is_in_multi()` also changes sooner in two cases. It reads `false` once `discard()` is submitted, where
  3.3.0 waited for the answer. When a link is lost, it reads `false` in the failure callbacks, where 3.3.0 cleared it
  after them.

- **An awaited command whose argument there is no memory to copy throws (Huly QB-1284).** An awaitable command copies
  its arguments when it is made, and keeps them until it is awaited. Built by MSVC as C++20, a copy refused its memory
  ended the program, in 3.3.0 too. The call now throws `std::bad_alloc` and nothing is sent, as with every other
  compiler.

- **A `cluster_node` is read whole or refused (Huly QB-1284).** This is for a program that reads a line of
  `CLUSTER NODES` as a `qb::redis::cluster_node`. In 3.3.0, when memory was refused meanwhile, the result was a
  `ProtoError`, or a node with fewer slots than it serves. `reply::parse<qb::redis::cluster_node>(value)` now throws
  the `std::bad_alloc`, and a command of that type gives a failed reply. The ping, pong and epoch fields must be whole
  decimal numbers: `12x` or `+12` is a `ProtoError`. `cluster_nodes()` gives JSON and does not change.

- **A reply there is no memory for ends the connection, not the program (Huly QB-1284).** In 3.3.0 memory refused as
  an arrived reply was read ended in `std::terminate`. The link now ends as on a frame that is not valid, and each
  command in flight fails with `"disconnected"`. When the reply was read, and its conversion to the type the command
  asks for is refused its memory, only that command fails. An `await()` made in a callback of a link that ended
  returns when a read of the next link is refused its memory. When memory is short, the text of a failure may be the
  exception's `what()` instead of the one expected: test `ok()`, not the text.

- **A command timeout there is no memory for does not leave commands without a deadline (Huly QB-1284).** In 3.3.0 the
  commands in flight, and those sent after them, then waited for ever on a silent server. What ends now depends on
  when the memory is refused:
  - when a command is submitted: its call throws `std::bad_alloc`, and the command is not sent;
  - later, with commands in flight: the link ends, and each command fails with `"disconnected"`;
  - later, with commands held until the client is ready: each fails with
    `"no memory for the deadline of the commands held"`;
  - in a handshake: its attempt ends, with `"no memory for the deadline of the handshake"`.

- **A connect refused its memory is told (Huly QB-1284).** In 3.3.0 memory refused in a connect, a handshake or a
  reconnection left the client `connecting` for good: no answer, no `on_down`, and the work it held never told. Now:
  - refused in an attempt, it is an attempt that failed: a run makes its next one, and a client with none left is
    `down`;
  - refused between two attempts, it ends the run, and `down_reason()` is `retries_exhausted`;
  - thrown by the handshake hook, it is a handshake refused, which ends the run too;
  - thrown by the call of `connect()` or `setup_connection()`, it leaves the client in the state it had, and no link.
    A URI given to that call may have replaced the one before: give the URI again.

- **A retry or a redirection there is no memory for ends with the failure it has (Huly QB-1284).** This is for a command
  of a `retrying()` or a `following_redirects()` view whose next try cannot be made. In 3.3.0 such a command of
  `retrying()` was never told.

- **A consumer's message there is no memory to keep is counted as dropped (Huly QB-1284).** In 3.3.0 it was lost with
  at most a warning in the log. `stats().messages_dropped` (`qb_redis_messages_dropped_total`) now counts two things:
  the messages dropped by a full queue, and those refused their memory. Both are in the gap that `on_gap` tells. A
  message whose handler throws is not counted, for it was delivered. A program that raises an alert on this counter
  can no longer read it as a queue too small.

- **What a view or a handshake's handle starts may outlive it (Huly QB-1284).**
  `redis.retrying().scan(callback, "user:*")` asked for its second page through the view, a temporary that had ended
  with the statement, in 3.3.0 too. The four scans that ask for every page by themselves, `scan`, `hscan`, `sscan` and
  `zscan`, now keep the view or the handle they were started from. A `multi()`, an `exec()` or a `discard()` that a
  handshake's hook does not wait for may be answered after its handle has ended: in 3.3.0 that answer used the handle.

- **`await()` relays a `break_parent()` asked while it spins (Huly QB-1246).** `await()`, the client's and the
  consumer's, runs the loop until the replies are in. In 3.3.0, when a handler of the main loop (`async::run()`) called
  it and another handler asked for a `break_parent()` meanwhile, that break was lost and the main loop went on. The main
  loop now ends when the handler that called `await()` returns. This requires qb 3.4 (`listener::relay_break()`).

- **The retrying view: `await()` waits for a retry in its backoff, and a command behind an unanswered `multi()` is
  never retried (Huly QB-129).** In 3.3.0 `await()` returned while a retry waited for its backoff, and
  `pending_reply_count()` read 0. Both count it now. In 3.3.0 a read sent behind a `multi()` not yet answered could be
  issued again after a failure, inside that transaction or after it. It is no longer retried, and its first failure is
  its outcome. "Inside `MULTI`" is now read from what was submitted, not from the server's answer.

- **A retry is not issued while a `multi()` is open or not yet answered (Huly QB-129).** It would be queued inside
  that transaction, and `QUEUED` would come back as its value. The client looks when the backoff ends: a `multi()`
  submitted meanwhile makes the last failure the outcome of the command. When the `exec()`, `discard()` or `reset()`
  of that transaction was submitted meanwhile too, the retry goes. In 3.3.0 it always went.

- **`reset()` clears `is_in_multi()` (Huly QB-129).** This holds for the client's own `reset()` and for one made through
  a `retrying()` or a `following_redirects()` view, since the server discards an open transaction on `RESET`. In 3.3.0
  `is_in_multi()` stayed `true` after it. The answer to a `multi()` sets it only when no `exec()`, `discard()` or
  `reset()` was submitted after that `multi()`.

- **`stats().retries` counts the commands issued again (Huly QB-129).** 3.3.0 counted the retries scheduled. The
  counter (`qb_redis_retries_total`) now moves once the command was submitted again, although the client may then hold
  it or refuse it. A retry that a `multi()` stops is not counted. `on_retry` is called for each retry planned, before
  its wait, so it may be called more often than the counter moves.

- **A completion delivered after the thread's loop is destroyed is dropped (Huly QB-1246).** This is for a client with
  static storage, whose destructor runs after the loop. In 3.3.0 its completions reached the destroyed listener. While
  the loop lives, a completion is queued on the thread's current scheduler. A client with static storage that never
  connected is also released without reading the destroyed listener. This requires qb of the same version.

- **An awaited variadic command takes a string literal, and keeps its text (Huly QB-1284).**
  `co_await redis.xdel("s", "1-0")`, and the same for `xack`, `cluster_addslots` and `cluster_delslots`, did not
  compile in 3.3.0. The 28 variadic commands now take a literal, a `const char *`, a `std::string`, a
  `std::string_view` or a number in both forms. In 3.3.0 an awaitable awaited later sent what the `std::string_view`
  or the `const char *` it was given pointed at by then. The 28 commands and `command<Ret>(name, args...)` now copy
  that text, inside a pair, a tuple, an optional or a container too. A reference given on purpose, by `std::ref(text)`
  or `std::tie(text)`, is still one: keep `text` alive until the command is awaited. The callback form reads its
  arguments inside the call, and needs none of them after it.

- **`exec<qb::redis::pipeline_result>()` reads a committed transaction of mixed replies as committed (Huly QB-1284).**
  In 3.3.0 a transaction with one `SET` or `INCR` in it read `ok() == false` although it was committed, and a program
  that retried on that ran it twice. Its reply `r` now tells four outcomes:
  - `r.ok()`: committed. A command of it may have failed: read `error_count` or `all_succeeded` of each summary, one
    for each command. The values are in `r.raw()`;
  - `r.raw() && r.raw()->is_null()`: a watched key changed and nothing ran. It may be sent again;
  - `r.raw() && r.raw()->is_error()`: the server refused it, as with `EXECABORT`, and `r.error()` says why;
  - any other: the reply was lost, or did not decode. The transaction may be committed: read the data before you send
    it again.

  `exec<Result>()` with another type is unchanged: when one reply is not a `Result`, it is not `ok()` although the
  server committed.

- **`AsyncResult<T>` is one type in C++20 and in C++23 (Huly QB-1284).** In 3.3.0 it held a `qb::expected`, which can
  be `std::expected` in C++23 and is qb's own type in C++20, so files compiled in the two modes could not hand one
  over. It now has its own storage: rebuild together every file that uses it. `value()` and `->` of a failure throw
  `std::logic_error` in both modes: catch it in place of `std::bad_expected_access<std::string>`. `error()` of a
  success throws, `std::bad_variant_access` unless `T` is `void`: ask `has_error()` first. A `std::string` given to
  the constructor is a failure, also for `T = qb::unexpected<std::string>`, where C++20 took it as the value. For
  `T = std::string` it stays the value. `qb::redis::AsyncResult<T>::from_error("failed")` makes a failure for any `T`.

- **An awaited command that throws as it starts unwinds its coroutine rightly under MSVC (Huly QB-1284).** With `cl`
  19.51 and optimisation, in 3.3.0 too, the exception could destroy objects declared after the `co_await`, which
  nothing had constructed. It now reaches the coroutine that awaits the command, and nothing else is destroyed. The
  wait of a connection for its transport is corrected in the same way: an exception there is an attempt that failed. A
  program changes nothing.

- **An operation made on a view and awaited in a later statement goes through its own copy of the view (Huly QB-1308).**
  `auto get = redis.following_redirects(nodes).get("k");` then `co_await get;` wrote through the view, which had ended
  with the first statement: the command read an object that was gone. The awaitable form of every command group, and
  `command<T>(name, ...)`, now keeps a copy of what it is made on when that stands for a client -- a redirect-following
  view, with its resolver and its bound; a retrying view, the same in 3.3.0; a handshake's handle, whose awaitable
  awaited once the hook is over fails with `handshake over` -- and writes through that copy. The client, and the pool
  or the clients of one's own resolver, must still live when it is awaited. On the client itself an awaitable keeps
  the client's address, as before.

- **A `co_consumer` stream that ends on dropped messages says so before it ends (Huly QB-1308).** A full queue drops
  messages and tells them by a gap marker, queued when there is room and a message follows. A consumer that went
  down first -- `disconnect()`, a lost link -- never queued it: `receive()` gave what was queued, then `std::nullopt`,
  and a reader that counts its losses from the markers saw a clean end; in 3.3.0 too. `receive()` now gives that
  marker once, after what was queued and before the first `std::nullopt`: `gap.reason` overflow and `gap.lost`, or
  `reconnect` for a reconnection the queue had no room to tell; `on_gap` is told and `stats().gaps` counts it then.
  It needs no place in the queue. A stream that dropped nothing ends as before, and the loss it ended on is still
  told at the next connection's ready.

### Documentation

- **The entries `xread` reads are an object under RESP3, an array under RESP2 (Huly QB-1385).** The example of the
  stream page tested `result().is_array()`: a program written from it on a RESP3 connection skipped every entry it
  read. The reply is `[{"stream": [{"id": ["f", "v"]}]}]` under RESP2, `{"stream": [{"id": ["f", "v"]}]}` under RESP3,
  and `null` when there is nothing to read. Test `is_null()`, then read the shape of the protocol the connection
  speaks. The same holds for `xreadgroup`. See `readme/stream_commands.md`.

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
