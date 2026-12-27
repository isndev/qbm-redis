/**
 * @file qbm/redis/redis.h
 * @brief Native Redis client, RESP protocol, connector, and Pub/Sub consumers
 *
 * This header assembles the public Redis client surface of the qbm-redis module on
 * top of the qb-io asynchronous runtime. It provides:
 *
 * - A native C++20/23 RESP2/RESP3 protocol codec (`qb::protocol::redis`) that feeds
 *   the streaming parser from `parser.h` and dispatches fully-parsed replies.
 * - A reusable CRTP TCP `connector` with connection lifecycle, optional TLS peer
 *   verification, coroutine-awaitable `connect()`, and exponential-backoff
 *   auto-reconnect (`RetryPolicy`).
 * - The full-featured `Redis` client, which inherits every `*_commands` mixin and
 *   exposes both callback and coroutine command APIs, pipelining, and an optional
 *   connection-health command deadline.
 * - Pub/Sub consumers: a callback consumer (`RedisCallbackConsumer`) and a
 *   coroutine `receive()` consumer (`RedisCoroConsumer`).
 *
 * All public types here are class templates parameterized on the qb-io transport
 * (e.g. `qb::io::transport::tcp` / `stcp`); the `qb::redis::tcp` aggregate provides
 * ready-made aliases.
 *
 * @warning The `Redis` client is not thread-safe; drive it from a single qb-io event
 *          loop / strand.
 *
 * @author qb - C++ Actor Framework
 * @copyright Copyright (c) 2011-2026 qb - isndev (cpp.actor)
 * Licensed under the Apache License, Version 2.0 (http://www.apache.org/licenses/LICENSE-2.0)
 * @ingroup Redis
 */
#ifndef QBM_REDIS_H
#define QBM_REDIS_H

#include <algorithm>
#include <array>
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <deque>
#include <exception>
#include <memory>
#include <optional>
#include <functional>
#include <random>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include <qb/io/async.h>
#include <qb/io/async/tcp/connector.h>
#include <qb/io/reconnect.h>
#ifdef QB_HAS_SSL
#include <qb/io/tcp/ssl/context.h> // qb::io::ssl::Context for make_connect_socket_() (rediss:// custom-CA / client-cert)
#endif
#include <qb/system/container/unordered_set.h>

// Native Redis Protocol Parser (C++20/23)
#include "chained_queue.h"
#include "parser.h"
#include "reply.h"
#include "stats.h"

// Command traits
#include "commands/acl_commands.h"
#include "commands/bitmap_commands.h"
#include "commands/cluster_commands.h"
#include "commands/connection_commands.h"
#include "commands/function_commands.h"
#include "commands/geo_commands.h"
#include "commands/hash_commands.h"
#include "commands/hyperloglog_commands.h"
#include "commands/key_commands.h"
#include "commands/list_commands.h"
#include "commands/module_commands.h"
#include "commands/publish_commands.h"
#include "commands/scripting_commands.h"
#include "commands/server_commands.h"
#include "commands/set_commands.h"
#include "commands/sorted_set_commands.h"
#include "commands/stream_commands.h"
#include "commands/string_commands.h"
#include "commands/subscription_commands.h"
#include "commands/transaction_commands.h"

namespace qb::protocol {

/**
 * @class redis
 * @brief Native C++20/23 Redis protocol implementation
 *
 * Uses the world-class native Redis Protocol Parser with full RESP2/RESP3 support.
 * Zero-copy parsing where possible, streaming-capable for async I/O.
 * @tparam IO_ The underlying I/O connector type (CRTP)
 */
template <typename IO_>
class redis final : public qb::io::async::AProtocol<IO_> {
    constexpr IO_ &
    derived() {
        return static_cast<IO_ &>(*this);
    }

public:
    /**
     * @struct message
     * @brief Container for Redis reply data with ownership transfer
     *
     * Uses unique_ptr for clear ownership semantics. The handler takes ownership
     * of the reply via move semantics.
     */
    struct message {
        std::unique_ptr<qb::redis::parser::Value> reply;
    };

private:
    qb::redis::parser::RespParser _parser;
    /// Fully-parsed values waiting to be dispatched in onMessage().
    std::deque<qb::redis::parser::Value> _pending_messages;
    /// How many bytes from the current _io.in() window have already been
    /// fed to _parser.  Prevents double-feeding across successive
    /// getMessageSize() calls that arrive before onMessage() is invoked.
    size_t _fed_bytes{0};

    /// Something of the replies could not be kept: the ones behind it would answer other commands. The link ends, and what
    /// waits on it is told.
    std::size_t
    lose_link_() noexcept {
        this->not_ok();
        reset();
        return 0;
    }

public:
    redis() = delete;

    explicit redis(IO_ &io)
        : qb::io::async::AProtocol<IO_>(io)
        , _parser(qb::redis::parser::ParserConfig{
              .protocol_version  = qb::redis::parser::ProtocolVersion::RESP3,
              .max_nesting_depth = 64,
              .max_bulk_size     = 512 * 1024 * 1024,
              .max_array_size    = 1'000'000
          }) {}

    ~redis() = default;

    std::size_t
    getMessageSize() noexcept final {
        const size_t current_size = this->_io.in().size();

        // Feed only the bytes that arrived since our last call so we never
        // double-feed the same bytes into the parser's internal buffer.
        if (current_size > _fed_bytes) {
            const auto new_data =
                std::span<const char>(this->_io.in().begin() + static_cast<std::ptrdiff_t>(_fed_bytes), current_size - _fed_bytes);

            try {
                if (qb__unlikely(!_parser.feed(new_data)))
                    return lose_link_();

                _fed_bytes = current_size;

                // parse_all() continues the reply an earlier read left incomplete:
                // what it decoded is kept and only the bytes that follow are
                // decoded; the buffered bytes stay where they are.
                auto parsed = _parser.parse_all();
                for (auto &v : parsed)
                    _pending_messages.push_back(std::move(v));
            } catch (...) { // std::bad_alloc (Huly QB-1284)
                QB_LOG_CRIT("[qbm][redis] no memory for the replies read; dropping connection");
                return lose_link_();
            }

            // A fatal protocol error faults the parser: tear the connection down
            // instead of looping forever on a corrupt byte the parser cannot
            // advance past.
            if (qb__unlikely(_parser.has_error())) {
                this->not_ok();
                _pending_messages.clear();
                _fed_bytes = 0;
                return 0;
            }
        }

        // Return the number of bytes currently in _io.in() so the framework
        // knows how much to flush after onMessage().  We return non-zero only
        // when at least one complete value has been parsed and is waiting.
        return _pending_messages.empty() ? 0 : current_size;
    }

    void
    onMessage(std::size_t) noexcept final {
        if (!this->ok())
            return;

        // The framework is about to flush current_size bytes from _io.in().
        // Reset the offset so the next getMessageSize() feeds from 0.
        _fed_bytes = 0;

        // Dispatch every pending parsed reply to the owning IO handler.
        while (!_pending_messages.empty()) {
            std::unique_ptr<qb::redis::parser::Value> reply_ptr;
            try {
                reply_ptr = std::make_unique<qb::redis::parser::Value>(std::move(_pending_messages.front()));
            } catch (...) { // std::bad_alloc (Huly QB-1284)
                QB_LOG_CRIT("[qbm][redis] no memory for a reply read; dropping connection");
                lose_link_();
                return;
            }
            _pending_messages.pop_front();
            // noexcept boundary: an exception escaping here would std::terminate. The
            // per-handler dispatch already catches std::exception gracefully; this is a
            // backstop for anything it misses (e.g. a user callback that throws a
            // non-std type) so one bad reply cannot crash the process, and the remaining
            // pending replies still dispatch.
            try {
                this->_io.on(message{std::move(reply_ptr)});
            } catch (...) {
                QB_LOG_WARN("[qbm][redis] message handler threw a non-std exception; reply dropped");
            }
        }

        // No compact(): the parser's buffer brings storage grown for a large reply back down by itself, in steps, at
        // later appends that find it empty (InputBuffer's class text); a connection that reads nothing more keeps it.
    }

    void
    reset() noexcept final {
        _parser.reset();
        _pending_messages.clear();
        _fed_bytes = 0;
    }
};

} // namespace qb::protocol

namespace qb::redis {

// ============================================================================
// Retry Policy
// ============================================================================

/**
 * @brief The reconnection backoff: qb-io's shared `qb::io::reconnect_policy` (`qb/io/reconnect.h`).
 *
 * Used by connect_with_retry() and enable_auto_reconnect(). The same type as `qb::http::RetryPolicy`:
 * exponential backoff from `initial_delay` by `multiplier` up to `max_delay`, jittered by a quarter
 * either way, `max_attempts` per run (-1 = unlimited), `on_retry(attempt, next_delay)` before each
 * wait. Its `connect_timeout` bounds each attempt WHOLE, from its beginning to `ready` -- the transport,
 * the wait for the previous link's end and the handshake under one clock, never started again for a
 * step; zero or less (the default) means the 3 s a plain `connect()` takes.
 */
using RetryPolicy = qb::io::reconnect_policy;

/**
 * @brief What a retrying view retries, and how (`redis.retrying(...)`, Huly QB-133).
 * @details A command sent through the view is retried only when it is safe and could help:
 *          - its verb is read-only (`command_traits_of(verb).read_only`), or an idempotent write and
 *            `idempotent_writes` is on -- never a non-idempotent write (INCR, APPEND, a list push or pop,
 *            XADD, EXPIRE, PUBLISH, EVAL, ...), never SET with NX, XX or GET, never ZADD with INCR, never a
 *            blocking command, never anything inside MULTI;
 *          - it failed without an answer ("disconnected", "command timed out") while the client can still
 *            carry it -- reconnecting, or ready -- or the server answered LOADING, BUSY, TRYAGAIN or
 *            MASTERDOWN. A terminal outcome is never retried: the client down (a run spent, a refused
 *            handshake, `disconnect()`), or idle.
 *          The attempts and the waits between them are `backoff`'s (the first attempt included); the last
 *          outcome reaches the callback or the awaiter unchanged, once.
 */
struct command_retry {
    /// The attempts (the first included) and the waits between them: 3 attempts, 50 ms then 100 ms.
    qb::io::reconnect_policy backoff = qb::io::reconnect_policy{}
                                           .with_max_attempts(3)
                                           .with_initial_delay(std::chrono::milliseconds{50})
                                           .with_max_delay(std::chrono::seconds{1});
    /// Retry the idempotent writes too (SET without NX/XX/GET, DEL, UNLINK, HSET, SADD, SREM, ZADD without
    /// INCR, EXPIREAT, PEXPIREAT, PERSIST, ...): off by default -- a replay leaves the same state, but its reply
    /// may differ from the first attempt's (a DEL that already deleted answers 0).
    bool idempotent_writes = false;
};

/**
 * @brief How a redirect-following view follows a cluster's redirections (`redis.following_redirects(...)`,
 *        Huly QB-129).
 * @details A `MOVED` or `ASK` reply means the node did NOT run the command, so following one is always safe --
 *          a non-idempotent write and a blocking command included. Each command follows at most
 *          `max_redirects` of them; past that, or when the next node cannot be had, the last redirection
 *          reaches the callback or the awaiter as the error it is. A command inside MULTI is never followed.
 */
struct redirect_policy {
    /// The redirections one command may follow (a node importing a slot answers MOVED back to the source to a
    /// command that missed its ASKING: the bound ends such a loop).
    int max_redirects = 5;
};

// ============================================================================
// One-way batches
// ============================================================================

namespace detail {

/// Why `verb` cannot be sent one-way; null when it can (Huly QB-902). Refused: what the server would answer, or
/// act on, past the reply it suppresses -- measured on Redis 8.10: `MULTI` queues the `CLIENT REPLY` that follows
/// it, `HELLO 3` and `RESET` change the connection's protocol and state unseen, a `SUBSCRIBE` confirmation is pushed
/// regardless.
[[nodiscard]] inline char const *
oneway_refusal(std::string_view const verb) noexcept {
    static constexpr std::array<std::string_view, 14> connection_state{"ACL",  "ASKING",   "AUTH",      "CLIENT",   "HELLO", "MONITOR", "PSYNC",
                                                                       "QUIT", "READONLY", "READWRITE", "REPLCONF", "RESET", "SELECT",  "SYNC"};
    if (verb.empty())
        return "a command needs a verb";
    std::array<char, 16> upper{};
    if (verb.size() <= upper.size()) {
        for (std::size_t i = 0; i < verb.size(); ++i) {
            const char c = verb[i];
            upper[i]     = (c >= 'a' && c <= 'z') ? static_cast<char>(c - 'a' + 'A') : c;
        }
        const std::string_view folded{upper.data(), verb.size()};
        for (auto const name : connection_state)
            if (name == folded)
                return "it changes or reads the connection's state: it cannot run one-way";
    }
    const auto traits = command_traits_of(verb);
    if (traits.blocking)
        return "a blocking command cannot run one-way";
    if (traits.family == command_family::transaction)
        return "a transaction command cannot run one-way";
    if (traits.family == command_family::subscription)
        return "a subscription command cannot run one-way";
    return nullptr;
}

} // namespace detail

/**
 * @brief What a one-way batch's completion carries (`redis.send_oneway(...)`, Huly QB-902).
 */
struct oneway_result {
    /// The commands the batch carried.
    std::size_t commands = 0;
    /// Whether the batch may be sent again with no command of it run twice. True only for a failure that left no octet of
    /// the batch on a link: refused, the client idle or down, the batch held and failed there -- the client went down, or
    /// the command timeout fell while it waited. False once a link took it, lost or timed out there (how much of it ran is
    /// unknown), and for a batch the server confirmed. The error's text does not tell them apart: "command timed out"
    /// and "disconnected" are both said of a batch that left and of one that did not.
    bool safe_to_send_again = false;
};

/**
 * @class oneway_batch
 * @brief Commands sent WITHOUT their replies (Huly QB-902): `redis.send_oneway(std::move(batch))` writes
 *        `CLIENT REPLY OFF`, the batch's commands and `CLIENT REPLY ON` in one piece, and completes at the server's
 *        `+OK` to that ON -- by then the server has processed every command of the batch and sent none of their
 *        replies, an error included.
 * @details The batch serializes each command as it is added, apart from any client. `add()` says why a command was
 *          refused, and keeps nothing of it then:
 *          - a command the server would answer, or act on, past the reply it suppresses: ACL (one could revoke the
 *            batch's own CLIENT REPLY), ASKING, AUTH, CLIENT, HELLO, MONITOR, PSYNC, QUIT, READONLY, READWRITE,
 *            REPLCONF, RESET, SELECT and SYNC; the transaction
 *            commands (MULTI, EXEC, DISCARD, WATCH, UNWATCH) and the subscription commands; every blocking command
 *            (BLPOP, WAIT, XREAD -- refused even without BLOCK -- ...);
 *          - a command that cannot be serialized (an argument over `REDIS_MAX_STRING_SIZE`).
 *          A verb the client does not know -- a module command -- is accepted: it must neither block nor change the
 *          connection's state. One batch is sent once: `send_oneway` takes it by value.
 */
class oneway_batch {
    qb::allocator::pipe<char> _bytes;
    std::size_t               _commands = 0;

public:
    oneway_batch() = default;
    /// The moved-from batch is empty.
    oneway_batch(oneway_batch &&other) noexcept
        : _bytes(std::move(other._bytes))
        , _commands(std::exchange(other._commands, 0)) {
        other._bytes.reset();
    }
    oneway_batch &
    operator=(oneway_batch &&other) noexcept {
        if (this != &other) {
            _bytes    = std::move(other._bytes);
            _commands = std::exchange(other._commands, 0);
            other._bytes.reset();
        }
        return *this;
    }
    oneway_batch(oneway_batch const &)            = delete;
    oneway_batch &operator=(oneway_batch const &) = delete;

    /**
     * @brief Add one command -- `add("SET", key, value)`, the verb in any letter case.
     * @return Why it was refused; empty when it joined the batch.
     */
    template <typename... Args>
    [[nodiscard]] std::optional<std::string>
    add(std::string_view const verb, Args &&...args) {
        if (char const *refused = detail::oneway_refusal(verb))
            return std::string{refused};
        const std::size_t before = _bytes.size();
        try {
            put_in_pipe(_bytes, verb, std::forward<Args>(args)...);
        } catch (std::exception const &e) {
            _bytes.free_back(_bytes.size() - before);
            return std::string{e.what()};
        } catch (...) {
            _bytes.free_back(_bytes.size() - before);
            return std::string{"the command could not be serialized"};
        }
        ++_commands;
        return std::nullopt;
    }

    /// The commands added.
    [[nodiscard]] std::size_t
    size() const noexcept {
        return _commands;
    }

    [[nodiscard]] bool
    empty() const noexcept {
        return _commands == 0;
    }

    /// The commands as they go on the wire (RESP arrays, in the order added).
    [[nodiscard]] std::string_view
    wire() const noexcept {
        return {_bytes.begin(), _bytes.size()};
    }

    /// Forget every command added.
    void
    clear() noexcept {
        _bytes.reset();
        _commands = 0;
    }
};

template <typename Client>
class node_pool;

// ============================================================================
// Connector base class
// ============================================================================

/**
 * @namespace detail
 * @brief Internal implementation details for Redis client and consumers
 */
namespace detail {
using namespace qb::io;

/**
 * @class HandshakeClient
 * @brief The handshake hook's write handle: the client's command surface, writing on the link of ONE handshake.
 *
 * `set_handshake()` hands the hook a `handshake_client&`, never the client itself: while the client is
 * not ready, the client HOLDS every command (the hook's own would wait for the end of the hook that sent
 * them), and a handle that wrote whenever any coroutine asked would let other coroutines slip commands
 * past the gate while the hook is suspended. The handle writes straight to the wire only while the
 * handshake it was made for runs on its link; before or after that -- a leaked copy, an awaiter kept past
 * the hook -- every command through it fails with "handshake over". Defined after the clients, one
 * specialization each: the plain client's carries its whole command surface, a consumer's the connection
 * and subscription commands.
 * @tparam Owner the client or consumer class whose connector made it
 */
template <typename Owner>
class HandshakeClient;

/**
 * @class RetryingClient
 * @brief A view of a client whose eligible commands are retried (`redis.retrying(...)`, Huly QB-133).
 * @tparam Client the client class (`Redis<QB_IO_>`); defined after it.
 */
template <typename Client>
class RetryingClient;

/**
 * @class RedirectingClient
 * @brief A view of a client that follows a cluster's `MOVED` / `ASK` redirections (`redis.following_redirects(...)`,
 *        Huly QB-129).
 * @tparam Client the client class (`Redis<QB_IO_>`); defined after it.
 */
template <typename Client>
class RedirectingClient;

template <typename Owner>
inline constexpr bool stands_for_client_v<HandshakeClient<Owner>> = true;
template <typename Client>
inline constexpr bool stands_for_client_v<RetryingClient<Client>> = true;
template <typename Client>
inline constexpr bool stands_for_client_v<RedirectingClient<Client>> = true;

/// The write path every `HandshakeClient` shares (see it below).
template <typename Owner, typename Self>
class handshake_writer;

/**
 * @class connector
 * @brief Base TCP connector for Redis clients and consumers: the reconnect contract (`qb/io/reconnect.h`).
 *
 * One state machine for the client and both consumers -- `idle`, `connecting`, `handshaking`, `ready`,
 * `reconnecting`, `down` (`qb::io::connection_state`):
 * - every connection, the first one included, runs the handshake before any user byte: HELLO 3 and AUTH
 *   (`with_resp3()`, `with_auth()`), SELECT (`with_select()`), the user's hook (`set_handshake()`), then
 *   the derived class's session replay (a consumer's subscriptions). Work submitted meanwhile is HELD by
 *   the derived class and leaves, in order, once the client is `ready`;
 * - a lost ready connection is recoverable only when a reconnection run is armed (`enable_auto_reconnect`);
 *   an explicit `disconnect()` never is: it is terminal, `down` with `down_reason::user`;
 * - a handshake the server refuses is terminal (`handshake_refused`); a transport failure during it, a
 *   transient server error (LOADING, BUSY, TRYAGAIN, MASTERDOWN) or an attempt past its deadline is only
 *   one more attempt;
 * - `down` fails held work once, with the reason; only an explicit `connect()` leaves it.
 *
 * @par Destruction
 * A client destroyed directly from its own callback is undefined behaviour, as in 3.3.0: let the callback own the last
 * reference, or call `disconnect()` and destroy the client once the callback has returned. A Debug build of the module stops
 * there and says so (Huly QB-1363). That callback is one that a read of the client runs. Outside that read, the callback of
 * a command that ends without a reply, `on_disconnected`, `on_down`, `on_connected`, `on_retry` and the callback of a
 * `connect(callback)` may destroy it.
 *
 * @tparam QB_IO_ I/O transport type (e.g. qb::io::transport::tcp)
 * @tparam Derived CRTP derived class (Redis or RedisConsumer)
 */
template <typename QB_IO_, typename Derived>
class connector : public qb::io::async::tcp::client<connector<QB_IO_, Derived>, QB_IO_, void> {
    friend struct has_method_on<connector<QB_IO_, Derived>, void, qb::io::async::event::disconnected>;
    friend struct has_method_on<connector<QB_IO_, Derived>, void, qb::io::async::event::dispose>;
    friend class qb::io::async::io<connector<QB_IO_, Derived>>;
    friend class qb::protocol::redis<connector<QB_IO_, Derived>>;
    friend class HandshakeClient<Derived>;
    template <typename, typename>
    friend class handshake_writer;

    constexpr Derived &
    derived() {
        return static_cast<Derived &>(*this);
    }

public:
    using redis_protocol = qb::protocol::redis<connector<QB_IO_, Derived>>;
    /// The handshake hook's write handle (see `set_handshake()`).
    using handshake_client = HandshakeClient<Derived>;
    /// The handshake hook: `true` lets the connection become ready, `false` refuses it for good.
    using handshake_hook = std::function<qb::io::async::task<bool>(handshake_client &)>;

private:
    /// How establish_() runs its attempts.
    enum class run_mode : std::uint8_t {
        single,   ///< a plain connect(): one attempt, and its failure is the link's cause
        run,      ///< connect_with_retry(): the policy's attempts, spent = retries_exhausted
        recovery, ///< the reconnection run of a lost ready connection: `reconnecting` between attempts
    };

    /// How one connection attempt -- the transport, then the handshake -- ended.
    enum class attempt_outcome : std::uint8_t {
        ready,            ///< the client is ready on the new link
        transport_failed, ///< a lost link, a transient refusal or a deadline: another attempt may follow
        unreachable,      ///< the same, and no link was ever installed: the last link's cause is not this attempt's
        refused,          ///< the server or the hook refused the handshake: terminal
        cancelled,        ///< superseded (disconnect(), a new connect(), destruction): the new owner decides
    };

    /// Where a connect() reports: its awaiter's coroutine, or its callback.
    struct connect_completion final : detail::shared_callable {
        std::coroutine_handle<>   waiter;
        std::function<void(bool)> callback;
        connector                *client = nullptr; ///< of a callback, which a client that is gone never calls
        std::shared_ptr<bool>     alive;
        bool                      ok = false;
        std::error_code           error;   ///< why it answered false, when the transport of its attempt is what failed
        std::string               message; ///< why it answered false, in the client's words
    };

    /// Report to whoever waits, once.
    static void
    settle_(std::shared_ptr<connect_completion> const &done, bool value) {
        done->ok = value;
        if (done->waiter) {
            auto h = std::exchange(done->waiter, {});
            ::qb::io::async::resume_via_current(h);
        } else if (done->alive && *std::exchange(done->alive, nullptr)) {
            done->client->_ended.let_go(done);
            done->callback(value);
        }
    }

    qb::io::uri              _uri;
    qb::io::connection_state _state         = qb::io::connection_state::idle;
    qb::io::down_reason      _down_reason   = qb::io::down_reason::user;
    qb::io::down_reason      _loss_cause    = qb::io::down_reason::peer; ///< why the last link went away
    bool                     _link_open     = false;                     ///< a link is installed and its teardown has not begun
    bool                     _link_ending   = false;                     ///< the last link's teardown is owed or running: no install yet
    bool                     _cause_set     = false;                     ///< the client named _loss_cause before it dropped the link
    bool                     _session_ready = false;                     ///< the installed link reached ready: its loss fires on_disconnected
    bool                     _recovering    = false;                     ///< a reconnection run is in progress (is_reconnecting())
    bool                     _stay_down     = false;                     ///< disconnect() on a client already down: no run before connect()
    bool                     _ever_ready    = false;                     ///< a connection reached ready once: a later one follows a gap
    bool                     _verify_peer   = true;                      /**< Verify server TLS cert for rediss:// (stcp transport). */
    /// Bumped by disconnect(), by every connect() that starts a lifecycle and by every terminal transition:
    /// the run, the attempt and the handshake that captured an older value were superseded and step aside.
    std::uint64_t _epoch           = 0;
    std::uint64_t _user_down_epoch = 0; ///< the epoch disconnect() left a ready link in: its teardown settles that down
    std::uint64_t _live_handshake  = 0; ///< the id of the handshake writing on the link (0: none)
    std::uint64_t _handshake_seq   = 0;
    std::string   _refusal;       ///< what refused the last handshake, for down_reason::handshake_refused's message
    std::string   _attempt_error; ///< how the last attempt ended, in the client's words: a spent run's or a failed connect's message carries it
    /// The transport's own error and its reason -- TLS's, the resolver's -- when the transport is what ended the last
    /// attempt, as qb-io's connect tells them; empty otherwise. What a connect awaiter's `error()` answers.
    qb::io::async::detail::connect_failure _attempt_failure;
    /// The connect() whose one attempt is in progress, told why when that attempt ends the client down. Not kept alive
    /// from here: its callback may own the client.
    std::weak_ptr<connect_completion> _connect_told;
    std::string _ssl_root_cert; /**< rediss://: private CA (PEM file/dir) added to the trust store. Empty = system store. */
    std::string _ssl_cert;      /**< rediss://: client certificate (PEM) for mutual TLS. Empty = none. */
    std::string _ssl_key;       /**< rediss://: client private key (PEM) for mutual TLS. Pairs with _ssl_cert. */
    // The handshake every connection runs, in this order: HELLO 3 and/or AUTH, SELECT, the hook, the replay.
    bool                            _hs_resp3 = false;
    std::optional<std::string>      _hs_user;
    std::optional<std::string>      _hs_password;
    std::optional<long long>        _hs_db;
    detail::hook_of<handshake_hook> _hs_hook;
    // Observability hooks: empty until set, read only on the cold transitions.
    // Shared with the call that runs one: a hook may replace itself, or destroy the client.
    detail::hook_of<std::function<void()>>                    _on_connected;
    detail::hook_of<std::function<void(qb::io::down_reason)>> _on_disconnected;
    detail::hook_of<std::function<void(qb::io::down_reason)>> _on_down;
    qb::redis::stats                                          _stats{}; ///< what this client or consumer has done (stats(), Huly QB-134)
    bool                  _lost_since_ready = false; ///< a ready link was lost, not by disconnect(): the next ready is a reconnect
    std::shared_ptr<bool> _alive{std::make_shared<bool>(true)};

    template <typename>
    friend class client_life;
    [[nodiscard]] std::shared_ptr<bool> const &
    life_() const noexcept {
        return _alive;
    }

    /// What the application has still to be told of the lost link, in this order. Each step is left before the
    /// application runs, so that a wait it makes there (`await()`) goes on with the next one: nothing is told twice.
    enum class loss_step : std::uint8_t {
        none,      ///< all of it was told, or no link was lost
        in_flight, ///< what was in flight fails, one command after the other
        hook,      ///< on_disconnected
        decision,  ///< a reconnection run, or down
    };
    loss_step           _loss_step      = loss_step::none;
    bool                _loss_was_ready = false;                     ///< the lost link had reached ready: its loss has a hook and a decision
    qb::io::down_reason _loss_told      = qb::io::down_reason::peer; ///< the cause of the loss being told
    std::uint64_t       _loss_epoch     = 0;                         ///< the epoch the link was lost in: moved since, another owner decides
    /// The io's own dispatch below this call is over a link that has ended since: until it returns, the io refuses
    /// every readiness of the next link, and `await()` reads and writes that link itself.
    bool          _dispatch_held = false;
    std::uint32_t _links         = 0; ///< the links installed so far: which one a frame below was dispatching
    std::uint32_t _link_served   = 0; ///< the link whose replies `await()` is handing out: never entered again under its own handler
    /// What those passes of `await()` read, wrote and handed out: the io's own counters do not see it (`bytes_read()`).
    std::size_t _own_read     = 0;
    std::size_t _own_written  = 0;
    std::size_t _own_messages = 0;
    /// What the client was given that ended while it read.
    detail::ended_callables _ended;
    /// The attempts and adoptions that wait for the last link's teardown to be over. Shared: an awaiter whose frame
    /// is destroyed after the client leaves the list by it, not by the client.
    struct link_gate {
        std::vector<std::coroutine_handle<>> waiters;
    };

    /// The `on_retry` of a reconnection policy replaced or disarmed while the client reads: it may own the last reference
    /// to the client, and ends once that read is over, by the list that ends what the client was given
    /// (`detail::ended_callables`). It holds its own storage while it waits: that list is read after the client is gone.
    struct retired_retry final : detail::ended_callable {
        decltype(RetryPolicy::on_retry) hook;
        std::shared_ptr<void>           block; ///< the block it is in, while it waits for the read to be over; null: free

    private:
        void
        let_go_() noexcept final {
            const auto                      storage = std::move(block);
            decltype(RetryPolicy::on_retry) last;
            last.swap(hook); // ends with this scope, first: it may end the client, and the storage goes after it
        }
    };

    /**
     * @brief What the client keeps apart from itself, in one block made with it.
     * @details The policy of the reconnection run is here, not in the client: arming one moves it to a place that is
     *          already there -- no memory is asked, nothing can be refused (`enable_auto_reconnect()` is `noexcept`) --
     *          and that is not the client's own, for what a move ends may end the client (its `on_retry` may own the last
     *          reference to it; a standard library may end a small callable as it moves it).
     */
    struct held_apart {
        link_gate     gate;
        RetryPolicy   policy;        ///< of the reconnection run; read when a ready link is lost
        bool          armed = false; ///< false: no run
        retired_retry retired;       ///< retiring an `on_retry` under a read asks for no memory either
    };
    std::shared_ptr<held_apart> _apart{std::make_shared<held_apart>()};
    std::shared_ptr<link_gate>  _link_gate{_apart, &_apart->gate};

    /**
     * @brief Suspends an attempt or an adoption while the last link's teardown is owed or running, until its deadline.
     * @details Resumed by `tell_loss_()`, from the scheduler's next drain. A link installed before that was
     *          installed over the link being torn down: `install_link_()` replaces the transport and resets the io
     *          state the teardown still reads -- and what was in flight on the old link would fail, and its hook be
     *          called, once the new one is up. A wait made under the old link's own frame, `await()`, ends that
     *          teardown itself first (`end_old_link_()`). The deadline is the attempt's one deadline, given as an
     *          instant: the wait has what the transport left of it and starts no clock of its own, and a handler that
     *          runs the loop under the old link past it is told that its connect failed (Huly QB-1284). The timer is this
     *          frame's own, armed only for a wait that is made: a frame destroyed while it waits stops it, and one refused
     *          its memory is an attempt that failed. Neither copyable nor movable: its place in the list is its own.
     */
    struct link_ended_awaiter {
        /// The deadline's turn: still in the list, the frame was neither released nor destroyed, and is resumed once. A
        /// resumption there is no memory to queue leaves it in the list: the end of the link resumes it.
        struct expiry {
            link_ended_awaiter *wait;

            void
            operator()() const {
                auto      &waiters = wait->_gate->waiters;
                const auto place   = std::find(waiters.begin(), waiters.end(), wait->_self);
                if (place == waiters.end())
                    return; // tell_loss_() took the list: its resumption is queued already
                ::qb::io::async::resume_via_current(wait->_self);
                waiters.erase(place);
                wait->_expired = true;
            }
        };

        connector                                          &_client;
        qb::mono_time                                       _until; ///< where the attempt's deadline falls
        std::shared_ptr<link_gate>                          _gate;
        std::coroutine_handle<>                             _self;
        std::optional<qb::io::async::ScopedTimeout<expiry>> _deadline;
        bool                                                _expired = false;

        link_ended_awaiter(connector &client, qb::mono_time until) noexcept
            : _client(client)
            , _until(until) {}
        link_ended_awaiter(link_ended_awaiter const &)            = delete;
        link_ended_awaiter(link_ended_awaiter &&)                 = delete;
        link_ended_awaiter &operator=(link_ended_awaiter const &) = delete;
        link_ended_awaiter &operator=(link_ended_awaiter &&)      = delete;

        ~link_ended_awaiter() {
            if (_gate && _self)
                std::erase(_gate->waiters, _self); // a frame destroyed while it waits is never resumed
        }

        bool
        await_ready() const noexcept {
            return !_client._link_ending;
        }

        bool
        await_suspend(std::coroutine_handle<> h) {
            qb::io::async::track_suspension(h, "redis link teardown");
            _gate = _client._link_gate;
            _self = h;
            _gate->waiters.push_back(h);
            // A deadline already past falls at once, here: the frame is in the list, and resumes from the scheduler.
            _deadline.emplace(expiry{this}, left_until_(_until));
            return true;
        }

        /// false: the deadline fell first.
        [[nodiscard]] bool
        await_resume() noexcept {
            _self = {}; // resumed: its place in the list was taken
            _deadline.reset();
            return !std::exchange(_expired, false);
        }
    };

    /**
     * @brief Build the transport socket for a new connection.
     * @details For a secure (`rediss://`) transport, mints it from a value-semantic `ssl::Context` carrying
     *          the verify mode + optional private CA (`_ssl_root_cert`) and client certificate
     *          (`_ssl_cert`/`_ssl_key`, mTLS); for a plain transport, a default socket. Handed to the
     *          existing-socket `connect()` overload so the Context — not a bare `verify` bool — governs
     *          verification (a broken Context fails CLOSED at connect, never a silent downgrade).
     */
    typename QB_IO_::transport_io_type
    make_connect_socket_() const {
        typename QB_IO_::transport_io_type sock;
#ifdef QB_HAS_SSL
        if constexpr (std::is_constructible_v<typename QB_IO_::transport_io_type, qb::io::ssl::Context>) {
            auto tls = qb::io::ssl::Context::client();
            if (!_verify_peer)
                tls.verify(qb::io::ssl::VerifyMode::none);
            if (!_ssl_root_cert.empty())
                tls.trust(_ssl_root_cert);
            if (!_ssl_cert.empty() && !_ssl_key.empty())
                tls.identity(_ssl_cert, _ssl_key);
            sock = typename QB_IO_::transport_io_type{std::move(tls)};
        }
#endif
        return sock;
    }

    /**
     * @brief Awaits one transport connect -- TCP, and the TLS handshake of a secure transport -- and hands the
     *        socket back, open or not. The socket is the frame's: a frame destroyed first closes it.
     */
    struct transport_awaiter {
        connector                                        &_client;
        qb::duration                                      _timeout;
        std::optional<typename QB_IO_::transport_io_type> _sock;
        qb::io::async::detail::connect_failure            _failure; ///< of a connect that failed: its error, typed, and its reason
        std::coroutine_handle<>                           _handle;
        std::shared_ptr<bool>                             _valid{std::make_shared<bool>(true)};

        transport_awaiter(connector &client, qb::duration timeout)
            : _client(client)
            , _timeout(timeout) {}
        transport_awaiter(transport_awaiter const &)            = delete;
        transport_awaiter &operator=(transport_awaiter const &) = delete;
        ~transport_awaiter() {
            *_valid = false;
        }

        bool
        await_ready() const noexcept {
            return false;
        }

        bool
        await_suspend(std::coroutine_handle<> h) {
            qb::io::async::track_suspension(h, "redis connect");
            _handle    = h;
            auto valid = _valid;
            ::qb::io::async::tcp::connect<typename QB_IO_::transport_io_type>(
                _client.make_connect_socket_(), _client._uri,
                [this, valid](typename QB_IO_::transport_io_type &&raw_io, std::error_code const &error) {
                    if (!*valid)
                        return; // the frame is gone; the socket closes with raw_io
                    if (!raw_io.is_open())
                        _failure.take(raw_io, error);
                    _sock.emplace(std::move(raw_io));
                    ::qb::io::async::resume_via_current(_handle);
                },
                _timeout);
            return true;
        }

        typename QB_IO_::transport_io_type
        await_resume() {
            return _sock ? std::move(*_sock) : typename QB_IO_::transport_io_type{};
        }
    };

    /// The cause a transport loss the client did not ask for maps to.
    [[nodiscard]] static qb::io::down_reason
    cause_of_(int reason) noexcept {
        using qb::io::async::event::disconnect_reason;
        switch (static_cast<disconnect_reason>(reason)) {
            case disconnect_reason::protocol_error:
            case disconnect_reason::message_too_large:
            case disconnect_reason::buffer_overflow:
                return qb::io::down_reason::protocol;
            default:
                return qb::io::down_reason::peer;
        }
    }

    /// A server error the handshake may retry: the server is starting, busy or failing over, not refusing.
    [[nodiscard]] static bool
    is_transient_error_(std::string_view error) noexcept {
        for (std::string_view code : {"LOADING", "BUSY", "TRYAGAIN", "MASTERDOWN"}) {
            if (error.size() >= code.size() && error.substr(0, code.size()) == code
                && (error.size() == code.size() || error[code.size()] == ' '))
                return true;
        }
        return false;
    }

    /// How the attempt of a socket given to `setup_connection()` has ended already; null for a link, or one on its way. One
    /// that was never connected reports nothing to the loop on some systems, and its client would wait for ever. (Windows
    /// tells a socket never connected as it tells a connect in progress: the command timeout bounds that one.)
    [[nodiscard]] static char const *
    ended_socket_(typename QB_IO_::transport_io_type const &socket) noexcept {
        constexpr char const *no_link = "connection / TLS handshake failed";
        if (!socket.is_open())
            return no_link;
        const auto handle = socket.native_handle();
#if defined(_WIN32)
        // No read there is asked not to wait, and the socket may be a blocking one: read once there is something to read.
        // A connect that failed is the exceptional condition of its socket.
        constexpr int dont_wait = 0;
        fd_set        readable, failed; // select() below puts the socket in both
        if (qb::io::socket::select(handle, &readable, nullptr, &failed, qb::duration::zero()) <= 0)
            return nullptr;
        if (FD_ISSET(handle, &failed))
            return no_link;
#else
        constexpr int dont_wait = MSG_DONTWAIT;
#endif
        char      octet = 0;
        const int got   = qb::io::socket::recv(handle, &octet, 1, MSG_PEEK | dont_wait);
        const int error = got < 0 ? qb::io::socket::get_last_errno() : 0;
        if (error == ENOTCONN)
            return no_link;
        if (got == 0 || (got < 0 && !qb::io::socket::not_recv_error(error)))
            return "disconnected"; // left by its peer, or refused: Linux tells a refused one as never connected
        return nullptr;
    }

    /// Install an opened socket as the client's link and start reading: the handshake comes next.
    void
    install_link_(typename QB_IO_::transport_io_type &&raw_io) {
        this->transport() = std::move(raw_io);
        this->clear_protocols(); // idempotent: drops any prior protocol, resets to the NoProtocol sentinel
        this->reset_io_state();
        // Nothing of an earlier link leaves on this one: work submitted while the client was not ready was
        // held apart (the derived class's held queue), never written here (Huly QB-202).
        this->in().reset();
        this->out().reset();
        try {
            this->template switch_protocol<redis_protocol>(*this);
            this->start();
        } catch (...) {
            this->transport().close(); // no link was made of it: the server is not left with one
            throw;
        }
        ++_links;
        _link_open     = true;
        _cause_set     = false;
        _session_ready = false;
        _state         = qb::io::connection_state::handshaking;
    }

    /// Tear the link down now, naming the cause; on(disconnected) runs before this returns, or right after the
    /// reply handler that called it.
    void
    drop_link_(qb::io::down_reason cause) noexcept {
        if (!_link_open)
            return;
        _loss_cause  = cause;
        _cause_set   = true;
        _link_open   = false;
        _link_ending = true; // owed from here when the link's own dispatch is on the stack; over once tell_loss_() has told it
        qb::io::async::io<connector<QB_IO_, Derived>>::disconnect_now();
    }

    /// The io's read pass drops the message it has just handed out. This hides the transport's for the one pass that
    /// must leave the buffer alone: the link it read from was ended under it (`end_old_link_()`), `in()` is the next one's.
    void
    flush(std::size_t size) noexcept {
        if (_ended.read_over()) [[unlikely]] {
            _ended.end_in_the_loop();
            if (std::exchange(_dispatch_held, false))
                return; // that pass is over: the io serves the link from its next readiness on
        }
        this->in().free_front(size);
    }

    /**
     * @brief End the old link now, for a wait that needs the next one: `await()`, called from a frame of the old link.
     * @details The teardown is either being told -- the wait is made from a failure callback or from the hook --, and
     *          the rest of it is told from here; or it is owed: `disconnect()` was called from a reply handler, and the io
     *          runs it once that handler has returned, which it does not before the wait is over. Owed, it runs here,
     *          whole. What was queued leaves as far as the socket takes it, as it does when the handler returns; the
     *          replies the same read had brought are dropped. The dispatch below finds its link disposed when it goes on,
     *          and `_dispatch_held` keeps it off the buffers, which are no longer its own.
     */
    void
    end_old_link_() {
        if (_loss_step != loss_step::none) {
            tell_loss_();
            return;
        }
        (void) write_queued_();
        _dispatch_held = true;
        _ended.ask_read_over();
        this->protocol()->reset();
        this->dispose();
    }

    /**
     * @brief One pass over the link, read then write, made by `await()` while the io refuses to dispatch it.
     * @details The io hands out one message at a time, and until the handler below returns it hands out nothing, of
     *          whatever link: a link installed since that handler's own ended is served here. The pass does what the io's
     *          does -- the read under its cap, the protocol's messages, the write, the teardown on an error of any of
     *          them -- and, as the io, never enters a link one of whose handlers is on the stack.
     */
    void
    serve_link_() {
        if (!_link_open || _link_served == _links)
            return;
        const auto alive  = _alive; // a handler may destroy the client: nothing of it is read after
        const auto before = std::exchange(_link_served, _links);
        if (!pass_over_link_(*alive))
            this->dispose();
        if (*alive)
            _link_served = before;
    }

    /// serve_link_()'s pass; false when the link ended in it, its teardown then the caller's.
    [[nodiscard]] bool
    pass_over_link_(bool const &alive) {
        using qb::io::async::event::disconnect_reason;
        using base      = qb::io::async::io<connector<QB_IO_, Derived>>; // its disconnect() names the reason
        const auto link = _links;
        if (!this->reading_paused()) {
            if (!read_link_())
                return false;
            while (const std::size_t size = this->protocol()->getMessageSize()) {
                if (size > this->max_message_size()) {
                    base::disconnect(disconnect_reason::message_too_large);
                    return false;
                }
                this->protocol()->onMessage(size);
                if (!alive)
                    return true; // a handler destroyed the client
                ++_own_messages;
                if (_links != link)
                    return true; // a handler ended this link and waited for the next one
                if (!_link_open) {
                    (void) write_queued_(); // a handler ended this link: what it had queued leaves first
                    return false;
                }
                this->in().free_front(size);
            }
            if (!this->protocol()->ok()) {
                (void) write_queued_();
                base::disconnect(disconnect_reason::protocol_error);
                return false;
            }
        }
        return write_queued_();
    }

    /// One read, of at most the room left under the cap; false when the link ended on it, or there is no memory for it:
    /// thrown out of the wait, the link was left as one being served, which no later wait serves (Huly QB-1284).
    [[nodiscard]] bool
    read_link_() {
        auto &in = this->in();
        if (in.size() >= this->max_read_buffer_size()) {
            qb::io::async::io<connector<QB_IO_, Derived>>::disconnect(qb::io::async::event::disconnect_reason::buffer_overflow);
            return false;
        }
        const std::size_t room = std::min(this->max_read_buffer_size() - in.size(), QB_DEFAULT_READ_BUFFER_SIZE);
        char             *place;
        try {
            place = in.allocate_back(room);
        } catch (...) {
            return false;
        }
        const int  got  = this->transport().read(place, room);
        const bool gone = got < 0 && !qb::io::socket::not_recv_error(qb::io::socket::get_last_errno());
        const auto kept = static_cast<std::size_t>(std::max(got, 0));
        in.free_back(room - kept);
        _own_read += kept;
        return !gone;
    }

    /// One write of what is queued; false when the socket is gone.
    [[nodiscard]] bool
    write_queued_() noexcept {
        auto &queued = this->out();
        if (!queued.size())
            return true;
        const int sent = this->transport().write(queued.begin(), queued.size());
        if (sent < 0)
            return qb::io::socket::not_send_error(qb::io::socket::get_last_errno());
        queued.free_front(static_cast<std::size_t>(sent));
        _own_written += static_cast<std::size_t>(sent);
        if (!queued.size())
            queued.reset();
        return true;
    }

    template <typename Fn, typename... Args>
    static void
    notify_(Fn &hook, char const *what, Args... args) noexcept {
        if (!hook)
            return;
        try {
            hook(args...);
        } catch (const std::exception &ex) {
            QB_LOG_WARN("[qbm][redis] " << what << " hook error: " << ex.what());
        } catch (...) {
            QB_LOG_WARN("[qbm][redis] " << what << " hook threw a non-std exception");
        }
    }

    /// The handshake succeeded: release what was held, then tell the user.
    void
    enter_ready_() {
        const bool recovering       = _recovering;
        const bool ever_ready       = _ever_ready;
        const bool lost_since_ready = _lost_since_ready;

        _state          = qb::io::connection_state::ready;
        _session_ready  = true;
        _recovering     = false;
        _ever_ready     = true;
        _live_handshake = 0;
        if (_lost_since_ready) {
            _lost_since_ready = false;
            ++_stats.reconnects;
        }
        const auto epoch = _epoch;
        const auto alive = _alive;
        try {
            derived().on_ready_(); // held work leaves in order; a consumer then queues its pending gap marker
        } catch (...) {
            // No memory for what was held: not ready, and the attempt ends as one that failed. What had not left is held
            // still (Huly QB-1284).
            if (*alive && epoch == _epoch && _state == qb::io::connection_state::ready) {
                _state         = qb::io::connection_state::handshaking;
                _session_ready = false;
                _recovering    = recovering;
                _ever_ready    = ever_ready;
                if (lost_since_ready) {
                    _lost_since_ready = true;
                    --_stats.reconnects;
                }
            }
            throw;
        }
        if (!*alive)
            return; // the callback given that marker destroyed the consumer
        if (epoch != _epoch || _state != qb::io::connection_state::ready)
            return; // a marker or a release callback disconnected
        if (const auto hook = _on_connected)
            notify_(hook->value, "on_connected");
    }

    /// The message held work fails with when the client goes down for `reason`. A spent run's carries how its last
    /// attempt ended -- every attempt that ends says it (no link, a loss, an answer that is no RESP, a refusal, a timeout)
    /// --, its words alone for a run of zero attempts, which made none; so does a connect() or a setup_connection()
    /// whose one attempt failed (down for the link's cause, peer or protocol) -- never "disconnected" for a link that was
    /// never there. A ready link's loss leaves no attempt's words (each attempt and each lifecycle begins with none, and
    /// a ready session wrote none): "disconnected" (Huly QB-1283).
    [[nodiscard]] std::string
    down_text_(qb::io::down_reason reason) const noexcept {
        return detail::told_text([this, reason]() -> std::string {
            switch (reason) {
                case qb::io::down_reason::retries_exhausted:
                    return _attempt_error.empty() ? std::string{"reconnection attempts exhausted"}
                                                  : "reconnection attempts exhausted -- the last attempt: " + _attempt_error;
                case qb::io::down_reason::handshake_refused:
                    return "handshake refused: " + _refusal;
                case qb::io::down_reason::peer:
                case qb::io::down_reason::protocol:
                    return _attempt_error.empty() ? std::string{"disconnected"} : "connect failed -- the attempt: " + _attempt_error;
                default:
                    return "disconnected";
            }
        });
    }

    /// Terminal: fail what was held, end a consumer's stream, tell the user. Supersedes the current owner. The connect()
    /// whose attempt ends here is told why first: a callback below may begin another lifecycle, which forgets this one's.
    void
    enter_down_(qb::io::down_reason reason) {
        _state           = qb::io::connection_state::down;
        _down_reason     = reason;
        _recovering      = false;
        const auto epoch = ++_epoch;
        if (const auto told = std::exchange(_connect_told, {}).lock())
            say_why_(*told, reason);
        settle_down_(reason, epoch);
    }

    /// Why the connect() of `told` answers false: the words what the client held fails with, the transport's reason behind
    /// them when it has one, and the transport's error when the transport is what failed.
    void
    say_why_(connect_completion &told, qb::io::down_reason const reason) const noexcept {
        told.error   = _attempt_failure.error;
        told.message = detail::told_text([&] {
            auto words = down_text_(reason);
            if (!_attempt_failure.message.empty())
                words.append(": ").append(_attempt_failure.message);
            return words;
        });
    }

    void
    settle_down_(qb::io::down_reason reason, std::uint64_t epoch) {
        const auto alive = _alive;
        derived().on_down_(down_text_(reason)); // held work fails once; a consumer's stream drains then ends
        if (!*alive)
            return; // a failure callback destroyed the client
        if (epoch != _epoch)
            return; // a failure callback connected again: the client did not stay down
        if (const auto hook = _on_down)
            notify_(hook->value, "on_down", reason);
    }

    void
    on(typename redis_protocol::message msg) {
        _ended.read_begins(); // until flush(), which the io calls when the protocol has told the last reply
        derived().on(std::move(msg));
    }

    /**
     * @brief The link is gone: the state it leaves the client in, before anything the application wrote runs.
     * @details What the application is told of it -- what was in flight fails, the hook, what follows -- comes with
     *          `on(event::dispose&&)`, once the watcher is stopped and the transport ended: a callback may then begin
     *          the next link, and wait for it, over nothing that is still being torn down.
     */
    void
    on(qb::io::async::event::disconnected &&ev) {
        _link_ending         = true; // a loss the peer or the socket caused begins its teardown here
        const bool was_ready = _session_ready;
        _session_ready       = false;
        _link_open           = false;
        _live_handshake      = 0;
        if (!_cause_set)
            _loss_cause = cause_of_(ev.reason);
        _cause_set       = false;
        const auto cause = _loss_cause;
        // The dead connection's bytes go now, where its commands are failed (Huly QB-202): a command
        // serialized but never flushed would otherwise lead the next connection.
        this->in().reset();
        this->out().reset();
        QB_LOG_WARN("[qbm][redis] disconnected (" << qb::io::down_reason_name(cause) << ")");
        // A ready link's loss leaves `ready` BEFORE what was in flight fails: a failure callback that submits
        // again must find the client holding (a run will follow) or down (none will), never ready on a link
        // that is gone -- its bytes would be written to a dead pipe and its handler queued for no reply.
        if (was_ready && cause != qb::io::down_reason::user) {
            _lost_since_ready = true;
            if (_apart->armed) {
                _state      = qb::io::connection_state::reconnecting;
                _recovering = true;
            } else {
                _state       = qb::io::connection_state::down;
                _down_reason = cause;
            }
        }
        // Read before anything user code runs: a failure callback, or the on_disconnected hook, that moves
        // the epoch -- connect(), or disconnect() on a client this loss left reconnecting -- owns the client from
        // then on, and this loss decides nothing after it. (A disconnect() on a client it left down: _stay_down.)
        _loss_epoch     = _epoch;
        _loss_told      = cause;
        _loss_was_ready = was_ready;
        _loss_step      = loss_step::in_flight;
        derived().on_link_lost_();
    }

    /// The teardown is over -- the last thing a standalone io's dispose() does, after `on(disconnected)`, the stop of
    /// the watcher and the end of the transport: the loss is told from here, and the next link may come.
    void
    on(qb::io::async::event::dispose &&) {
        tell_loss_();
    }

    /**
     * @brief Tell the application of the lost link, then let the next one come.
     * @details A handshake's link only fails the handshake's commands: the attempt that installed it decides.
     *          A ready link's loss fires on_disconnected with its cause, AFTER the in-flight work failed and
     *          BEFORE the reconnection decision -- a hook that disarms the policy prevents the run (QB-663);
     *          then a run starts when the cause is not `user` and a policy is armed, else the client is down.
     *          A failure callback or the hook that calls `connect()` owns the client from then on: this loss
     *          decides nothing after it. One that calls `disconnect()` ends the matter: no run starts, whatever
     *          policy was armed when the link was lost (`down` with `down_reason::user`, at once) or is armed by
     *          that callback (the client stays `down` as the loss left it).
     *
     *          Called again from one of those callbacks -- it waits, `await()`, for work the next link will carry --,
     *          this goes on from the step the one below had reached, to the end; the one below then finds nothing
     *          left to tell. So the old link's end is always told before the next link is up, and told once.
     */
    void
    tell_loss_() {
        const auto alive = _alive; // a callback may destroy the client: nothing of it is read after
        while (_loss_step == loss_step::in_flight) {
            if (!derived().fail_next_in_flight_())
                _loss_step = _loss_was_ready ? loss_step::hook : loss_step::decision;
            if (!*alive)
                return;
        }
        if (_loss_step == loss_step::hook) {
            // The state the client is heading for -- set above, readable from the hook; the hook may still change
            // the policy. The hook fires whatever a failure callback did: it reports this link's loss, and
            // on_connected / on_disconnected strictly alternate.
            _loss_step = loss_step::decision;
            if (const auto hook = _on_disconnected)
                notify_(hook->value, "on_disconnected", _loss_told);
            if (!*alive)
                return;
        }
        if (_loss_step != loss_step::decision)
            return; // a wait made under one of those callbacks told the rest
        _loss_step   = loss_step::none;
        _link_ending = false;
        // What waited to install a link goes on, from the scheduler's next drain.
        auto waiters = std::exchange(_link_gate->waiters, {});
        for (const auto waiter : waiters)
            ::qb::io::async::resume_via_current(waiter);
        if (_loss_was_ready)
            decide_after_loss_();
    }

    /// What follows a ready link's loss.
    void
    decide_after_loss_() {
        if (_loss_told == qb::io::down_reason::user) {
            // disconnect() is already down: what remains is to say so, in order -- unless a connect() since
            // then started another lifecycle, whose held work is not this down's to fail.
            if (_epoch == _user_down_epoch)
                settle_down_(_loss_told, _epoch);
            return;
        }
        if (_loss_epoch != _epoch)
            return; // a failure callback or the hook disconnected or connected: that call owns the state now
        if (!_apart->armed || _stay_down) {
            enter_down_(_loss_told); // no policy, or a disconnect() made by a callback of this loss: it stays down
            return;
        }
        _state      = qb::io::connection_state::reconnecting;
        _recovering = true;
        try {
            ::qb::io::async::coro_scheduler().spawn(run_(_apart->policy, _alive, _epoch));
        } catch (...) {
            end_run_(run_mode::recovery, *_alive, _epoch);
        }
    }

    /// Called from a catch: what was refused is how the attempt ended.
    void
    name_what_was_thrown_() noexcept {
        try {
            throw;
        } catch (std::exception const &thrown) {
            _attempt_error = detail::told_text(thrown.what());
        } catch (...) {
            _attempt_error = "refused";
        }
    }

    /// Called from a catch: an attempt something was refused to -- memory -- is one that failed. Its link goes, and another
    /// attempt may follow (Huly QB-1284).
    [[nodiscard]] attempt_outcome
    attempt_threw_(bool const &alive, std::uint64_t const epoch) {
        if (!alive || epoch != _epoch)
            return attempt_outcome::cancelled;
        name_what_was_thrown_();
        _live_handshake = 0;
        if (!_link_open)
            return attempt_outcome::unreachable;
        drop_link_(qb::io::down_reason::peer);
        return alive && epoch == _epoch ? attempt_outcome::transport_failed : attempt_outcome::cancelled;
    }

    /// Called from a catch: a run something was refused to between two attempts, or before the first, has none left. The
    /// client goes down, and says so to whoever it owes it (Huly QB-1284).
    void
    end_run_(run_mode const mode, bool const &alive, std::uint64_t const epoch) {
        if (!alive || epoch != _epoch)
            return;
        name_what_was_thrown_();
        enter_down_(mode == run_mode::single ? qb::io::down_reason::peer : qb::io::down_reason::retries_exhausted);
    }

    /// The reconnection run: the policy's attempts, until ready, refused, spent or superseded.
    qb::io::async::task<void>
    run_(RetryPolicy policy, std::shared_ptr<bool> alive, std::uint64_t epoch) {
        // A task first runs at the scheduler's next drain, not at spawn(): the client may be gone by then.
        if (!*alive || epoch != _epoch)
            co_return;
        QB_LOG_INFO("[qbm][redis] auto-reconnect starting...");
        bool ok = false;
        try {
            ok = co_await establish_(std::move(policy), run_mode::recovery, alive, epoch, qb::mono_now());
        } catch (...) {
            end_run_(run_mode::recovery, *alive, epoch);
        }
        if (!*alive)
            co_return;
        if (ok) {
            QB_LOG_INFO("[qbm][redis] auto-reconnect succeeded");
        } else {
            QB_LOG_WARN("[qbm][redis] auto-reconnect failed");
        }
    }

    /// The client's own bound of an attempt, which a policy that gives none, or zero or less, takes.
    static constexpr qb::duration default_attempt_timeout = std::chrono::seconds(3);

    [[nodiscard]] static qb::duration
    attempt_timeout_(RetryPolicy const &policy) noexcept {
        return policy.connect_timeout > qb::duration::zero() ? policy.connect_timeout : default_attempt_timeout;
    }

    /// Where the one deadline of an attempt falls: `limit` after it `began` -- an instant never reached for a limit the
    /// clock cannot hold. Every step of the attempt -- the transport, the wait for the last link's end, the handshake --
    /// is bounded by this instant: none starts a clock of its own (Huly QB-1284).
    [[nodiscard]] static qb::mono_time
    attempt_deadline_(qb::mono_time const began, qb::duration const limit) noexcept {
        return limit < qb::mono_time::max() - began ? began + std::chrono::duration_cast<qb::mono_time::duration>(limit) : qb::mono_time::max();
    }

    /// What is left of an attempt before `until`; zero or less: its deadline has fallen. Asked before each step that is
    /// given a duration: qb-io's connector reads one that is not positive as no deadline.
    [[nodiscard]] static qb::duration
    left_until_(qb::mono_time const until) noexcept {
        return std::chrono::duration_cast<qb::duration>(until - qb::mono_now());
    }

    /// A callable a coroutine of the client holds for itself. Its frame may end under the client's own read, when a handler
    /// of that read runs the loop.
    template <typename Hook>
    class held_by_frame {
        connector            &_client;
        std::shared_ptr<bool> _alive;
        Hook                 &_hook;

    public:
        held_by_frame(connector &client, std::shared_ptr<bool> alive, Hook &hook) noexcept
            : _client(client)
            , _alive(std::move(alive))
            , _hook(hook) {}
        held_by_frame(held_by_frame const &)            = delete;
        held_by_frame &operator=(held_by_frame const &) = delete;
        ~held_by_frame() {
            if (_hook && *_alive && _client._ended.in_read()) [[unlikely]]
                _client._ended.let_go(std::make_shared<detail::kept_hook<Hook>>(std::move(_hook)));
        }
    };

    /**
     * @brief The one engine behind every connect form and the reconnection run: attempts until the client is
     *        ready, the handshake is refused, the policy is spent, or the lifecycle is superseded.
     * @param policy The attempts and their backoff (one attempt for a plain connect()).
     * @param mode A plain connect() (its failure is the link's cause), an explicit run (connect_with_retry),
     *             or the reconnection run (state `reconnecting` between attempts).
     * @param began When the first attempt was accepted: its clock starts there, each later attempt's when it begins,
     *              after the back-off. One clock an attempt, the policy's `connect_timeout` long (Huly QB-1284).
     */
    qb::io::async::task<bool>
    establish_(RetryPolicy policy, run_mode mode, std::shared_ptr<bool> alive, std::uint64_t epoch, qb::mono_time began) {
        static thread_local std::mt19937               rng_{std::random_device{}()};
        const held_by_frame<decltype(policy.on_retry)> on_retry{*this, alive, policy.on_retry};
        const auto         between = mode == run_mode::recovery ? qb::io::connection_state::reconnecting : qb::io::connection_state::connecting;
        const qb::duration limit   = attempt_timeout_(policy);
        int                attempt = 0;
        auto               outcome = attempt_outcome::unreachable;
        while (policy.allows_attempt(attempt)) {
            if (!*alive || epoch != _epoch)
                co_return false;
            if (++attempt != 1)
                began = qb::mono_now();
            _state = between;
            try {
                outcome = co_await attempt_(limit, attempt_deadline_(began, limit), alive, epoch);
            } catch (...) {
                outcome = attempt_threw_(*alive, epoch);
            }
            if (!*alive || epoch != _epoch || outcome == attempt_outcome::cancelled)
                co_return false; // disconnect(), a new connect() or destruction owns the state now
            if (outcome == attempt_outcome::ready)
                co_return true;
            if (outcome == attempt_outcome::refused) {
                enter_down_(qb::io::down_reason::handshake_refused);
                co_return false;
            }
            _state = between; // the attempt's link is gone: the run waits, or ends
            if (!policy.allows_attempt(attempt))
                break;
            const qb::duration wait = policy.next_delay(attempt, &rng_);
            notify_(policy.on_retry, "on_retry", attempt, wait);
            if (!*alive || epoch != _epoch)
                co_return false; // on_retry disconnected
            co_await qb::io::async::sleep(wait);
        }
        if (!*alive || epoch != _epoch)
            co_return false;
        if (mode != run_mode::single)
            enter_down_(qb::io::down_reason::retries_exhausted);
        else
            enter_down_(outcome == attempt_outcome::unreachable ? qb::io::down_reason::peer : _loss_cause);
        co_return false;
    }

    /// One attempt: the transport, the wait for the last link's end, then the handshake on the new link, all before
    /// `until` -- the attempt's one deadline, `limit` after it began. A step is given what the steps before it left; with
    /// nothing left the attempt has failed, by its deadline (Huly QB-1284).
    qb::io::async::task<attempt_outcome>
    attempt_(qb::duration limit, qb::mono_time until, std::shared_ptr<bool> alive, std::uint64_t epoch) {
        _attempt_error.clear(); // this attempt's own end says how it ended
        _attempt_failure                 = {};
        const qb::duration for_transport = left_until_(until);
        if (for_transport <= qb::duration::zero()) [[unlikely]]
            co_return out_of_time_(); // before it ran: nothing was dialled
        transport_awaiter connecting{*this, for_transport};
        auto              sock = co_await connecting;
        if (!*alive || epoch != _epoch)
            co_return attempt_outcome::cancelled; // the socket closes with this frame
        if (!sock.is_open()) {
            // _loss_cause is left alone: it may be the last link's, whose end a frame below has yet to tell.
            _attempt_error   = "connection / TLS handshake failed";
            _attempt_failure = std::move(connecting._failure);
            co_return attempt_outcome::unreachable;
        }
        // Never over a link whose teardown is owed or running: a caller that ended its link from that link's own
        // reply handler and then ran the loop is still on the stack, and `on(disconnected)` has not run. The wait is
        // the attempt's too: once its deadline has fallen the attempt is over, whatever holds the link then.
        const bool link_ended = co_await link_ended_awaiter{*this, until};
        if (!*alive || epoch != _epoch)
            co_return attempt_outcome::cancelled; // the socket closes with this frame
        if (!link_ended) {
            _attempt_error = "connect timed out: the last link's teardown was not over at the attempt's deadline";
            co_return attempt_outcome::unreachable; // the socket closes with this frame: nothing was written on it
        }
        const qb::duration for_handshake = left_until_(until);
        if (for_handshake <= qb::duration::zero()) [[unlikely]]
            co_return out_of_time_(); // the socket closes with this frame: nothing was written on it
        install_link_(std::move(sock));
        co_return co_await handshake_(limit, for_handshake, alive, epoch);
    }

    /// An attempt whose deadline fell between two of its steps, before a link of its own was installed.
    [[nodiscard]] attempt_outcome
    out_of_time_() {
        _attempt_error = "connect timed out";
        return attempt_outcome::unreachable;
    }

    /// Whether the handshake has anything to do beyond the transport.
    [[nodiscard]] bool
    handshake_has_steps_() {
        return _hs_resp3 || _hs_password || _hs_db || _hs_hook || derived().has_session_to_replay_();
    }

    /// The attempt's deadline, armed for what the steps before the handshake left of it (`left`; `limit`: the whole, what
    /// the log says): an attempt that is still handshaking when it falls is a transport failure, and one whose deadline
    /// there is no memory to wait for ends at once (Huly QB-1284).
    qb::io::async::task<void>
    handshake_deadline_(std::uint64_t id, qb::duration limit, qb::duration left, std::shared_ptr<bool> alive) {
        if (!*alive)
            co_return;
        bool waited = true;
        try {
            co_await qb::io::async::sleep(left);
        } catch (...) { // std::bad_alloc
            waited = false;
        }
        if (!*alive || _live_handshake != id)
            co_return;
        if (waited)
            QB_LOG_WARN("[qbm][redis] the connection was not ready within " << qb::detail::to_ev_seconds(limit)
                                                                            << "s of its attempt's beginning; dropping the link");
        else
            QB_LOG_CRIT("[qbm][redis] no memory for the deadline of the handshake; dropping the link");
        _attempt_error = detail::told_text(waited ? "handshake timed out" : "no memory for the deadline of the handshake");
        drop_link_(qb::io::down_reason::peer);
    }

    /**
     * @brief The handshake on a fresh link: the protocol's, the user's hook, the derived class's replay.
     * @details Each step writes through a `handshake_client` that only this handshake can use. A reply that
     *          comes back as a server error refuses the handshake for good -- unless it is a transient one
     *          (LOADING, BUSY, TRYAGAIN, MASTERDOWN), which drops the link and lets the run try again. A link
     *          lost on the way, or past the attempt's deadline -- `left` from here, of the `limit` the attempt began
     *          with --, is a transport failure whatever the step said.
     */
    qb::io::async::task<attempt_outcome>
    handshake_(qb::duration limit, qb::duration left, std::shared_ptr<bool> alive, std::uint64_t epoch) {
        const std::uint64_t id = ++_handshake_seq;
        _live_handshake        = id;
        // An adopted link may be lost before this first runs, and ready would then never be left: judged below, as a step is.
        if (_link_open && !handshake_has_steps_()) {
            enter_ready_();
            co_return attempt_outcome::ready;
        }
        ::qb::io::async::coro_scheduler().spawn(handshake_deadline_(id, limit, left, alive));
        handshake_client hs{derived(), alive, id};
        // Judges one step: nullopt when the handshake may go on, else how this attempt ends.
        auto judge = [&](bool ok, bool had_reply, std::string const &error) -> std::optional<attempt_outcome> {
            if (!*alive || epoch != _epoch)
                return attempt_outcome::cancelled;
            if (_live_handshake != id || !_link_open) {
                if (_attempt_error.empty()) // the link went away under the step; a deadline said its own
                    _attempt_error = _loss_cause == qb::io::down_reason::protocol ? "protocol error in the server's answer" : "disconnected";
                return attempt_outcome::transport_failed;
            }
            if (ok)
                return std::nullopt;
            if (had_reply && is_transient_error_(error)) {
                _attempt_error = error;
                drop_link_(qb::io::down_reason::peer);
                return *alive ? attempt_outcome::transport_failed : attempt_outcome::cancelled; // its failures may destroy the client
            }
            _refusal        = error.empty() ? std::string{"refused"} : error;
            _live_handshake = 0;
            return attempt_outcome::refused;
        };
        if (_hs_resp3) {
            // HELLO 3 carries the credentials when there are some: one round trip, and the server answers
            // in RESP3 from the reply on.
            auto r = _hs_password ? co_await hs.template command<qb::json>("HELLO", "3", "AUTH", _hs_user.value_or("default"), *_hs_password)
                                  : co_await hs.template command<qb::json>("HELLO", "3");
            if (auto end = judge(r.ok(), r.raw() != nullptr, r.error()))
                co_return finish_attempt_(*end);
        } else if (_hs_password) {
            auto r = _hs_user ? co_await hs.auth(*_hs_user, *_hs_password) : co_await hs.auth(*_hs_password);
            if (auto end = judge(r.ok(), r.raw() != nullptr, r.error()))
                co_return finish_attempt_(*end);
        }
        if (_hs_db) {
            auto r = co_await hs.select(*_hs_db);
            if (auto end = judge(r.ok(), r.raw() != nullptr, r.error()))
                co_return finish_attempt_(*end);
        }
        handshake_hook                      hook; // ends with this frame: a hook may own the last reference to the client
        const held_by_frame<handshake_hook> hook_end{*this, alive, hook};
        if (_hs_hook) {
            // A copy: the hook may be replaced while it runs, and the closure it calls must outlive it.
            hook                = _hs_hook->value;
            bool        verdict = false;
            std::string why;
            try {
                verdict = co_await hook(hs);
            } catch (const std::exception &ex) {
                why = ex.what();
            } catch (...) {
                why = "the handshake hook threw";
            }
            if (auto end = judge(verdict, false, why.empty() ? std::string{"the handshake hook refused the connection"} : why))
                co_return finish_attempt_(*end);
        }
        if (derived().has_session_to_replay_()) {
            const std::optional<std::string> error = co_await derived().replay_session_(hs);
            if (auto end = judge(!error, error.has_value(), error.value_or(std::string{})))
                co_return finish_attempt_(*end);
        }
        if (auto end = judge(true, false, {}))
            co_return finish_attempt_(*end);
        enter_ready_();
        co_return attempt_outcome::ready;
    }

    /// An attempt that ends before ready leaves no handshake live and, if it refused, no link either.
    attempt_outcome
    finish_attempt_(attempt_outcome outcome) {
        if (outcome == attempt_outcome::cancelled)
            return outcome;
        _live_handshake = 0;
        if (outcome == attempt_outcome::refused)
            drop_link_(qb::io::down_reason::peer);
        return outcome;
    }

    /// Start a lifecycle from idle or down, or say why not.
    [[nodiscard]] bool
    begin_lifecycle_() {
        if (_state != qb::io::connection_state::idle && _state != qb::io::connection_state::down)
            return false; // a connection, a handshake or a run is in progress: it owns the state

        derived().on_lifecycle_start_(); // first: refused its memory, no lifecycle has begun
        ++_epoch;
        _refusal.clear();
        _attempt_error.clear();
        _attempt_failure = {};
        _stay_down       = false;
        _state           = qb::io::connection_state::connecting;
        return true;
    }

    /// `began`: when the connect() was accepted -- its attempt's clock starts there, not when this first runs.
    qb::io::async::task<void>
    connect_flow_(RetryPolicy policy, std::shared_ptr<connect_completion> done, std::shared_ptr<bool> alive, std::uint64_t epoch,
                  qb::mono_time began) {
        bool ok = false;
        try {
            ok = co_await establish_(std::move(policy), run_mode::single, alive, epoch, began);
        } catch (...) {
            end_run_(run_mode::single, *alive, epoch);
        }
        if (*alive && _connect_told.lock() == done)
            _connect_told.reset();        // answered: what ends the client down later is no word on this connect
        if (!ok && done->message.empty()) // its attempt did not end the client down: another call, or the client's end, did
            done->message = detail::told_text([&]() -> std::string {
                if (!*alive)
                    return "the client was destroyed";
                return _state == qb::io::connection_state::down ? down_text_(_down_reason) : std::string{"superseded by another connect()"};
            });
        settle_(done, ok && *alive);
    }

    /// Whether the client has a session to answer a connect() with: ready, and its link not dropped. A link dropped while it is
    /// read -- a one-way batch not honoured, a command timeout met under a handler that runs the loop -- is torn down once
    /// that read is over, and the client reads `ready` until then (Huly QB-1308).
    [[nodiscard]] bool
    in_session_() const noexcept {
        return _state == qb::io::connection_state::ready && _link_open;
    }

    /// connect_with_retry(): on_retry may own the last reference to the client, and ends once on its way to this frame. A
    /// ready client is answered as a connect() answers it; the address is the run's once the run has begun.
    qb::io::async::task<bool>
    connect_run_(std::shared_ptr<bool> alive, std::optional<qb::io::uri> uri, RetryPolicy policy) {
        if (!*alive)
            co_return false;
        if (in_session_())
            co_return !uri || own_address_(*uri);
        if (!begin_lifecycle_())
            co_return false;
        if (uri)
            _uri = *std::move(uri);
        const auto epoch = _epoch;
        bool       ok    = false;
        try {
            ok = co_await establish_(std::move(policy), run_mode::run, alive, epoch, qb::mono_now());
        } catch (...) {
            end_run_(run_mode::run, *alive, epoch);
        }
        co_return ok;
    }

    /// Start one connect() attempt for `done`, to `uri` if it is given one; false when the client was busy or ready (nothing
    /// started, nothing of the client changed). The address is installed once the attempt is admitted: its flow reads it
    /// from the loop.
    bool
    begin_connect_(qb::duration timeout, std::shared_ptr<connect_completion> done, std::optional<qb::io::uri> uri = std::nullopt) {
        const auto before = _state;
        if (!begin_lifecycle_())
            return false;
        try {
            auto policy = RetryPolicy{}.with_max_attempts(1).with_connect_timeout(timeout);
            ::qb::io::async::coro_scheduler().spawn(connect_flow_(std::move(policy), done, _alive, _epoch, qb::mono_now()));
        } catch (...) {
            _state = before; // the caller is told by what is thrown: nothing was started
            throw;
        }
        _connect_told = std::move(done);
        if (uri)
            _uri = *std::move(uri);
        return true;
    }

    /// The first part of its address in which `given` differs from the one this client's session was made for -- what a
    /// connection is made from: the family, then the host, whatever its case, and the port, or the name of a Unix socket
    /// --, or null. The scheme, and what else a URI carries, make no other session.
    [[nodiscard]] char const *
    address_differs_(qb::io::uri const &given) const noexcept {
        if (given.af() != _uri.af())
            return "family";
        if (given.af() == AF_UNIX)
            return given.path() == _uri.path() && given.host() == _uri.host() ? nullptr : "path";
        const auto folded = [](char const c) noexcept {
            return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
        };
        const auto host = given.host(), own = _uri.host();
        if (host.size() != own.size()
            || !std::equal(host.begin(), host.end(), own.begin(), [&](char const a, char const b) { return folded(a) == folded(b); }))
            return "host";
        return given.u_port() == _uri.u_port() ? nullptr : "port";
    }

    /// A connect form given an address on a READY client: null when it is the address the session was made for; else the
    /// part that differs, the form refused and the refusal logged -- never a session ended, nor a `true` said of another
    /// server.
    [[nodiscard]] char const *
    refused_address_(qb::io::uri const &given) const {
        char const *const part = address_differs_(given);
        if (part != nullptr)
            QB_LOG_WARN("[qbm][redis] connect() on a ready client made for another address ("
                        << part << " differs): refused, the session left as it is");
        return part;
    }
    [[nodiscard]] bool
    own_address_(qb::io::uri const &given) const {
        return refused_address_(given) == nullptr;
    }

    /// What a connect form refused at once says of itself: no attempt was made, the client is as it was.
    static constexpr char const *busy_text = "a connection, a handshake or a run is already in progress";

protected:
    connector() = default;
    /// Not from a callback that a read of the client runs: that read goes on with it. A callback that calls `exit()` never
    /// returns to its read, and a client with static storage ends after the thread's loop: that is allowed.
    ~connector() {
        assert(!(_ended.in_read() && qb::io::async::detail::thread_loop().phase == qb::io::async::detail::thread_loop_phase::alive)
               && "a client destroyed directly from its own callback, and the read that runs it goes on with it: "
                  "let the callback own the last reference, or call disconnect() and destroy the client once the callback has returned");
        *_alive = false;
    }

    /// Set a hook the client holds by pointer: the new one is moved before the client is touched, the one it replaces ends
    /// after. Either may own the last reference to the client.
    template <typename Hook>
    void
    set_hook_(detail::hook_of<Hook> &kept, std::type_identity_t<Hook> &&hook) {
        const client_life<Hook> life{*this};
        auto                    next = std::make_shared<detail::kept_hook<Hook>>(std::move(hook));
        if (!life) [[unlikely]]
            return;
        kept.swap(next);
        _ended.let_go(std::move(next));
    }

    /// Take a hook off.
    template <typename Hook>
    void
    drop_hook_(detail::hook_of<Hook> &kept) {
        _ended.let_go(std::exchange(kept, nullptr));
    }

    /// Let go of a share of something the client was given.
    void
    let_go_(std::shared_ptr<detail::shared_callable> callable) noexcept {
        _ended.let_go(std::move(callable));
    }

    /// Tell a handler the one reply of its command, read from the server. It ends once the read is over.
    void
    complete_(std::unique_ptr<IReply> &handler, std::unique_ptr<ReplyValue> &reply) {
        handler.release()->complete(reply, &_ended);
    }

    /// Ends, with its scope, the handler of a command that is told without a reply of the server: its callback has run, and
    /// may have destroyed the client.
    class last_call {
        connector               &_client;
        std::shared_ptr<bool>    _alive;
        std::unique_ptr<IReply> &_handler;

    public:
        last_call(connector &client, std::unique_ptr<IReply> &handler) noexcept
            : _client(client)
            , _alive(client._alive)
            , _handler(handler) {}
        last_call(last_call const &)            = delete;
        last_call &operator=(last_call const &) = delete;
        ~last_call() {
            if (_handler && *_alive)
                _handler.release()->end(_client._ended);
        }
    };

    // The derived class's part of the lifecycle. A derived class that needs one declares its own, which hides
    // the default; the connector calls them through derived().
    /// A connect() leaves idle or down: the session of a new lifecycle begins.
    void
    on_lifecycle_start_() {}
    /// Whether the handshake has a session to replay (a consumer's subscriptions).
    [[nodiscard]] bool
    has_session_to_replay_() const noexcept {
        return false;
    }
    /// Replay the session through the handshake's handle: nullopt once done, else the server's refusal.
    qb::io::async::task<std::optional<std::string>>
    replay_session_(handshake_client &) {
        co_return std::nullopt;
    }

    explicit connector(qb::io::uri uri)
        : _uri{std::move(uri)} {}

    /**
     * @brief Liveness token shared with deferred work (timers, watchers).
     *
     * Captured by value before any suspension so a callback that fires after
     * the client has been destroyed can detect it and no-op instead of
     * touching freed memory. Set to `false` by ~connector().
     */
    [[nodiscard]] std::shared_ptr<bool>
    connector_alive() const noexcept {
        return _alive;
    }

    /**
     * @brief The handler of a callback, made with the client's life held (`client_life`).
     * @return Null when the callback's own end destroyed the client: the caller returns, and touches nothing of it.
     */
    template <typename Handler, typename Func, typename... More>
    [[nodiscard]] std::unique_ptr<Handler>
    handler_of_(Func &&func, More &&...more) const {
        const client_life<Func> life{*this};
        auto                    handler = std::make_unique<Handler>(std::forward<Func>(func), std::forward<More>(more)...);
        if (!life) [[unlikely]]
            handler.reset();
        return handler;
    }

    /// Whether frames of the installed link are still dispatched (false once its teardown began).
    [[nodiscard]] bool
    link_open_() const noexcept {
        return _link_open;
    }

    /**
     * @brief The link a function is telling something of, kept across the callbacks it runs.
     * @details One thing read may have several callbacks -- a gap marker, then the message behind it. `holds()` is false
     *          once one of them has ended that link, brought the next one up and waited for it, or destroyed the client:
     *          what is left of that read is then told to nobody, and nothing of the client is read.
     */
    class told_link {
        connector const      &_client;
        std::shared_ptr<bool> _alive;
        std::uint32_t         _link;

    public:
        explicit told_link(connector const &client) noexcept
            : _client(client)
            , _alive(client._alive)
            , _link(client._links) {}

        [[nodiscard]] bool
        holds() const noexcept {
            return *_alive && _client._link_open && _client._links == _link;
        }
    };

    [[nodiscard]] told_link
    told_link_() const noexcept {
        return told_link{*this};
    }

    /// Whether work flows: the derived classes hold or fail what is submitted otherwise.
    [[nodiscard]] bool
    ready_() const noexcept {
        return _state == qb::io::connection_state::ready;
    }

    /// Whether work submitted now waits for ready (a connection, a handshake or a run is in progress).
    [[nodiscard]] bool
    holding_() const noexcept {
        return _state == qb::io::connection_state::connecting || _state == qb::io::connection_state::handshaking
               || _state == qb::io::connection_state::reconnecting;
    }

    /// The failure of work submitted while the client cannot send it: idle, or down for its reason.
    [[nodiscard]] std::string
    refusal_text_() const {
        return _state == qb::io::connection_state::idle ? std::string{"not connected"} : down_text_(_down_reason);
    }

    /// Whether a connection reached ready before: the next one follows a gap in a consumer's stream.
    [[nodiscard]] bool
    ever_ready_() const noexcept {
        return _ever_ready;
    }

    /// Whether the handshake `id` is the one writing on the link now.
    [[nodiscard]] bool
    handshake_live_(std::uint64_t id) const noexcept {
        return id != 0 && _live_handshake == id && _link_open;
    }

    /// The command timeout fell: met under a handshake, it is how the attempt ends, and what the work given to the client
    /// afterwards fails with -- as what waited meanwhile did, with its own timeout.
    void
    name_attempt_timeout_() {
        if (_live_handshake != 0)
            _attempt_error = detail::told_text("command timed out");
    }

    /// Drop the link as the client's own decision (the command watchdog): recoverable, cause `peer`.
    void
    drop_unresponsive_link_() noexcept {
        drop_link_(qb::io::down_reason::peer);
    }

    /**
     * @brief Fail a handler on the next loop pass, never inside the call that submitted it.
     * @details Work submitted while the client is idle or down cannot wait for anything: it fails at once,
     *          but from the loop -- a failure callback that submits again would otherwise recurse without
     *          bound. A client destroyed meanwhile discards the handler uninvoked, as it does its pending
     *          replies.
     */
    void
    fail_soon_(std::unique_ptr<IReply> handler, std::string reason) {
        auto shared = std::make_shared<std::unique_ptr<IReply>>(std::move(handler));
        qb::io::async::defer([alive = _alive, shared, reason = std::move(reason), this]() {
            if (!*alive)
                return;
            --_failing_soon;
            const last_call last{*this, *shared};
            try {
                (*shared)->fail_unsent(reason);
            } catch (const std::exception &ex) {
                QB_LOG_WARN("[qbm][redis] callback error: " << ex.what());
            } catch (...) {
                QB_LOG_WARN("[qbm][redis] callback threw a non-std exception");
            }
        });
        ++_failing_soon; // once the loop has it: await() waits for this count
    }

    /// Failures fail_soon_() scheduled and the loop has not run yet (await() drains them too).
    std::size_t _failing_soon = 0;

    /**
     * @brief The pump of `await()`, the client's and the consumer's: non-blocking passes of the thread's loop while
     *        `waiting()`, or until the client is destroyed under it.
     * @details Called from a frame of a link that has ended -- a reply handler that called `disconnect()`, a failure
     *          callback, the `on_disconnected` hook --, a wait for the next link, or for what was in flight on that one,
     *          first ends the old link (`end_old_link_()`): its teardown would otherwise wait for the caller, and the caller
     *          for it. While the old link's read pass is on the stack the io dispatches nothing of this client: the next
     *          link is served from here (`serve_link_()`).
     *
     *          A pump makes the loop forget a break asked while it runs -- every pass begins by clearing it -- so it
     *          ends by saying it again, as qb-io's own pumps do (`listener::relay_break()`, qb, Huly QB-1246): called from a
     *          watcher's handler of a main loop (`async::run()`), a `break_parent()` another handler asked meanwhile still
     *          ends that loop when the handler returns.
     *
     *          Under a coroutine these passes resume no other. A connection, its handshake and a reconnection run are
     *          coroutines: what the client holds until it is ready would never leave, and a Debug build says so.
     */
    template <typename Waiting>
    void
    pump_while_(Waiting &&waiting) {
        const auto alive = _alive;
        while (*alive && waiting()) {
            assert(!(derived().holds_commands_() && under_a_coroutine_())
                   && "await() from a coroutine, with a command held until the client is ready: the connection is a coroutine too, "
                      "and waits for this one, so the command never leaves. co_await the command instead");
            if (_link_ending && (holding_() || derived().has_in_flight_())) [[unlikely]] {
                end_old_link_();
                continue;
            }
            if (_dispatch_held) [[unlikely]] {
                serve_link_();
                if (!*alive)
                    break;
            }
            qb::io::async::listener::current.run(EVRUN_NOWAIT);
        }
        qb::io::async::listener::current.relay_break();
    }

    /// Whether the thread's scheduler is resuming a coroutine, or a callback one of them runs.
    [[nodiscard]] static bool
    under_a_coroutine_() noexcept {
        auto const *const scheduler = qb::io::async::detail::thread_loop().scheduler;
        return scheduler != nullptr && scheduler->is_draining_ready();
    }

    /// The counts, for the derived class's paths (Huly QB-134).
    [[nodiscard]] qb::redis::stats &
    stats_mut_() noexcept {
        return _stats;
    }

    /**
     * @brief Serialize one command into `pipe`: all of it, or nothing.
     * @details `put_in_pipe()` writes the RESP array header, then each argument, and an argument that
     *          cannot be written throws -- one over `REDIS_MAX_STRING_SIZE` throws `SecurityError` -- with
     *          the header and the arguments before it already in `pipe`. That partial frame used to stay:
     *          the next command went out behind it, and the server's replies no longer matched the reply
     *          FIFO (Huly QB-255). Here `pipe` is put back as it was, and the reason returned for the
     *          caller to fail the command with. Writing to a pipe sends nothing, so a handler queued after
     *          this call still precedes any reply.
     * @return Why the command could not be serialized; empty when it was.
     */
    template <typename... Args>
    [[nodiscard]] static std::optional<std::string>
    serialize_into_(qb::allocator::pipe<char> &pipe, Args &&...args) {
        const std::size_t before = pipe.size();
        try {
            put_in_pipe(pipe, std::forward<Args>(args)...);
        } catch (std::exception const &e) {
            pipe.free_back(pipe.size() - before);
            return std::string{e.what()};
        } catch (...) {
            pipe.free_back(pipe.size() - before);
            return std::string{"the command could not be serialized"};
        }
        return std::nullopt;
    }

    /**
     * @brief serialize_into_(), then `keep(bytes)`, which records who the command's reply is for: both, or neither.
     * @details What `keep` throws leaves here, the bytes taken back. Left in the pipe, a command nobody waits for would
     *          have given its reply to the one behind it (Huly QB-1284). `keep` leaves the handler to its caller when it
     *          throws: the end of a callback may destroy the client, whose pipe this is.
     */
    template <typename Keep, typename... Args>
    [[nodiscard]] static std::optional<std::string>
    serialize_kept_(qb::allocator::pipe<char> &pipe, Keep &&keep, Args &&...args) {
        const std::size_t before = pipe.size();
        auto              error  = serialize_into_(pipe, std::forward<Args>(args)...);
        if (!error) [[likely]]
            keep_or_take_back_(pipe, before, keep);
        return error;
    }

    /// `keep(bytes)`, for what was written in `pipe` past `before`: thrown, what was written is taken back.
    template <typename Keep>
    static void
    keep_or_take_back_(qb::allocator::pipe<char> &pipe, std::size_t const before, Keep &keep) {
        try {
            keep(pipe.size() - before);
        } catch (...) {
            pipe.free_back(pipe.size() - before);
            throw;
        }
    }

    /// serialize_kept_(out()), then arm the writer: the command leaves with the next write.
    template <typename Keep, typename... Args>
    [[nodiscard]] std::optional<std::string>
    try_put_command(Keep &&keep, Args &&...args) {
        auto error = serialize_kept_(this->out(), std::forward<Keep>(keep), std::forward<Args>(args)...);
        if (!error)
            this->ready_to_write();
        return error;
    }

    /// Move the first `bytes` of `held` (a held command, serialized when it was submitted) onto the link, then `keep()`:
    /// both, or neither.
    template <typename Keep>
    void
    put_held_bytes_(qb::allocator::pipe<char> &held, std::size_t bytes, Keep &&keep) {
        auto &out = this->out();
        if (bytes != 0)
            std::memcpy(out.allocate_back(bytes), held.begin(), bytes);
        try {
            keep();
        } catch (...) {
            out.free_back(bytes);
            throw;
        }
        held.free_front(bytes);
    }

    /// Arm the writer: what was put on the link leaves with the next write.
    void
    arm_write_() {
        this->ready_to_write();
    }

    /// Whether `now` past `since` is past the command timeout `limit` (held work's deadline).
    [[nodiscard]] static qb::duration
    held_wait_(qb::mono_time since, qb::duration limit) noexcept {
        const auto due = since + std::chrono::duration_cast<qb::mono_time::duration>(limit);
        const auto now = qb::mono_now();
        return due > now ? std::chrono::duration_cast<qb::duration>(due - now) : qb::duration::zero();
    }

public:
    /**
     * @struct connect_awaiter
     * @brief Coroutine awaiter for async connection (`co_await connect()`): `true` once the client is ready.
     * @details Resolves when the connection's handshake is done -- `true`, the client `ready` -- or when the
     *          attempt failed, was refused, or was superseded by `disconnect()` -- `false`, the client `down`
     *          (or owned by the call that superseded it). A failed attempt leaves it `down` for the link's cause,
     *          what it held and what is submitted after failing with `connect failed -- the attempt: ` and how
     *          that attempt ended (Huly QB-1283). Resolves `false` at once when a connection, a
     *          handshake or a reconnection run is already in progress, and `true` at once on a client that is
     *          already ready (Huly QB-1284; it answered `false`, as of a lost connection).
     *
     *          Each await answers of the client as it is then (Huly QB-1308), and nothing of the client changes before an
     *          attempt begins. A form given an address keeps it for all its awaits: on a ready client it answers `true`
     *          only when the address is the one the session was made for -- its host, whatever its case, and its port, or
     *          the name of its Unix socket --, else `false`, logged naming what differs, the session left as it is; on a
     *          client idle or down it dials that address, which becomes the client's when the attempt begins. Made while
     *          a connection, a handshake or a run is in progress it is refused there and then: it answers `false`
     *          whenever it is awaited, until an await finds the client ready. A named awaiter says why it answered
     *          `false`: `error()`, `message()`. Neither copyable nor movable: an awaiter's completion is its own, and a
     *          copy would settle the original's (QB-1000).
     */
    struct connect_awaiter {
        connector                          &_client;
        qb::duration                        _timeout;
        std::shared_ptr<connect_completion> _done;             ///< of the last await, when it asked for an attempt
        std::optional<qb::io::uri>          _uri;              ///< the address of its attempts, the client's once one begins
        std::string                         _refused;          ///< why it answers `false` with no attempt asked for
        bool                                _made_busy{false}; ///< refused by the call, until an await finds the client ready
        qb::io::async::detail::foreign_wait _wake{};           ///< of a coroutine type of the program: its wake's place, and its wake

        explicit connect_awaiter(connector &client, qb::duration timeout = std::chrono::seconds(3))
            : _client(client)
            , _timeout(timeout) {}
        connect_awaiter(connector &client, qb::io::uri uri, qb::duration timeout = std::chrono::seconds(3))
            : _client(client)
            , _timeout(timeout)
            , _uri(std::move(uri)) {
            if (client.in_session_() || client._state == qb::io::connection_state::idle || client._state == qb::io::connection_state::down)
                return;
            _refused   = busy_text; // its address cannot be the attempt's in progress
            _made_busy = true;
        }
        connect_awaiter(connect_awaiter const &)            = delete;
        connect_awaiter(connect_awaiter &&)                 = delete;
        connect_awaiter &operator=(connect_awaiter const &) = delete;
        connect_awaiter &operator=(connect_awaiter &&)      = delete;

        ~connect_awaiter() {
            if (_done)
                _done->waiter = {}; // a frame destroyed while connecting is never resumed
        }

        /// Never: await_suspend() decides, and resumes at once when there is nothing to wait for.
        bool
        await_ready() const noexcept {
            return false;
        }

        template <typename Promise>
        bool
        await_suspend(std::coroutine_handle<Promise> h) {
            qb::io::async::track_suspension(h, "redis connect");
            _done.reset(); // what an earlier await was answered is no word on this one
            if (_client.in_session_()) {
                char const *const part = _uri ? _client.refused_address_(*_uri) : nullptr;
                _made_busy             = false;
                _refused.clear();
                if (part != nullptr)
                    _refused = std::string{"the client is ready for another address ("} + part + " differs): the session is left as it is";
                return false;
            }
            if (_made_busy)
                return false;
            _refused.clear();
            _wake.prepare(h);
            _done         = std::make_shared<connect_completion>();
            _done->waiter = h;
            if (_client.begin_connect_(_timeout, _done, _uri)) // a copy: each await dials the address it was given (Huly QB-1308)
                return true;
            _done->waiter  = {};
            _done->message = busy_text;
            return false; // busy: resolves false at once
        }

        bool
        await_resume() noexcept {
            _wake.resumed();
            return _done ? _done->ok : _refused.empty(); // no completion: no attempt was asked for
        }

        /**
         * @brief Why the connect answered `false`, when the transport of its attempt is what failed (Huly QB-1284): what
         *        qb-io's connect answers for it (`qb::io::async::tcp::connect`'s `error()`) -- the system's error of the
         *        attempt (a refusal, ETIMEDOUT), what TLS recorded of a handshake that failed, the resolver's answer.
         * @return Empty when it answered `true`, before it has answered, and for a `false` the transport did not make: a
         *         handshake the server refused or did not finish, a `disconnect()`, a refusal of the call itself (an
         *         attempt in progress, another address on a ready client). `message()` says those. Read on a named
         *         awaiter: `auto connecting = redis.connect(); if (!co_await connecting) log(connecting.message());`.
         */
        [[nodiscard]] std::error_code
        error() const noexcept {
            return _done ? _done->error : std::error_code{};
        }

        /**
         * @brief Why the connect answered `false`, in words: what the work the client held fails with -- `connect failed
         *        -- the attempt: ` and how the attempt ended, `handshake refused: ` and the server's answer, `disconnected`
         *        for a `disconnect()` --, followed by the transport's own reason when it has one (OpenSSL's, the
         *        resolver's); or why the call was refused at once. Of its last await: empty when that answered `true`, and
         *        until it has answered -- a form refused when it was made says so from then.
         */
        [[nodiscard]] std::string const &
        message() const noexcept {
            return _done ? _done->message : _refused;
        }
    };

    /**
     * @brief Connect, then run the handshake (co_awaitable): `true` once the client is ready -- at once on a client that
     *        already is. See `connect_awaiter` for the forms given an address.
     */
    [[nodiscard]] connect_awaiter
    connect() {
        return connect_awaiter{*this};
    }
    [[nodiscard]] connect_awaiter
    connect(qb::io::uri uri) {
        return connect_awaiter{*this, std::move(uri)};
    }
    [[nodiscard]] connect_awaiter
    connect(qb::duration timeout) {
        return connect_awaiter{*this, timeout};
    }
    [[nodiscard]] connect_awaiter
    connect(qb::io::uri uri, qb::duration timeout) {
        return connect_awaiter{*this, std::move(uri), timeout};
    }

    void
    set_uri(qb::io::uri uri) noexcept {
        _uri = std::move(uri);
    }

    /**
     * @brief Connect with exponential-backoff retry: the policy's attempts, each a transport connect and a
     *        handshake, until the client is ready.
     *
     * Attempt 1 is immediate; between attempts the run sleeps the policy's `next_delay()` (jittered), and
     * calls `on_retry(attempt, next_delay)` first. A handshake the server refuses ends the run at once,
     * `down` with `handshake_refused`; a spent policy ends it `down` with `retries_exhausted`, held and later
     * work failing with `reconnection attempts exhausted -- the last attempt: ` and how that attempt ended
     * (Huly QB-1283). Resolves
     * `false` at once when a connection, a handshake or a run is already in progress, and `true` at once, with no
     * run, on a client that is already ready -- with an address, only when it is the session's own, as `connect(uri)`
     * answers (Huly QB-1284). The address is the client's once the run has begun. Liveness-safe: if the
     * client is destroyed while suspended, the task exits cleanly without touching `*this`.
     *
     * @param policy Retry/backoff configuration (defaults: unlimited attempts).
     * @return A task yielding `true` once the client is ready, `false` otherwise.
     */
    qb::io::async::task<bool>
    connect_with_retry(RetryPolicy policy = RetryPolicy{}) {
        auto alive = _alive;
        return connect_run_(std::move(alive), std::nullopt, std::move(policy));
    }

    qb::io::async::task<bool>
    connect_with_retry(qb::io::uri uri, RetryPolicy policy = RetryPolicy{}) {
        auto alive = _alive;
        return connect_run_(std::move(alive), std::move(uri), std::move(policy));
    }

    /**
     * @brief Callback connect: `func(true)` once the client is ready, `func(false)` when the attempt failed,
     *        was refused or superseded -- always from the loop, never inside this call. `func` is copied when it is given
     *        by name, whatever its class.
     * @details A client destroyed meanwhile never calls `func` (the completion is the client's). On a client that is
     *          already ready `func` is told `true` -- with @p uri, only when it is the address the session was made
     *          for, and only while that session lasts until `func` is called; else `false`, logged, the session left as
     *          it is -- and `false` while a connection, a handshake or a run is in progress: what the awaitable forms
     *          answer (`connect_awaiter`).
     */
    template <std::invocable<bool> Func>
    void
    connect(Func &&func, qb::io::uri uri, qb::duration timeout = std::chrono::seconds(3)) {
        connect_told_(std::forward<Func>(func), std::optional<qb::io::uri>{std::move(uri)}, timeout);
    }

    template <std::invocable<bool> Func>
    void
    connect(Func &&func, qb::duration timeout = std::chrono::seconds(3)) {
        connect_told_(std::forward<Func>(func), std::nullopt, timeout);
    }

    [[nodiscard]] qb::io::uri const &
    uri() const noexcept {
        return _uri;
    }

private:
    /**
     * @brief Let go of `left`, the `on_retry` of a policy that has just been replaced or disarmed. It may own the last
     *        reference to the client.
     * @details Outside the client's read it stays where it is, and ends with the call that left it: the last thing that
     *          call does. Under that read it must not end before the read is over -- the frames below go on with the
     *          client --: it is handed to the list that ends what the client was given, in a node the client has had
     *          since it was made, so no memory is asked. A second one left under the same read asks for a node of its
     *          own; refused that memory, it ends with the call.
     */
    void
    retire_(decltype(RetryPolicy::on_retry) &left) noexcept {
        if (!left || !_ended.in_read()) [[likely]]
            return;
        auto &node = _apart->retired;
        if (!node.block) {
            node.hook.swap(left);
            node.block = _apart;
            _ended.take(node);
            return;
        }
        try {
            _ended.let_go(std::make_shared<detail::kept_hook<decltype(RetryPolicy::on_retry)>>(std::move(left)));
        } catch (...) { // std::bad_alloc: it ends with the call
        }
    }

    /// The callback forms of connect(): `func` is told from the loop what the awaitable forms answer.
    template <typename Func>
    void
    connect_told_(Func &&func, std::optional<qb::io::uri> uri, qb::duration timeout) {
        auto done     = std::make_shared<connect_completion>();
        auto alive    = connector_alive();
        auto callable = std::make_shared<std::decay_t<Func>>(std::forward<Func>(func));
        if (!*alive) [[unlikely]]
            return; // the callback's own end destroyed the client
        done->callback = [callable](bool ok) {
            (*callable)(ok);
        };
        done->client = this;
        done->alive  = std::move(alive);
        bool answer  = false; // busy: nothing is started
        if (in_session_())
            answer = !uri || own_address_(*uri);
        else if (begin_connect_(timeout, done, std::move(uri)))
            return;
        // `true` was said of the session there was at the call, and that session may have ended since (Huly QB-1308).
        qb::io::async::defer(
            [this, done, answer, epoch = _epoch]() { settle_(done, answer && *done->alive && epoch == _epoch && in_session_()); });
    }

public:
    /** @brief The octets read from the server since the client was made, whoever ran the pass: the loop, or `await()`. */
    [[nodiscard]] std::size_t
    bytes_read() const noexcept {
        return qb::io::async::io<connector<QB_IO_, Derived>>::bytes_read() + _own_read;
    }
    /** @brief The octets written to the server, counted as `bytes_read()` counts. */
    [[nodiscard]] std::size_t
    bytes_written() const noexcept {
        return qb::io::async::io<connector<QB_IO_, Derived>>::bytes_written() + _own_written;
    }
    /** @brief The reads that brought a whole reply or more, counted as `bytes_read()` counts. */
    [[nodiscard]] std::size_t
    messages_processed() const noexcept {
        return qb::io::async::io<connector<QB_IO_, Derived>>::messages_processed() + _own_messages;
    }

    /**
     * @brief Enable/disable TLS server certificate verification for rediss://.
     * @param value `true` (default) verifies chain + hostname; `false` disables it
     *              (trusted/self-signed endpoints only). Set before connect().
     */
    void
    set_verify_peer(bool value) noexcept {
        _verify_peer = value;
    }
    [[nodiscard]] bool
    verify_peer() const noexcept {
        return _verify_peer;
    }

    /**
     * @brief Trust a private CA (PEM file or directory) for `rediss://`, IN ADDITION to the system store,
     *        so `verify_peer(true)` can validate a server certificate issued by an internal CA (libpq-style
     *        `sslrootcert`). Set before connect(); empty (default) = system trust store only.
     */
    void
    set_ssl_root_cert(std::string ca_file_or_dir) {
        _ssl_root_cert = std::move(ca_file_or_dir);
    }

    /**
     * @brief Present a client certificate + private key (PEM) for mutual TLS on `rediss://` — both are
     *        required to take effect. Set before connect(); empty (default) = no client certificate.
     */
    void
    set_ssl_client_certificate(std::string cert_file, std::string key_file) {
        _ssl_cert = std::move(cert_file);
        _ssl_key  = std::move(key_file);
    }

    /**
     * @brief Adopt an already-opened transport socket, then run the handshake on it.
     *
     * Installs the RESP protocol, begins async I/O on `raw_io` and starts the handshake: the client is
     * `handshaking` when this returns, `ready` once the handshake succeeds, `down` if it is refused or the link
     * drops first. Refuses (returns `false`) while a connection, a handshake or a run is in progress.
     *
     * One case installs later: when the previous link's teardown is still owed or running -- a reply handler
     * that has just called `disconnect()` is inside the read dispatch of the link it ended, whose teardown
     * (`on_disconnected`, the failure of what was in flight) runs when the handler returns; a failure callback
     * of a lost link is inside that teardown. A link installed there was installed over the one being torn down
     * (the old link's next reply was delivered, its end was never told, the new link answered nothing). The
     * socket is then kept, the client is `connecting`, and the link is installed from the loop once that
     * teardown is over, as `connect()`'s is: when that handler returns, or in the `await()` it makes. A `disconnect()` made meanwhile
     * supersedes the adoption: the socket is closed.
     *
     * A socket that is no link -- closed, never connected, its connect refused, its peer gone -- is a failed attempt: the
     * client, `connecting` or `handshaking` until then, goes `down` from the loop with `down_reason::peer`, and what it
     * held fails with `connect failed -- the attempt: ` and how it ended, as after a `connect()` that failed.
     *
     * @param uri    URI associated with this connection (stored).
     * @param raw_io An opened transport socket to take ownership of.
     * @return `true` if the socket was adopted, `false` if the client was busy.
     */
    bool
    setup_connection(qb::io::uri uri, typename QB_IO_::transport_io_type &&raw_io) {
        const auto before = _state;
        if (!begin_lifecycle_())
            return false;
        _uri = std::move(uri);
        try {
            // The adoption's one deadline, from here: the wait for the last link's end and the handshake share it.
            const auto until = attempt_deadline_(qb::mono_now(), default_attempt_timeout);
            if (_link_ending || ended_socket_(raw_io)) {
                ::qb::io::async::coro_scheduler().spawn(adopted_flow_(std::move(raw_io), until, _alive, _epoch));
            } else {
                ::qb::io::async::coro_scheduler().spawn(adopted_flow_(std::nullopt, until, _alive, _epoch)); // runs from the loop
                install_link_(std::move(raw_io));
            }
        } catch (...) {
            ++_epoch; // the caller is told by what is thrown: a flow already spawned steps aside
            _state = before;
            throw;
        }
        return true;
    }

    /**
     * @brief Arm the reconnection run for a lost ready connection.
     * @details A loss -- the peer closed or reset the link, a frame the parser refused, the command
     *          watchdog -- starts a run of the policy's attempts, each one handshaken; an explicit
     *          `disconnect()` never does. Read when the loss happens: enabling it later arms the next loss.
     *
     *          `noexcept`, as in 3.3.0, and nothing in it is refused: the policy is moved to a place the client has had
     *          since it was made, and no memory is asked for it (Huly QB-1284). The policy it replaces ends with the
     *          call -- its `on_retry` may own the last reference to the client, which this call touches no more --, or,
     *          replaced from a callback the client runs while it reads, once that read is over.
     * @param policy Retry/backoff policy of the run.
     */
    void
    enable_auto_reconnect(RetryPolicy policy = RetryPolicy{}) noexcept {
        static_assert(std::is_nothrow_swappable_v<RetryPolicy>, "arming a policy asks for nothing that can be refused");
        const client_life<RetryPolicy> life{*this};
        const auto                     apart = _apart; // kept while the policy moves: what a move ends may end the client
        std::swap(apart->policy, policy);              // the policy before it is the parameter's now: it ends with the call
        apart->armed = true;
        if (life) [[likely]]
            retire_(policy.on_retry);
    }

    /** @brief Disarm the reconnection run for the next loss (a run in progress still finishes). */
    void
    disable_auto_reconnect() noexcept {
        const client_life<RetryPolicy>  life{*this};
        const auto                      apart = _apart;
        decltype(RetryPolicy::on_retry) left; // ends with this call, which touches nothing of the client after
        apart->armed = false;
        left.swap(apart->policy.on_retry);
        if (life) [[likely]]
            retire_(left);
    }

    /** @brief Whether a reconnection run is in progress: from the loss until it is ready or down. */
    [[nodiscard]] bool
    is_reconnecting() const noexcept {
        return _recovering;
    }

    /** @brief Whether the client is ready: the handshake ran on the current connection. */
    [[nodiscard]] bool
    is_connected() const noexcept {
        return _state == qb::io::connection_state::ready;
    }

    /** @brief Where the client stands (`qb::io::connection_state`). */
    [[nodiscard]] qb::io::connection_state
    state() const noexcept {
        return _state;
    }

    /** @brief Why the client is down; meaningful in `connection_state::down`. */
    [[nodiscard]] qb::io::down_reason
    down_reason() const noexcept {
        return _down_reason;
    }

    /**
     * @brief Install the user's handshake hook: it runs on every connection, the first one included, after
     *        the protocol's handshake (`with_resp3()`, `with_auth()`, `with_select()`) and before any held
     *        work leaves.
     * @details The hook writes through the `handshake_client&` it is given, never through the client, and
     *          returns `true` to let the connection become ready. `false`, or a throw, refuses it: the
     *          client goes `down` with `handshake_refused` and no run retries it. Its commands still fail
     *          as a lost link does when the link drops under it, and that is one more attempt. Set it before
     *          `connect()`; an empty function removes it.
     */
    auto &
    set_handshake(handshake_hook hook) {
        if (hook)
            set_hook_(_hs_hook, std::move(hook));
        else
            drop_hook_(_hs_hook);
        return derived().self_();
    }

    /** @brief Authenticate every connection with the `default` user's password (AUTH, or HELLO 3 AUTH). */
    auto &
    with_auth(std::string password) {
        _hs_user.reset();
        _hs_password = std::move(password);
        return derived().self_();
    }

    /** @brief Authenticate every connection as an ACL user (AUTH user password, or HELLO 3 AUTH). */
    auto &
    with_auth(std::string user, std::string password) {
        _hs_user     = std::move(user);
        _hs_password = std::move(password);
        return derived().self_();
    }

    /** @brief SELECT database `index` on every connection, after authentication. */
    auto &
    with_select(long long index) {
        _hs_db = index;
        return derived().self_();
    }

    /** @brief Speak RESP3 on every connection (HELLO 3, which then also carries the credentials); `false` keeps RESP2. */
    auto &
    with_resp3(bool enabled = true) {
        _hs_resp3 = enabled;
        return derived().self_();
    }

    /** @brief Called each time the client becomes ready: the first connection, and after every reconnection. */
    auto &
    on_connected(std::function<void()> hook) {
        set_hook_(_on_connected, std::move(hook));
        return derived().self_();
    }

    /**
     * @brief Called once for every ready connection lost, with its cause (`user`, `peer`, `protocol`).
     * @details After the work in flight on it failed, before the reconnection decision: `state()` reads
     *          `reconnecting` or `down` as the policy stands, and a hook that disarms the policy prevents
     *          the run. `on_connected` and `on_disconnected` strictly alternate.
     */
    auto &
    on_disconnected(std::function<void(qb::io::down_reason)> hook) {
        set_hook_(_on_disconnected, std::move(hook));
        return derived().self_();
    }

    /**
     * @brief Called each time the client settles `down`, with the reason, after the held work failed.
     * @details A loss whose failure callback, or `on_disconnected` hook, began another connection does not settle
     *          `down` -- that call owns the state -- and reports none, although `state()` read `down` inside it.
     */
    auto &
    on_down(std::function<void(qb::io::down_reason)> hook) {
        set_hook_(_on_down, std::move(hook));
        return derived().self_();
    }

    /**
     * @brief What this client or consumer has done so far, by value (Huly QB-134): monotonic counts since
     *        construction -- two snapshots give a rate, a reconnection resets nothing. See `qb::redis::stats`.
     */
    [[nodiscard]] qb::redis::stats
    stats() const noexcept {
        return _stats;
    }

    /**
     * @brief Disconnect for good, and complete the teardown before returning.
     * @details Terminal: `down` with `down_reason::user` -- or, on a client that is already `down` (a lost
     *          link, a refused handshake, a run that gave up), with the reason it has --, whatever the
     *          reconnection policy: an explicit
     *          disconnect starts no run (the qbm-http clients' rule). What was in flight fails with
     *          "disconnected"; a connection, a handshake or a run in progress is abandoned and what it held
     *          fails too. The io base's `disconnect_now()` runs the teardown on the spot, without a loop pass
     *          (Huly QB-202) -- called from a reply handler, as soon as that handler returns. Only a new
     *          `connect()` leaves `down`.
     */
    void
    disconnect() noexcept {
        _lost_since_ready = false; // an explicit disconnect ends the session: the next ready is no reconnect
        switch (_state) {
            case qb::io::connection_state::idle:
                return;
            case qb::io::connection_state::down:
                // Already down, and it stays so. Said from a failure callback or the hook of a loss that is still
                // deciding -- no policy was armed when the link was lost --, this is what keeps a policy that
                // callback arms from starting a run: an explicit disconnect starts none, whatever the policy.
                _stay_down = true;
                return;
            case qb::io::connection_state::ready:
                _state           = qb::io::connection_state::down;
                _down_reason     = qb::io::down_reason::user;
                _user_down_epoch = ++_epoch;
                drop_link_(qb::io::down_reason::user); // on(disconnected) says so, then settles down
                return;
            default: {
                const auto alive = _alive;
                ++_epoch; // the attempt or the run in progress steps aside at its next step
                drop_link_(qb::io::down_reason::user);
                if (!*alive)
                    return; // a callback of that teardown destroyed the client
                try {
                    enter_down_(qb::io::down_reason::user);
                } catch (...) {
                    QB_LOG_WARN("[qbm][redis] disconnect: a failure callback threw");
                }
                return;
            }
        }
    }

private:
    /// `until`: the adoption's one deadline, 3 s after `setup_connection()` took the socket.
    qb::io::async::task<void>
    adopted_flow_(std::optional<typename QB_IO_::transport_io_type> owed, qb::mono_time until, std::shared_ptr<bool> alive,
                  std::uint64_t epoch) {
        if (!*alive || epoch != _epoch)
            co_return; // superseded, or the client is gone: a socket still held closes with this frame
        auto outcome = attempt_outcome::unreachable;
        try {
            if (owed) {
                // The socket of an adoption made while the last link's teardown was owed or running: installed once
                // that teardown is over -- which it is by now, unless the caller ran the loop under it: past the
                // adoption's deadline, it has failed.
                const bool link_ended = co_await link_ended_awaiter{*this, until};
                if (!*alive || epoch != _epoch)
                    co_return;
                if (!link_ended)
                    _attempt_error = "connect timed out: the last link's teardown was not over at the attempt's deadline";
                else if (char const *const ended = ended_socket_(*owed))
                    _attempt_error = ended;
                else
                    install_link_(std::move(*owed));
            }
            // A deadline that has fallen already is the handshake's first turn: its link goes as one that timed out.
            if (!owed || _link_open)
                outcome = co_await handshake_(default_attempt_timeout, left_until_(until), alive, epoch);
        } catch (...) {
            outcome = attempt_threw_(*alive, epoch);
        }
        if (!*alive || epoch != _epoch)
            co_return;
        if (outcome == attempt_outcome::refused)
            enter_down_(qb::io::down_reason::handshake_refused);
        else if (outcome != attempt_outcome::ready && outcome != attempt_outcome::cancelled)
            enter_down_(outcome == attempt_outcome::unreachable ? qb::io::down_reason::peer : _loss_cause);
    }
};

// ============================================================================
// Redis awaiter
// ============================================================================

/// The callback of an awaited command: its end releases nothing but a flag.
template <typename Awaiter, typename T>
struct awaited_reply {
    Awaiter              *awaiter;
    std::shared_ptr<bool> valid;

    void
    operator()(Reply<T> &&reply) const {
        if (!*valid)
            return; // the frame that waited is gone
        awaiter->result_ = std::move(reply);
        qb::io::async::resume_via_current(awaiter->handle_);
    }
};
template <typename Awaiter, typename T>
inline constexpr bool ends_quietly_v<awaited_reply<Awaiter, T>> = true;

/**
 * @class redis_awaiter
 * @brief Coroutine awaiter for Redis command results
 *
 * Yields Reply<T> when the command completes. Use with co_await.
 * @tparam T Expected result type
 * @tparam Operation Callback-based operation that invokes the continuation
 */
template <typename T, typename Operation>
class redis_awaiter {
    friend struct awaited_reply<redis_awaiter, T>;

    Reply<T>                            result_;
    std::coroutine_handle<>             handle_;
    std::shared_ptr<bool>               valid_{std::make_shared<bool>(true)};
    qb::io::async::detail::foreign_wait wake_{}; ///< of a coroutine type of the program: its wake's place, and its wake
    Operation                           operation_;

public:
    explicit redis_awaiter(Operation &&op)
        : operation_(std::forward<Operation>(op)) {}

    ~redis_awaiter() {
        if (valid_)
            *valid_ = false;
    }

    bool
    await_ready() const noexcept {
        return false;
    }

    /// `true`: suspended. Not `void`: what the operation throws leaves here, and MSVC, optimising, then destroys, as it
    /// unwinds the awaiting coroutine, objects declared after its `co_await`, which nothing has constructed (Huly QB-1284).
    template <typename Promise>
    bool
    await_suspend(std::coroutine_handle<Promise> h) {
        qb::io::async::track_suspension(h, "redis");
        wake_.prepare(h);
        handle_ = h;
        operation_(awaited_reply<redis_awaiter, T>{this, valid_});
        return true;
    }

    [[nodiscard]] Reply<T>
    await_resume() {
        wake_.resumed();
        return std::move(result_);
    }
};

/** @brief Factory for redis_awaiter from a callback-based operation */
template <typename T, typename Func>
[[nodiscard]] auto
make_redis_awaiter(Func &&operation) {
    return redis_awaiter<T, std::remove_cvref_t<Func>>{std::forward<Func>(operation)};
}

// ============================================================================
// Main Redis client
// ============================================================================

/**
 * @class Redis
 * @brief Full-featured Redis client with all command groups
 *
 * Supports both callback-based and coroutine-based APIs.
 * Inherits from all *_commands mixins (connection, server, key, string, etc.).
 *
 * @warning Not thread-safe. Use from a single I/O thread / strand (one concurrent
 *          accessor at a time). The reply queue and outbound pipe are unsynchronized.
 *
 * @par Pipelining (callback API)
 * Issue multiple command(callback, ...) calls without awaiting between them; each
 * enqueues one handler and sends bytes in order. Drain with await() or your event
 * loop. See also RedisPipeline for a named wrapper.
 *
 * @par Destruction
 * A client destroyed directly from its own callback is undefined behaviour, as in 3.3.0: let the callback own the last
 * reference, or call `disconnect()` and destroy the client once the callback has returned. A Debug build of the module stops
 * there and says so (Huly QB-1363). That callback is one that a read of the client runs, the callback of a reply. Outside
 * that read, the callback of a command that ends without a reply, `on_disconnected`, `on_down`, `on_connected`, `on_retry`
 * and the callback of a `connect(callback)` may destroy it. The last reference is kept by the callback itself,
 * `client->get([keep = client](auto &&) {}, key)`, or given to the loop,
 * `qb::io::async::defer([last = std::move(client)] {})`, `client` a `std::shared_ptr`.
 *
 * @tparam QB_IO_ I/O transport type (e.g. qb::io::transport::tcp)
 */
template <typename QB_IO_>
class Redis
    : public connector<QB_IO_, Redis<QB_IO_>>
    , public connection_commands<Redis<QB_IO_>>
    , public server_commands<Redis<QB_IO_>>
    , public key_commands<Redis<QB_IO_>>
    , public string_commands<Redis<QB_IO_>>
    , public list_commands<Redis<QB_IO_>>
    , public hash_commands<Redis<QB_IO_>>
    , public set_commands<Redis<QB_IO_>>
    , public sorted_set_commands<Redis<QB_IO_>>
    , public hyperloglog_commands<Redis<QB_IO_>>
    , public geo_commands<Redis<QB_IO_>>
    , public scripting_commands<Redis<QB_IO_>>
    , public publish_commands<Redis<QB_IO_>>
    , public stream_commands<Redis<QB_IO_>>
    , public bitmap_commands<Redis<QB_IO_>>
    , public transaction_commands<Redis<QB_IO_>>
    , public cluster_commands<Redis<QB_IO_>>
    , public acl_commands<Redis<QB_IO_>>
    , public module_commands<Redis<QB_IO_>>
    , public function_commands<Redis<QB_IO_>> {
    friend class connector<QB_IO_, Redis<QB_IO_>>;
    friend class RetryingClient<Redis<QB_IO_>>;
    friend class RedirectingClient<Redis<QB_IO_>>;
    template <typename, typename>
    friend class handshake_writer;

public:
    using redis_protocol = typename connector<QB_IO_, Redis<QB_IO_>>::redis_protocol;
    using publish_commands<Redis<QB_IO_>>::publish;
    using server_commands<Redis<QB_IO_>>::command;

private:
    using last_call = typename connector<QB_IO_, Redis<QB_IO_>>::last_call;

    /**
     * @struct PendingReply
     * @brief One in-flight command awaiting its positional RESP reply: 16 bytes.
     *
     * `blocking` marks commands that park server-side with their own timeout
     * (BLPOP, WAIT, …); the client-side command deadline is suspended while any
     * such command is in flight so it is never spuriously dropped. Its send time is
     * not kept here: with latency stats on, `_latency` holds it, in step with the queue.
     */
    struct PendingReply {
        enum class Kind : std::uint8_t { command, monitor_admission, monitor_reset, monitor_quit };
        std::unique_ptr<IReply> handler;
        std::uint16_t           verb{kUnnamedVerb}; ///< the verb's id (verb_id_): its name at completion
        bool                    blocking{false};
        Kind                    kind{Kind::command};
        command_family          family{command_family::other}; ///< counted at completion without a lookup
    };
    static_assert(sizeof(PendingReply) <= 2 * sizeof(void *), "PendingReply is the reply FIFO's element: keep it 16 bytes");

    std::deque<PendingReply> _replies;

    /**
     * @struct HeldReply
     * @brief A command submitted while the client was not ready: serialized, waiting for the handshake.
     * @details Its bytes sit in `_held_out`, in submission order, and leave -- after the handshake's -- once
     *          the client is ready; its handler then joins `_replies`. It fails once, with the reason, when
     *          the client goes down, or with "command timed out" once it waited `set_command_timeout()`.
     */
    struct HeldReply {
        std::unique_ptr<IReply>     handler;
        bool                        blocking;
        typename PendingReply::Kind kind;
        std::size_t                 bytes; ///< its serialized length at the front of what `_held_out` holds for it
        qb::mono_time               since; ///< when it was submitted (the held deadline counts from here)
        std::uint16_t               verb;  ///< the verb's id (verb_id_)
    };

    detail::chained_queue<HeldReply> _held;
    qb::allocator::pipe<char>        _held_out;
    std::size_t                      _held_gen{0};       ///< bumped to retire a held-deadline watcher
    bool                             _held_armed{false}; ///< a held-deadline watcher is live

    /**
     * @brief When each command of a reply FIFO left, in the FIFO's order: the leading `untimed` ones left before
     *        latency stats were on and carry no time.
     */
    struct sent_times {
        std::size_t               untimed{0};
        std::deque<qb::mono_time> at;

        /// The time the front command left, removed: the zero time for an untimed one.
        [[nodiscard]] qb::mono_time
        take() noexcept {
            if (untimed > 0) {
                --untimed;
                return qb::mono_time{};
            }
            if (at.empty())
                return qb::mono_time{};
            const auto sent = at.front();
            at.pop_front();
            return sent;
        }
    };

    /// What latency stats hold while on: the histograms, and the send times of `_replies` (its side ring).
    struct latency_state {
        std::array<latency_histogram, command_families> histograms{};
        sent_times                                      sent;
    };

    // Observability (Huly QB-134): the counts live in the connector (stats()); these are the client's own.
    /// Latency stats, allocated as one block by set_latency_stats(true); null when off.
    std::unique_ptr<latency_state> _latency;
    /// Told of every completed command; null by default (one predictable branch per completion).
    detail::hook_of<std::function<void(command_info const &)>> _on_command_complete;
    /// Verbs the command table does not know (module commands), interned on first use so a completion can
    /// name them; stable addresses, looked up by view.
    std::deque<std::string>                                 _other_verbs;
    qb::unordered_flat_map<std::string_view, std::uint16_t> _other_index;

    static constexpr std::uint16_t kUnnamedVerb   = 0xFFFF; ///< past kMaxOtherVerbs unknown verbs: family other, no name
    static constexpr std::size_t   kMaxOtherVerbs = 256;

    /// The id of a verb named at run time: its row in the command table -- one lookup, the one blocking detection
    /// needed anyway. A command group's verb arrives resolved (`detail::known_verb`).
    [[nodiscard]] std::uint16_t
    verb_id_(std::string_view const name) {
        const auto row = detail::command_index(name);
        if (row < detail::command_table.size()) [[likely]]
            return static_cast<std::uint16_t>(row);
        return other_verb_id_(name);
    }

    /// A verb the table does not know as spelled: in another letter case, or interned (a module command).
    QB_NOINLINE std::uint16_t
                other_verb_id_(std::string_view const name) {
        const auto row = detail::command_index_folded(name);
        if (row < detail::command_table.size())
            return static_cast<std::uint16_t>(row);
        if (const auto it = _other_index.find(name); it != _other_index.end())
            return it->second;
        if (_other_verbs.size() >= kMaxOtherVerbs)
            return kUnnamedVerb;
        const auto id = static_cast<std::uint16_t>(detail::command_table.size() + _other_verbs.size());
        _other_verbs.emplace_back(name);
        _other_index.emplace(std::string_view{_other_verbs.back()}, id);
        return id;
    }

    [[nodiscard]] static bool
    verb_blocks_(std::uint16_t const verb) noexcept {
        return verb < detail::command_table.size() && detail::command_table[verb].traits.blocking;
    }

    [[nodiscard]] static command_family
    verb_family_(std::uint16_t const verb) noexcept {
        return verb < detail::command_table.size() ? detail::command_table[verb].traits.family : command_family::other;
    }

    [[nodiscard]] std::string_view
    verb_name_(std::uint16_t const verb) const noexcept {
        if (verb < detail::command_table.size())
            return detail::command_table[verb].verb;
        const std::size_t other = static_cast<std::size_t>(verb) - detail::command_table.size();
        return other < _other_verbs.size() ? std::string_view{_other_verbs[other]} : std::string_view{};
    }

    /// One command put on the link joins `_replies`, its send time the side ring while latency stats are on, a deadline
    /// armed. What is thrown leaves nothing of it, and `handler` the caller's (`serialize_kept_()`).
    void
    queue_reply_(std::unique_ptr<IReply> &handler, std::uint16_t const verb, bool const blocking, typename PendingReply::Kind const kind) {
        if (_latency || (_command_timeout > qb::duration::zero() && !_deadline_armed)) [[unlikely]]
            time_next_reply_(blocking);
        PendingReply entry{std::move(handler), verb, blocking, kind, verb_family_(verb)};
        try {
            _replies.push_back(std::move(entry));
        } catch (...) {
            handler = std::move(entry.handler);
            if (_latency)
                _latency->sent.at.pop_back();
            throw;
        }
        if (blocking)
            ++_inflight_blocking;
    }

    /// The part of queue_reply_() that is about time. The watcher first: one that finds nothing in flight only ends.
    QB_NOINLINE void
    time_next_reply_(bool const blocking) {
        if (!blocking && _inflight_blocking == 0)
            watch_deadline_();
        if (_latency)
            _latency->sent.at.push_back(qb::mono_now());
    }

    /**
     * @brief The reply to `entry`, just popped from `_replies`: counted here, inline; timed and reported out of
     *        line, only while latency stats are on or a hook is set. Called once per command, before its callback.
     */
    void
    complete_reply_(PendingReply const &entry, ReplyValue const *reply) noexcept {
        auto &counts = this->stats_mut_();
        ++counts.commands;
        ++counts.by_family[static_cast<std::size_t>(entry.family)];
        const bool error = reply && reply::is_error(*reply);
        if (error) [[unlikely]]
            ++counts.errors;
        if (_latency || _on_command_complete) [[unlikely]]
            observe_reply_(entry.verb, entry.family, reply, error);
    }

    /// Out of line: the send time leaves the side ring; the error text is read only for a hook.
    QB_NOINLINE void
    observe_reply_(std::uint16_t const verb, command_family const family, ReplyValue const *reply, bool const error) noexcept {
        const auto  sent_at = _latency ? _latency->sent.take() : qb::mono_time{};
        std::string text;
        if (error && _on_command_complete) {
            try {
                text = reply->get_error_message();
            } catch (...) {
            }
        }
        observe_(verb, family, sent_at, error ? command_outcome::error : command_outcome::ok, text);
    }

    /**
     * @brief A command that ended without an answer -- refused locally, held then failed, or in flight on a lost
     *        link (`sent_at` then, if it was timed): counted, timed and reported. The cold paths only.
     */
    QB_NOINLINE void
    complete_failed_(std::uint16_t const verb, command_family const family, qb::mono_time const sent_at,
                     std::string_view const error) noexcept {
        auto &counts = this->stats_mut_();
        ++counts.commands;
        ++counts.by_family[static_cast<std::size_t>(family)];
        ++counts.errors;
        ++counts.failed;
        if (_latency || _on_command_complete)
            observe_(verb, family, sent_at, command_outcome::failed, error);
    }

    /// Refuse a command before anything of it is written: counted, then its handler failed with `reason`.
    QB_NOINLINE void
    refuse_(std::unique_ptr<IReply> handler, std::uint16_t const verb, std::string const &reason) {
        complete_failed_(verb, verb_family_(verb), qb::mono_time{}, reason);
        const last_call last{*this, handler};
        handler->fail_unsent(reason);
    }

    /// The histograms and the hook. An exception escaping the hook is contained and logged.
    QB_NOINLINE void
    observe_(std::uint16_t const verb, command_family const family, qb::mono_time const sent_at, command_outcome const outcome,
             std::string_view const error) noexcept {
        qb::duration took{};
        if (_latency && sent_at != qb::mono_time{}) {
            took = std::chrono::duration_cast<qb::duration>(qb::mono_now() - sent_at);
            _latency->histograms[static_cast<std::size_t>(family)].record(took);
        }
        const auto hook = _on_command_complete; // shared with this call: the hook may replace itself
        if (!hook)
            return;
        try {
            const command_info info{family, verb_name_(verb), took, outcome == command_outcome::ok, outcome, error};
            hook->value(info);
        } catch (const std::exception &ex) {
            QB_LOG_WARN("[qbm][redis] on_command_complete hook error: " << ex.what());
        } catch (...) {
            QB_LOG_WARN("[qbm][redis] on_command_complete hook threw a non-std exception");
        }
    }

    struct MonitorSession {
        explicit MonitorSession(std::unique_ptr<IReply> callback)
            : handler(std::move(callback)) {}

        std::unique_ptr<IReply>    handler;
        std::optional<std::string> terminal;
        bool                       admitted{false};
        bool                       stopping{false};
        bool                       delivering{false};
        bool                       ended{false};
    };

    std::shared_ptr<MonitorSession> _monitor;

    static void
    invoke_monitor(IReply &handler, std::unique_ptr<ReplyValue> reply) {
        try {
            handler(std::move(reply));
        } catch (const std::exception &ex) {
            QB_LOG_WARN("[qbm][redis] MONITOR callback error: " << ex.what());
        } catch (...) {
            QB_LOG_WARN("[qbm][redis] MONITOR callback threw a non-std exception");
        }
    }

    void
    fail_monitor(MonitorSession &session, const std::string &reason) {
        const last_call last{*this, session.handler};
        try {
            session.handler->fail(reason);
        } catch (const std::exception &ex) {
            QB_LOG_WARN("[qbm][redis] MONITOR callback error: " << ex.what());
        } catch (...) {
            QB_LOG_WARN("[qbm][redis] MONITOR callback threw a non-std exception");
        }
    }

    /// One line, or the reply to MONITOR. The next waits in the read buffer until the callback has returned, were it to run
    /// the loop: neither the io nor `await()` hands out a message of a link one of whose handlers is on the stack.
    void
    deliver_monitor(std::shared_ptr<MonitorSession> session, std::unique_ptr<ReplyValue> reply) {
        assert(!session->delivering && "a line handed out under the callback of the one before");
        session->delivering = true;
        invoke_monitor(*session->handler, std::move(reply));
        session->delivering = false;
        if (session->terminal) {
            auto reason = std::move(*session->terminal);
            session->terminal.reset();
            fail_monitor(*session, reason);
        }
    }

    void
    end_monitor(const std::shared_ptr<MonitorSession> &session, const std::string &reason) {
        if (!session || session->ended)
            return;
        session->ended = true;
        if (session->delivering)
            session->terminal = detail::told_text(reason);
        else
            fail_monitor(*session, reason);
    }

    [[nodiscard]] static bool
    is_monitor_exit_reply(const ReplyValue &reply, PendingReply::Kind kind) {
        if (reply.is_error())
            return true;
        if (!reply.is_simple_string())
            return false;
        const auto text = reply.as_string_view();
        return (kind == PendingReply::Kind::monitor_reset && text == "RESET") || (kind == PendingReply::Kind::monitor_quit && text == "OK");
    }

    // ---- Optional command deadline (opt-in via set_command_timeout) --------
    //
    // Implemented as a detached watcher coroutine that co_await sleeps for one
    // window then trips iff no reply landed meanwhile. A coroutine resumes in
    // the listener's coroutine-drain phase — after `_loop.run()`, outside libev
    // event dispatch — so the disconnect it issues on a stall is processed
    // through the normal deferred-dispose path. A generation token cancels a
    // still-sleeping watcher (its wake-up becomes a no-op) and a progress
    // counter distinguishes "no reply at all" from "replies flowing", so a
    // busy pipeline is never tripped.
    /// 0 disables the deadline (default — preserves park-forever semantics off).
    qb::duration _command_timeout{};
    /// Count of in-flight blocking commands; >0 suspends the deadline.
    int _inflight_blocking{0};
    /// True while a deadline watcher coroutine is live (avoids piling them up).
    bool _deadline_armed{false};
    /// Bumped to cancel/supersede a sleeping watcher without touching it.
    std::size_t _deadline_gen{0};
    /// Incremented on every reply; lets a woken watcher detect forward progress.
    std::size_t _reply_progress{0};
    /// Set when the deadline tripped, so the link's teardown fails pending commands
    /// with a "command timed out" reason instead of the generic "disconnected".
    bool _deadline_tripped{false};

    /**
     * @brief Commands that legitimately block server-side (own timeout).
     *
     * The client deadline must not fire while one is pending, so they are
     * excluded from deadline accounting. XREAD/XREADGROUP block only with the
     * BLOCK option; treating them as blocking is conservative (less protection,
     * never a false drop).
     */
    [[nodiscard]] static bool
    is_blocking_command(std::string_view name) noexcept {
        return command_traits_of(name).blocking; // the command table's flag (stats.h, Huly QB-134)
    }

    /** @brief Arm the deadline watcher if one is warranted and not already live. */
    void
    arm_deadline() {
        if (!_replies.empty() && _inflight_blocking == 0)
            watch_deadline_();
    }

    void
    watch_deadline_() {
        if (_deadline_armed || _command_timeout <= qb::duration::zero())
            return;
        qb::io::async::coro_scheduler().spawn(deadline_watch(++_deadline_gen, this->connector_alive()));
        _deadline_armed = true; // a watcher there is no memory for is not armed: the next call tries again
    }

    /// arm_deadline() where nobody is there to be told what it throws -- a reply off the queue and not told yet, a watcher,
    /// a setter. No memory for the watcher: the commands in flight are not left without a deadline, their link ends (Huly
    /// QB-1284).
    void
    arm_deadline_or_end_link_() noexcept {
        try {
            arm_deadline();
        } catch (...) {
            end_link_without_deadline_();
        }
    }

    void
    end_link_without_deadline_() noexcept {
        QB_LOG_CRIT("[qbm][redis] no memory for the deadline of the commands in flight; dropping connection");
        this->drop_unresponsive_link_();
    }

    /**
     * @brief Detached watcher: sleeps one window, then trips iff no reply landed.
     *
     * Member coroutine with value parameters — both are copied into the frame,
     * and `alive` guards every touch of `*this`: before the first one too, as the
     * task first runs at the scheduler's next drain and the client may have been
     * destroyed since arm_deadline() spawned it. Exits quietly when cancelled
     * (generation bump), disabled, idle, or while a blocking command holds the
     * connection; re-arms while replies keep flowing. A wait there is no memory
     * for ends the link: no command is left without a deadline (Huly QB-1284).
     */
    qb::io::async::task<void>
    deadline_watch(std::size_t gen, std::shared_ptr<bool> alive) {
        if (!*alive)
            co_return; // destroyed before this first ran (Huly QB-202)
        const std::size_t snapshot = _reply_progress;
        bool              waited   = true;
        try {
            co_await qb::io::async::sleep(_command_timeout);
        } catch (...) { // std::bad_alloc
            waited = false;
        }
        if (!*alive || gen != _deadline_gen)
            co_return; // client destroyed, or cancelled/superseded
        _deadline_armed = false;
        if (_command_timeout <= qb::duration::zero() || _replies.empty() || _inflight_blocking > 0)
            co_return; // nothing in flight to time out
        if (!waited) {
            end_link_without_deadline_();
            co_return;
        }
        if (_reply_progress != snapshot) {
            arm_deadline_or_end_link_(); // replies are flowing — re-arm rather than trip
            co_return;
        }
        on_command_deadline();
    }

    /** @brief Cancel a pending deadline watcher (its wake-up becomes a no-op). */
    void
    cancel_deadline() {
        ++_deadline_gen;
        _deadline_armed = false;
    }

    /**
     * @brief Deadline elapsed with no reply: the connection is unhealthy.
     *
     * A FIFO pipelined protocol cannot time out a single mid-queue command
     * without desynchronizing every later reply, so the correct action is to
     * drop the connection (auto-reconnect takes over if enabled). disconnect()
     * completes the teardown before it returns: tell_loss_() has failed
     * every pending command with the timeout reason by then (_deadline_tripped
     * is read in on_link_lost_()) -- we deliberately do NOT resolve awaiters here.
     */
    void
    on_command_deadline() {
        QB_LOG_WARN("[qbm][redis] command timeout (" << qb::detail::to_ev_seconds(_command_timeout)
                                                     << "s) exceeded with no reply; dropping connection");
        _deadline_tripped = true;
        this->name_attempt_timeout_();
        this->drop_unresponsive_link_(); // the client's own decision: recoverable, cause `peer`
    }

    void
    on(typename redis_protocol::message msg) {
        // RESP3 PUSH frames (client-side-caching invalidations, server pushes)
        // are out-of-band: they must NOT pop a command-reply handler, or the
        // reply/command FIFO desynchronizes permanently. The plain client does
        // not consume pushes, so discard them. (RedisConsumer overrides this to
        // route pub/sub messages.)
        if (reply::is_push(*msg.reply)) { // the protocol hands out a value, always
            return;
        }
        // disconnect_now() can defer teardown until this read dispatch returns.
        // Drop any remaining frames from that socket without consuming a queued
        // RESET/QUIT handler; the disconnect event will fail it exactly once.
        if (qb__unlikely(_monitor || !this->link_open_())) {
            if (!this->link_open_())
                return;
            if (_monitor->admitted) {
                if (!_replies.empty() && _replies.front().kind != PendingReply::Kind::command
                    && _replies.front().kind != PendingReply::Kind::monitor_admission && msg.reply
                    && is_monitor_exit_reply(*msg.reply, _replies.front().kind)) {
                    auto entry = std::move(_replies.front());
                    _replies.pop_front();
                    ++_reply_progress;
                    arm_deadline_or_end_link_();
                    complete_reply_(entry, msg.reply.get());
                    auto session = std::move(_monitor);
                    if (msg.reply->is_error()) {
                        _monitor           = std::move(session);
                        _monitor->stopping = false;
                    } else {
                        end_monitor(session, "monitor stopped");
                    }
                    try {
                        this->complete_(entry.handler, msg.reply);
                    } catch (const std::exception &ex) {
                        QB_LOG_WARN("[qbm][redis] reply handler error: " << ex.what());
                    } catch (...) {
                        QB_LOG_WARN("[qbm][redis] reply handler threw a non-std exception");
                    }
                    return;
                }
                deliver_monitor(_monitor, std::move(msg.reply));
                return;
            }
        }
        if (_replies.empty()) {
            QB_LOG_WARN("[qbm][redis] Received unsolicited reply with no pending command, discarding");
            return;
        }
        auto entry = std::move(_replies.front());
        _replies.pop_front();
        if (entry.kind == PendingReply::Kind::monitor_admission) {
            auto session = _monitor;
            ++_reply_progress;
            arm_deadline_or_end_link_();
            complete_reply_(entry, msg.reply.get()); // MONITOR completes at its admission
            if (!session)
                return;
            if (msg.reply && msg.reply->is_simple_string() && msg.reply->as_string_view() == "OK") {
                session->admitted = true;
                deliver_monitor(session, std::move(msg.reply));
            } else {
                _monitor.reset();
                const last_call last{*this, session->handler};
                deliver_monitor(session, std::move(msg.reply));
                session->ended = true;
            }
            return;
        }
        if (entry.blocking && _inflight_blocking > 0)
            --_inflight_blocking;
        // Record forward progress so a pending deadline watcher re-arms instead
        // of tripping, and arm a fresh one if more commands are still in flight.
        ++_reply_progress;
        arm_deadline_or_end_link_();
        complete_reply_(entry, msg.reply.get());
        // Transfer ownership of reply to handler. Guard against a throwing
        // transform/user callback: this runs inside the libev read dispatch, so
        // an escaping exception would cross a noexcept boundary and terminate.
        try {
            this->complete_(entry.handler, msg.reply);
        } catch (const std::exception &ex) {
            QB_LOG_WARN("[qbm][redis] reply handler error: " << ex.what());
        }
    }

    /// What was in flight on a lost link, held apart until the last of it has failed. Out of `_replies`: a failure
    /// callback may legitimately re-issue a command (e.g. trigger a reconnect + retry), which is another link's work.
    /// Made with the client: a loss asks for no memory, for nobody would tell what it left untold (Huly QB-1284).
    struct lost_work {
        std::deque<PendingReply>        replies;
        sent_times                      sent;
        std::shared_ptr<MonitorSession> monitor;
        bool                            timed_out = false;
    };
    lost_work _lost;

    /// The link is gone (the connector's on(disconnected)): what was in flight on it is set apart. Runs nothing of the
    /// application's: fail_next_in_flight_() does.
    void
    on_link_lost_() {
        // First, so that a failure callback that submits a MULTI again keeps its marker.
        transaction_commands<Redis<QB_IO_>>::transaction_link_lost_(transaction_boundary_held_());
        _inflight_blocking = 0;
        cancel_deadline();
        // If the command deadline tripped, report it as a timeout rather than a
        // plain disconnect so callers can distinguish a slow/dead peer.
        _lost.timed_out = std::exchange(_deadline_tripped, false);
        _lost.replies.swap(_replies); // empty since the last loss was told, which this link waited for
        if (_latency) {
            _lost.sent.at.swap(_latency->sent.at);
            std::swap(_lost.sent.untimed, _latency->sent.untimed);
        }
        _lost.monitor = std::move(_monitor);
    }

    /// Whether a command sent on the link waits for its reply.
    [[nodiscard]] bool
    has_in_flight_() const noexcept {
        return !_replies.empty();
    }

    /// Whether a command waits for the client to be ready.
    [[nodiscard]] bool
    holds_commands_() const noexcept {
        return !_held.empty();
    }

    /// Fail the next thing the lost link had in flight -- its MONITOR session first --, once each; false when nothing is
    /// left. The callback runs last: it may wait for the next link, which fails the rest from inside it, or destroy the client.
    bool
    fail_next_in_flight_() {
        const bool        timed_out = _lost.timed_out;
        const std::string lost      = detail::told_text(timed_out ? "command timed out" : "disconnected");
        if (auto session = std::move(_lost.monitor)) {
            end_monitor(session, lost);
            return true;
        }
        if (_lost.replies.empty()) {
            _lost.sent.at.clear();
            _lost.sent.untimed = 0;
            return false;
        }
        auto entry = std::move(_lost.replies.front());
        _lost.replies.pop_front();
        complete_failed_(entry.verb, entry.family, _lost.sent.take(), lost);
        if (entry.kind == PendingReply::Kind::monitor_admission)
            return true; // the session was failed exactly once above
        const last_call last{*this, entry.handler};
        try {
            if (timed_out)
                entry.handler->fail(lost);
            else
                (*entry.handler)(nullptr);
        } catch (const std::exception &ex) {
            QB_LOG_WARN("[qbm][redis] callback error: " << ex.what());
        } catch (...) {
            // This runs from dispose() under the libev C callback — a
            // non-std exception escaping here would terminate the process.
            QB_LOG_WARN("[qbm][redis] callback threw a non-std exception");
        }
        return true;
    }

    /// Whether a MULTI, an EXEC or a DISCARD is held for the next link: the last boundary submitted then is one.
    [[nodiscard]] bool
    transaction_boundary_held_() const noexcept {
        return _held.any_of([](HeldReply const &entry) {
            return entry.verb == detail::verb<"MULTI">.row || entry.verb == detail::verb<"EXEC">.row
                   || entry.verb == detail::verb<"DISCARD">.row;
        });
    }

    /// Ready: the held work leaves, in submission order, behind the handshake's.
    void
    on_ready_() {
        if (_held.empty())
            return;
        while (!_held.empty()) {
            auto &entry = _held.front(); // held until it is on the link, its place in the replies taken
            this->put_held_bytes_(_held_out, entry.bytes,
                                  [this, &entry] { queue_reply_(entry.handler, entry.verb, entry.blocking, entry.kind); });
            _held.pop_front();
        }
        ++_held_gen;
        _held_armed = false;
        _held_out.reset();
        this->arm_write_();
    }

    /// Fail one held entry: a held MONITOR ends its session, every other entry its handler.
    void
    fail_held_entry_(HeldReply &entry, const std::string &reason) {
        complete_failed_(entry.verb, verb_family_(entry.verb), qb::mono_time{}, reason);
        if (entry.kind == PendingReply::Kind::monitor_admission) {
            if (auto session = std::move(_monitor))
                end_monitor(session, reason);
            return;
        }
        const last_call last{*this, entry.handler};
        try {
            entry.handler->fail_unsent(reason);
        } catch (const std::exception &ex) {
            QB_LOG_WARN("[qbm][redis] callback error: " << ex.what());
        } catch (...) {
            QB_LOG_WARN("[qbm][redis] callback threw a non-std exception");
        }
    }

    /// Down: what was held fails once, with the reason. A failure callback that submits again finds the
    /// client down and is failed on the next loop pass; one that destroys the client discards what is left.
    void
    on_down_(const std::string &reason) {
        fail_held_(reason);
    }

    void
    fail_held_(const std::string &reason) {
        const auto alive = this->connector_alive();
        ++_held_gen;
        _held_armed = false;
        auto held   = std::move(_held);
        _held_out.reset();
        for (; !held.empty(); held.pop_front()) {
            fail_held_entry_(held.front(), reason);
            if (!*alive)
                return;
        }
    }

    /**
     * @brief The entry of a command whose `bytes` have just been put in `_held_out`, and its watcher.
     * @details What is thrown leaves nothing of it, and `handler` the caller's (`serialize_kept_()`).
     */
    void
    hold_(std::unique_ptr<IReply> &handler, std::uint16_t const verb, bool const blocking, typename PendingReply::Kind const kind,
          std::size_t const bytes) {
        arm_held_deadline_(); // first: a watcher that finds nothing held only ends
        auto &entry    = _held.emplace_back();
        entry.handler  = std::move(handler);
        entry.verb     = verb;
        entry.blocking = blocking;
        entry.kind     = kind;
        entry.bytes    = bytes;
        entry.since    = qb::mono_now();
        ++this->stats_mut_().held;
    }

    void
    fail_held_without_deadline_() {
        QB_LOG_CRIT("[qbm][redis] no memory for the deadline of the commands held; failing them");
        fail_held_(detail::told_text("no memory for the deadline of the commands held"));
    }

    /// Arm the held-deadline watcher if a held command can time out and none is live.
    void
    arm_held_deadline_() {
        if (_held_armed || _command_timeout <= qb::duration::zero())
            return;
        qb::io::async::coro_scheduler().spawn(held_watch_(++_held_gen, this->connector_alive()));
        _held_armed = true;
    }

    /**
     * @brief Detached watcher: held commands fail with "command timed out" once they waited the command
     *        timeout, oldest first, while the client is not ready. A wait there is no memory for fails them
     *        all: none is left without a deadline (Huly QB-1284).
     */
    qb::io::async::task<void>
    held_watch_(std::size_t gen, std::shared_ptr<bool> alive) {
        for (;;) {
            if (!*alive || gen != _held_gen)
                co_return; // destroyed, released or failed meanwhile
            if (_held.empty() || _command_timeout <= qb::duration::zero()) {
                _held_armed = false;
                co_return;
            }
            const qb::duration wait = this->held_wait_(_held.front().since, _command_timeout);
            if (wait > qb::duration::zero()) {
                bool waited = true;
                try {
                    co_await qb::io::async::sleep(wait);
                } catch (...) { // std::bad_alloc
                    waited = false;
                }
                if (waited)
                    continue;
                fail_held_without_deadline_();
                co_return;
            }
            auto entry = std::move(_held.front());
            _held.pop_front();
            _held_out.free_front(entry.bytes);
            fail_held_entry_(entry, detail::told_text("command timed out"));
        }
    }

    /**
     * @brief A command submitted while the client is not ready: held when a connection, a handshake or a
     *        run is in progress, failed on the next loop pass when the client is idle or down.
     */
    template <typename... Args>
    QB_NOINLINE void
    submit_unready_(std::unique_ptr<IReply> handler, typename PendingReply::Kind kind, std::uint16_t const verb, std::string_view const name,
                    Args &&...args) {
        if (!this->holding_()) {
            const auto reason = this->refusal_text_();
            this->fail_soon_(std::move(handler), reason);
            complete_failed_(verb, verb_family_(verb), qb::mono_time{}, reason);
            return;
        }
        if (auto error = this->serialize_kept_(
                _held_out, [&](std::size_t const bytes) { hold_(handler, verb, verb_blocks_(verb), kind, bytes); }, name,
                std::forward<Args>(args)...)) {
            refuse_(std::move(handler), verb, *error); // nothing held, nothing written (Huly QB-255)
            return;
        }
        if (_monitor)
            _monitor->stopping = true;
    }

    /**
     * @brief The handshake's write path: straight to the link, the gate passed by construction.
     * @details Called by the handshake hook's `handshake_client` only while its handshake is live.
     */
    template <typename Ret, typename Func, typename... Args>
    void
    direct_command_(Func &&func, std::string_view const name, Args &&...args) {
        std::unique_ptr<IReply> handler = this->template handler_of_<TReply<Func, Ret>>(std::forward<Func>(func));
        if (!handler) [[unlikely]]
            return;
        const std::uint16_t verb = verb_id_(name);
        if (verb == detail::verb<"MONITOR">.row) {
            refuse_(std::move(handler), verb, "MONITOR cannot run in the handshake");
            return;
        }
        if (auto error =
                this->try_put_command([&](std::size_t) { queue_reply_(handler, verb, verb_blocks_(verb), PendingReply::Kind::command); }, name,
                                      std::forward<Args>(args)...))
            refuse_(std::move(handler), verb, *error);
    }

    /**
     * @brief Submit one command: the path every `command<T>()` takes, its verb resolved.
     * @details The checks a MONITOR stream needs, and the not-ready and serialization failures, leave through
     *          functions out of line: what stays here is the gate, the write and the queueing.
     */
    template <typename... Args>
    void
    submit_(std::unique_ptr<IReply> handler, std::uint16_t const verb, std::string_view const name, Args &&...args) {
        auto kind = PendingReply::Kind::command;
        if (_monitor || verb == detail::verb<"MONITOR">.row) [[unlikely]] {
            const auto admitted = monitor_gate_(handler, verb);
            if (!admitted)
                return;
            kind = *admitted;
        }
        if (!this->ready_()) [[unlikely]] {
            // Not ready: held behind the handshake, or failed when nothing would ever send it (R2, R4).
            submit_unready_(std::move(handler), kind, verb, name, std::forward<Args>(args)...);
            return;
        }
        if (auto error = this->try_put_command([&](std::size_t) { queue_reply_(handler, verb, verb_blocks_(verb), kind); }, name,
                                               std::forward<Args>(args)...)) [[unlikely]] {
            refuse_(std::move(handler), verb, *error); // the client is consistent again: a callback may issue its next command
            return;
        }
        if (kind != PendingReply::Kind::command) [[unlikely]]
            _monitor->stopping = true;
    }

    /**
     * @brief MONITOR through `command()`, or any command while a MONITOR stream owns the connection: refused --
     *        but for the RESET or QUIT that ends the stream, whose kind is returned.
     */
    QB_NOINLINE std::optional<typename PendingReply::Kind>
                monitor_gate_(std::unique_ptr<IReply> &handler, std::uint16_t const verb) {
        if (verb == detail::verb<"MONITOR">.row) {
            refuse_(std::move(handler), verb, "use monitor(callback) for the MONITOR stream");
            return std::nullopt;
        }
        const bool resetting = verb == detail::verb<"RESET">.row;
        const bool quitting  = verb == detail::verb<"QUIT">.row;
        if ((!resetting && !quitting) || _monitor->stopping) {
            refuse_(std::move(handler), verb, "MONITOR owns this connection; only RESET or QUIT may end it");
            return std::nullopt;
        }
        return resetting ? PendingReply::Kind::monitor_reset : PendingReply::Kind::monitor_quit;
    }

    /**
     * @brief The completion of a one-way batch: the server's reply to the `CLIENT REPLY ON` that closes it (Huly
     *        QB-902).
     * @details `+OK` means the server processed the whole batch. Any other reply means it did not honour the
     *          `CLIENT REPLY OFF` that opened it -- a proxy without the command, an ACL that denies it: then the
     *          batch's own replies follow, unclaimed, and every later reply would complete the wrong command. The
     *          link is dropped first, so what was sent behind the batch fails as on a lost connection and none of
     *          those replies is read. A batch that fails says whether it may be sent again
     *          (`oneway_result::safe_to_send_again`): only one told that it never left (`fail_unsent()`) may.
     */
    template <typename Func>
    class OnewayReply final : public detail::reply_of_t<qb::detail::owned_callable_t<Func>> {
        static_assert(qb::detail::owns_callable<Func, Reply<oneway_result> &&>::value);
        qb::detail::owned_callable_t<Func> _func; ///< owned as a command owns its callback
        std::size_t                        _commands;
        Redis                             *_client;
        std::shared_ptr<bool>              _alive;

    public:
        OnewayReply(Func &&func, std::size_t const commands, Redis *client, std::shared_ptr<bool> alive)
            : _func(qb::detail::to_own<Func>(func))
            , _commands(commands)
            , _client(client)
            , _alive(std::move(alive)) {}

        /// A link took the batch and was lost, or timed out, before the ON's reply: how much of it ran is unknown.
        void
        fail(const std::string &reason) final {
            _func(Reply<oneway_result>{false, oneway_result{_commands, false}, nullptr, detail::told_text(reason)});
        }

        /// Refused, or held and failed there: no octet of the batch left the client.
        void
        fail_unsent(const std::string &reason) final {
            _func(Reply<oneway_result>{false, oneway_result{_commands, true}, nullptr, detail::told_text(reason)});
        }

        void
        operator()(std::unique_ptr<ReplyValue> raw) final {
            if (raw == nullptr) {
                fail("disconnected");
                return;
            }
            const ReplyValue *value = raw.get();
            if (value->is_attribute()) [[unlikely]]
                value = &reply::unwrap_attributes(*value);
            if (value->is_simple_string() && value->as_string_view() == "OK") {
                if (*_alive)
                    _client->stats_mut_().oneway += _commands;
                _func(Reply<oneway_result>{true, oneway_result{_commands}, std::move(raw), {}});
                return;
            }
            auto reason = detail::told_text([value] {
                std::string text{"the server did not honour CLIENT REPLY OFF: "};
                if (value->is_error())
                    text += value->get_error_message();
                else
                    text += "it answered the batch's CLIENT REPLY ON with something else than +OK";
                return text;
            });
            QB_LOG_WARN("[qbm][redis] " << reason << "; dropping connection");
            if (*_alive)
                _client->drop_unresponsive_link_();
            _func(Reply<oneway_result>{false, oneway_result{_commands}, std::move(raw), std::move(reason)});
        }
    };

    /// `CLIENT REPLY OFF`, the batch, `CLIENT REPLY ON`: one frame of bytes, written at once (Huly QB-902).
    static void
    write_oneway_(qb::allocator::pipe<char> &pipe, oneway_batch const &batch) {
        static constexpr std::string_view off      = "*3\r\n$6\r\nCLIENT\r\n$5\r\nREPLY\r\n$3\r\nOFF\r\n";
        static constexpr std::string_view on       = "*3\r\n$6\r\nCLIENT\r\n$5\r\nREPLY\r\n$2\r\nON\r\n";
        const auto                        commands = batch.wire();
        char                             *at       = pipe.allocate_back(off.size() + commands.size() + on.size());
        std::memcpy(at, off.data(), off.size());
        if (!commands.empty())
            std::memcpy(at + off.size(), commands.data(), commands.size());
        std::memcpy(at + off.size() + commands.size(), on.data(), on.size());
    }

    /**
     * @brief Submit a one-way batch: refused while a MONITOR stream owns the connection or a submitted MULTI is not
     *        closed (the server would queue the batch's CLIENT REPLY), held while the client is not ready, written
     *        otherwise; its completion joins the reply FIFO as one command.
     */
    QB_NOINLINE void
    submit_oneway_(std::unique_ptr<IReply> handler, oneway_batch const &batch) {
        const std::uint16_t verb = detail::verb<"CLIENT">.row;
        if (_monitor) {
            refuse_(std::move(handler), verb, "MONITOR owns this connection; only RESET or QUIT may end it");
            return;
        }
        if (this->multi_submitted_()) {
            refuse_(std::move(handler), verb, "a MULTI is open: the server would queue the one-way batch inside the transaction");
            return;
        }
        if (!this->ready_()) {
            if (!this->holding_()) {
                const auto reason = this->refusal_text_();
                this->fail_soon_(std::move(handler), reason);
                complete_failed_(verb, verb_family_(verb), qb::mono_time{}, reason);
                return;
            }
            const std::size_t before = _held_out.size();
            write_oneway_(_held_out, batch);
            const auto keep = [&](std::size_t const bytes) {
                hold_(handler, verb, false, PendingReply::Kind::command, bytes);
            };
            this->keep_or_take_back_(_held_out, before, keep);
            return;
        }
        const std::size_t before = this->out().size();
        write_oneway_(this->out(), batch);
        const auto keep = [&](std::size_t) {
            queue_reply_(handler, verb, false, PendingReply::Kind::command);
        };
        this->keep_or_take_back_(this->out(), before, keep);
        this->arm_write_();
    }

    Redis &
    self_() noexcept {
        return *this;
    }

    /// Commands a view (`retrying()`, `following_redirects()`) holds outside this client's queues -- a retry
    /// waiting for its backoff, a command redirected to another node: `await()` waits for them and
    /// `pending_reply_count()` counts them.
    std::size_t _view_held = 0;

    void
    view_hold_() noexcept {
        ++_view_held;
    }

    void
    view_release_() noexcept {
        --_view_held;
    }

    /// A retrying view re-issued a command (stats().retries).
    void
    count_retry_() noexcept {
        ++this->stats_mut_().retries;
    }

    /// A redirect-following view followed a MOVED or an ASK (stats().redirects).
    void
    count_redirect_() noexcept {
        ++this->stats_mut_().redirects;
    }

public:
    Redis() = default;
    explicit Redis(qb::io::uri uri)
        : connector<QB_IO_, Redis<QB_IO_>>(std::move(uri)) {}

    /**
     * @brief Send a raw command with a callback invoked on its reply (callback API).
     *
     * Serializes the command into the outbound pipe, then registers the reply handler
     * -- before any byte leaves: writing to the pipe sends nothing. Multiple calls
     * pipeline naturally (one handler + one request per call, FIFO). Drain with
     * await() or your event loop. A command that cannot be serialized (an argument
     * over `REDIS_MAX_STRING_SIZE`) leaves nothing behind -- no handler, no partial
     * frame -- and @p func receives a failed `Reply` before this returns, the reason
     * in `error()` (Huly QB-255).
     *
     * @tparam Ret  Expected decoded reply type for `Reply<Ret>`.
     * @param func  Callback invoked with `Reply<Ret>&&` on success, Redis error, or
     *              disconnect. The command owns it (`qb/utility/owned_callable.h`): a temporary and a
     *              `std::move(cb)` are moved in, a name is copied, and `std::ref(cb)` shares the
     *              caller's own, which must then outlive the reply. A name whose copy may not be the
     *              same callable does not compile -- a `mutable` lambda with a capture, a
     *              `std::function`, a class that does not copy, that shares itself, that may be a base
     *              of the object --, and the message says what to write.
     * @param name  Redis command verb, any letter case: its family and flags are looked up in the command table.
     * @param args  Command arguments, serialized in order.
     * @return *this, for fluent chaining.
     */
    template <typename Ret, typename Func, typename... Args>
    requires std::invocable<Func, Reply<Ret> &&>
    Redis &
    command(Func &&func, std::string const &name, Args &&...args) {
        auto handler = this->template handler_of_<TReply<Func, Ret>>(std::forward<Func>(func));
        if (!handler) [[unlikely]]
            return *this;
        const std::uint16_t verb = verb_id_(name);
        submit_(std::move(handler), verb, name, std::forward<Args>(args)...);
        return *this;
    }

    /**
     * @brief The command groups' form of `command()`: the verb resolved at compile time (`detail::verb<"GET">`),
     *        so its family and flags cost no lookup.
     */
    template <typename Ret, typename Func, typename... Args>
    requires std::invocable<Func, Reply<Ret> &&>
    Redis &
    command(Func &&func, detail::known_verb const verb, Args &&...args) {
        auto handler = this->template handler_of_<TReply<Func, Ret>>(std::forward<Func>(func));
        if (!handler) [[unlikely]]
            return *this;
        submit_(std::move(handler), verb.row, verb.name(), std::forward<Args>(args)...);
        return *this;
    }

    /**
     * @brief Start a MONITOR stream on this connection.
     *
     * The callback receives the initial +OK, every subsequent monitor line, and
     * one failed reply when the stream ends. Use a dedicated connection. While it
     * is active, commands other than RESET and QUIT fail locally; RESET or QUIT
     * ends the stream at its own reply. A reconnect never restarts MONITOR.
     */
    template <typename Func>
    requires std::invocable<Func, Reply<std::string> &&>
    Redis &
    monitor(Func &&func) {
        auto handler = this->template handler_of_<TReply<Func, std::string>>(std::forward<Func>(func));
        if (!handler) [[unlikely]]
            return *this;
        const std::uint16_t verb = detail::verb<"MONITOR">.row;
        if (_monitor) {
            refuse_(std::move(handler), verb, "MONITOR already active");
            return *this;
        }
        if (!this->ready_() && !this->holding_()) {
            const auto reason = this->refusal_text_();
            this->fail_soon_(std::move(handler), reason);
            complete_failed_(verb, verb_family_(verb), qb::mono_time{}, reason);
            return *this;
        }
        // The session has the handler: the entry of MONITOR itself has none.
        auto                    session = std::make_shared<MonitorSession>(std::move(handler));
        std::unique_ptr<IReply> none;
        const auto              kind = PendingReply::Kind::monitor_admission;
        if (auto error = this->ready_() ? this->try_put_command([&](std::size_t) { queue_reply_(none, verb, false, kind); }, "MONITOR")
                                        : this->serialize_kept_(
                                              _held_out, [&](std::size_t const bytes) { hold_(none, verb, false, kind, bytes); }, "MONITOR")) {
            refuse_(std::move(session->handler), verb, *error);
            return *this;
        }
        _monitor = std::move(session);
        return *this;
    }

    /**
     * @brief Send a raw command and await its reply as a coroutine (co_await API).
     *
     * @tparam Ret  Expected decoded reply type for `Reply<Ret>`.
     * @param name  Redis command verb.
     * @param args  Command arguments, serialized in order.
     * @return A redis_awaiter yielding `Reply<Ret>` when the command completes.
     */
    template <typename Ret, typename... Args>
    auto
    command(std::string const &name, Args &&...args) {
        return make_coro_command<Ret>(
            [this, name = name, args_tuple = std::make_tuple(detail::kept_argument(std::forward<Args>(args))...)](auto &&callback) mutable {
                std::apply(
                    [this, &callback, &name](auto &&...a) { this->command<Ret>(std::move(callback), name, std::forward<decltype(a)>(a)...); },
                    std::move(args_tuple));
            });
    }

    /**
     * @brief Send a one-way batch: its commands without their replies (Huly QB-902).
     *
     * `redis.send_oneway(callback, std::move(batch))`. Writes `CLIENT REPLY OFF`, the batch's commands and `CLIENT REPLY
     * ON` in one piece, behind every command sent before and ahead of every command sent after, so no other command's
     * reply is ever suppressed; then @p func receives one `Reply<oneway_result>`:
     *   - `ok()` at the server's `+OK` to the ON: the server processed every command of the batch -- ran it or
     *     rejected it. Their replies were never sent, errors included -- a command of the batch that fails, fails
     *     silently;
     *   - not `ok()` when it is refused -- a MONITOR stream owns the connection, or a submitted MULTI is still open
     *     (its EXEC, DISCARD or RESET not submitted, the MULTI neither refused nor lost with its link: the server
     *     would queue the batch inside the transaction) --, when the client is
     *     down or the link is lost first (how much of the batch ran is then unknown), at the command timeout, or
     *     when the server answers the ON otherwise than `+OK` (it did not honour `CLIENT REPLY OFF`: the link is
     *     dropped, see the error). `result().safe_to_send_again` then says whether no octet of the batch left the
     *     client -- refused, the client idle or down, held and failed while it waited -- so that sending it again
     *     runs nothing twice; it is false once a link took the batch, whatever the error reads.
     * An empty batch sends nothing and succeeds at once. While the client is not ready the batch is held like any
     * command, and leaves once it is; a reconnected link starts with replies on. The batch is one command for the
     * command timeout and the counts: its ON completes in `stats().commands` (family `server`), and `stats().oneway`
     * counts the commands of the batches the server confirmed. A raw `command("MULTI")` or `command("CLIENT",
     * "REPLY", ...)` is not tracked: send neither on a connection that sends one-way batches. Set a command timeout
     * (`set_command_timeout()`) on such a connection: a server that rejects the ON after it applied the OFF -- a
     * `-BUSY` while another client's script outlasts `lua-time-limit` -- sends that rejection under replies off,
     * and only the watchdog recovers the silent link. A proxy that answers OFF with `+OK` without suppressing the
     * replies cannot be detected.
     *
     * @param func  Called once with `Reply<oneway_result>&&`: first, as the callback of every command of the client. Kept
     *              until then as a command keeps its callback (`command()`): owned, or refused at compile time.
     * @param batch The commands (see `oneway_batch` for what it refuses).
     * @return *this, for fluent chaining.
     */
    template <typename Func>
    requires std::invocable<Func, Reply<oneway_result> &&>
    Redis &
    send_oneway(Func &&func, oneway_batch batch) {
        if (batch.empty()) {
            std::forward<Func>(func)(Reply<oneway_result>{true, oneway_result{0}, nullptr, {}});
            return *this;
        }
        const std::size_t commands = batch.size();
        auto handler = this->template handler_of_<OnewayReply<Func>>(std::forward<Func>(func), commands, this, this->connector_alive());
        if (handler) [[likely]]
            submit_oneway_(std::move(handler), batch);
        return *this;
    }

    /**
     * @brief Send a one-way batch and await its completion as a coroutine (co_await API): the callback form's
     *        `Reply<oneway_result>`.
     */
    [[nodiscard]] auto
    send_oneway(oneway_batch batch) {
        return make_coro_command<oneway_result>(
            [this, batch = std::move(batch)](auto &&callback) mutable { this->send_oneway(std::move(callback), std::move(batch)); });
    }

    /**
     * @brief Drain all pending command replies on the current event loop.
     *
     * Runs @c qb::io::async::listener::current.run(EVRUN_NOWAIT) until no command
     * waits for its reply: none sent and unanswered, none held while the client is not
     * ready, none a view holds (a retry waiting for its backoff, a command redirected to
     * another node), no failure still due from the loop. This does **not** block the thread in
     * the kernel; each iteration is a non-blocking poll. The **caller** still runs
     * synchronously until every enqueued callback has been invoked (success, Redis
     * error, or failure: the link lost, the client down, the command timeout).
     *
     * @warning Call from the same thread / loop that drives Redis I/O. Do not
     *          confuse with coroutine @c co_await — this is explicit draining for
     *          the callback / pipeline API.
     *
     * @note Uses @c listener::current.run(EVRUN_NOWAIT), not @c async::run(), so a
     *          coroutine body may call it. There the coroutines a pass makes ready wait
     *          for that body to yield (qb-io, Huly QB-253) -- the command deadline's
     *          watcher among them: from a coroutine, @c await() returns on the replies
     *          or a disconnect, never on @c set_command_timeout(). Nor does a command
     *          held there ever leave: the connection, its handshake and the reconnection
     *          run are coroutines too -- from a coroutine, or from a callback that one of
     *          these runs, @c co_await the command. A Debug build stops there.
     *
     * @note A @c break_parent() asked while it spins is not lost to it (3.4): it relays the
     *       break when it returns, as qb-io's own pumps do.
     *
     * @note From a frame of a link that has ended -- a reply handler that called @c disconnect(), a failure callback,
     *       the @c on_disconnected hook -- it ends that link itself when what it waits for is the next link's, or was in
     *       flight on the ended one: what was in flight fails and the hook fires before it returns, each once, and the
     *       link a @c connect() made there asked for comes up and is served under it (Huly QB-1278). What it then reads and
     *       writes itself is counted as what the loop does: @c bytes_read(), @c bytes_written(), @c messages_processed().
     */
    Redis &
    await() {
        this->pump_while_([this] { return !_replies.empty() || !_held.empty() || this->_failing_soon != 0 || _view_held != 0; });
        return *this;
    }

    /**
     * @brief Number of commands awaiting their reply (for pipeline debugging): those sent on the link, and
     *        those held while the client is not ready, and those a view holds (a retry waiting for its backoff, a
     *        command redirected to another node).
     */
    [[nodiscard]] std::size_t
    pending_reply_count() const noexcept {
        return _replies.size() + _held.size() + _view_held;
    }

    /**
     * @brief Set an optional per-connection command deadline (seconds).
     *
     * When >0, if no reply arrives for any in-flight, non-blocking command
     * within this window, the connection is dropped and every pending command
     * fails with "command timed out" (auto-reconnect resumes if enabled). This
     * is a connection-health watchdog, not a per-command timer: a FIFO
     * pipelined protocol cannot fail one mid-queue command without
     * desynchronizing later replies. Blocking commands (BLPOP, WAIT, XREAD, …)
     * suspend the deadline so their server-side timeout governs instead.
     *
     * @param timeout Command deadline as a `qb::duration`; zero (default) disables it.
     */
    void
    set_command_timeout(qb::duration timeout) noexcept {
        _command_timeout = timeout > qb::duration::zero() ? timeout : qb::duration::zero();
        if (_command_timeout <= qb::duration::zero()) {
            cancel_deadline();
        } else {
            arm_deadline_or_end_link_();
            ++_held_gen; // a held command's deadline counts from its submission, against the new timeout
            _held_armed = false;
            if (_held.empty())
                return;
            try {
                arm_held_deadline_();
            } catch (...) { // std::bad_alloc
                fail_held_without_deadline_();
            }
        }
    }

    /** @brief Current command deadline (`qb::duration::zero()` = disabled). */
    [[nodiscard]] qb::duration
    command_timeout() const noexcept {
        return _command_timeout;
    }

    /**
     * @brief Turn the per-family latency histograms on or off (Huly QB-134).
     * @details On, every command is timed from its send to its completion and recorded in its family's
     *          histogram (`latency()`); the histograms are allocated then, as one block, beside a ring of send times
     *          kept in step with the replies. Off -- the default -- the client reads no clock for it and holds
     *          neither; turning it off drops what was recorded. Commands in flight when it is turned on are not timed.
     */
    void
    set_latency_stats(bool const enabled) {
        if (!enabled) {
            _latency.reset();
            return;
        }
        if (_latency)
            return;
        _latency               = std::make_unique<latency_state>();
        _latency->sent.untimed = _replies.size(); // in flight already: not timed
    }

    /** @brief Whether the latency histograms are on. */
    [[nodiscard]] bool
    latency_stats() const noexcept {
        return _latency != nullptr;
    }

    /**
     * @brief The latency histogram of one family, by value: p50 / p95 / p99 are its `percentile(0.50)`,
     *        `percentile(0.95)`, `percentile(0.99)`. Empty while latency stats are off.
     */
    [[nodiscard]] latency_histogram
    latency(command_family const family) const noexcept {
        return _latency ? _latency->histograms[static_cast<std::size_t>(family)] : latency_histogram{};
    }

    /**
     * @brief Be told of every completed command (Huly QB-134; qbm-pgsql's `on_query_complete`).
     * @details @p hook receives one `qb::redis::command_info` per command, on the client's thread, as the command
     *          completes and before its own callback or awaiter sees the result: a value, the server's error
     *          reply, or a failure without an answer -- refused locally, the link lost, a timeout, the client
     *          down. Keep it short; it must not drive this client (no command, no `disconnect()`). The views it
     *          receives are valid only during the call. An exception escaping it is contained and logged. An
     *          empty `std::function` -- the default -- removes it; without a hook a completion costs one
     *          predictable branch. To feed a metrics actor, push from it (`qb::Actor::push`): the event carries
     *          copies, never the views.
     * @return *this
     */
    Redis &
    on_command_complete(std::function<void(command_info const &)> hook) {
        if (hook)
            this->set_hook_(_on_command_complete, std::move(hook));
        else
            this->drop_hook_(_on_command_complete);
        return *this;
    }

    /**
     * @brief A view of this client whose eligible commands are retried (Huly QB-133): the whole command
     *        surface (MULTI and the transaction commands excepted), coroutine and callback forms.
     * @details `co_await redis.retrying().get("k")`. What is retried, when, and how often: `command_retry`.
     *          An ineligible command passes through unchanged. Each command's callback or awaiter sees one
     *          outcome, the last; every re-issue counts in `stats().retries`, every attempt in
     *          `stats().commands`. Cheap to make (a pointer, a liveness token, the policy): make one where it
     *          is used. It must not outlive the client -- checked in debug; a command through a view whose
     *          client is gone fails, and a retry pending when the client goes is dropped, never called. An
     *          awaitable made through it keeps a copy of the view: it may be awaited once the view is gone.
     */
    [[nodiscard]] RetryingClient<Redis<QB_IO_>>
    retrying(qb::redis::command_retry retry = {}) {
        auto alive = this->connector_alive(); // first: on_retry may own the last reference to the client
        return RetryingClient<Redis<QB_IO_>>{*this, std::move(alive), std::move(retry)};
    }

    /**
     * @brief A view of this client that follows a cluster's redirections (Huly QB-129): the whole command
     *        surface (MULTI and the transaction commands excepted), coroutine and callback forms.
     * @details `co_await redis.following_redirects(nodes).get("k")`. A command answered `MOVED <slot> <host>:<port>`
     *          is sent again to that node, one answered `ASK` too, preceded by `ASKING` on the same connection --
     *          the node's client comes from @p nodes, which creates, configures and connects it on first use. A
     *          redirection means the command did not run, so every command is followed, a write included, at
     *          most `policy.max_redirects` times (`redirect_policy`); the callback or the awaiter sees one
     *          outcome, the last. This client is asked first every time: the view keeps no slot map (a cluster
     *          client that routes by slot is Huly QB-130), so a key served by another node costs one MOVED round
     *          trip per command. Every redirection followed counts in this client's `stats().redirects`. Cheap to
     *          make; it must not outlive this client or @p nodes. An awaitable made through it keeps a copy of the
     *          view, its resolver and its bound: it may be awaited once the view is gone.
     * @param nodes The clients of the other nodes, by host and port
     * @param policy How many redirections a command may follow
     */
    [[nodiscard]] RedirectingClient<Redis<QB_IO_>>
    following_redirects(qb::redis::node_pool<Redis<QB_IO_>> &nodes, qb::redis::redirect_policy policy = {}) {
        return RedirectingClient<Redis<QB_IO_>>{*this, this->connector_alive(), nodes.resolver(), std::move(policy)};
    }

    /**
     * @brief `following_redirects` with the nodes resolved by @p resolve: the client for a host and a port, or
     *        nullptr when there is none (the redirection then reaches the caller as the error it is).
     * @param resolve The resolver; it is called on this client's thread, from a reply callback
     * @param policy How many redirections a command may follow
     */
    [[nodiscard]] RedirectingClient<Redis<QB_IO_>>
    following_redirects(std::function<Redis<QB_IO_> *(std::string const &host, std::uint16_t port)> resolve,
                        qb::redis::redirect_policy                                                  policy = {}) {
        auto alive = this->connector_alive(); // first: the resolver may own the last reference to the client
        return RedirectingClient<Redis<QB_IO_>>{*this, std::move(alive), std::move(resolve), std::move(policy)};
    }

    /// What a command keeps of a reference until it is awaited, its closure captures as `[key = key]`: its own copy, which
    /// moves with it. By its name alone, `[key]`, that copy is const, and each move copies it again; and a cl of C++20 gives
    /// such a closure a constructor no exception leaves: a copy refused its memory ended the process (Huly QB-1284).
    template <typename T, typename Func>
    [[nodiscard]] auto
    make_coro_command(Func &&operation) {
        return make_redis_awaiter<T>(std::forward<Func>(operation));
    }

    /** @brief Stop a MONITOR stream before another frame from the current read batch is dispatched. */
    void
    disconnect() noexcept {
        const auto alive = this->connector_alive();
        connector<QB_IO_, Redis<QB_IO_>>::disconnect();
        if (!*alive)
            return; // a callback of that teardown destroyed the client
        // disconnect_now() defers teardown when called inside a reply callback. Close
        // the stream here so already-parsed frames cannot reach that old session.
        if (auto session = std::move(_monitor)) {
            try {
                end_monitor(session, "disconnected");
            } catch (const std::exception &ex) {
                QB_LOG_WARN("[qbm][redis] MONITOR teardown error: " << ex.what());
            } catch (...) {
                QB_LOG_WARN("[qbm][redis] MONITOR teardown threw a non-std exception");
            }
        }
    }
};

// ============================================================================
// Pipeline helper (callback API)
// ============================================================================

/**
 * @class RedisPipeline
 * @brief Optional helper for callback-style pipelining
 *
 * Pipelining is a property of the client: each `command(callback, ...)` (including
 * mixin methods `set()`, `get()`, …) pushes one handler and sends one request in
 * order; Redis returns replies in the same order. Drain with `await()` on the
 * client or `flush()` here.
 *
 * This wrapper only chains the low-level `command<Ret>(callback, name, args...)`.
 * For `set`/`get`/etc., use `client().set(...)` then `flush()`, or call `await()`
 * on the client.
 *
 * @note `flush()` runs the event loop until all pending replies are delivered; it
 *       is unrelated to the Redis command FLUSHDB/FLUSHALL.
 * @tparam QB_IO_ Same transport as Redis<QB_IO_>
 */
template <typename QB_IO_>
class RedisPipeline {
    Redis<QB_IO_> &_client;

public:
    explicit RedisPipeline(Redis<QB_IO_> &client) noexcept
        : _client(client) {}

    [[nodiscard]] Redis<QB_IO_> &
    client() noexcept {
        return _client;
    }
    [[nodiscard]] Redis<QB_IO_> const &
    client() const noexcept {
        return _client;
    }

    /** @brief Same as `client().pending_reply_count()`. */
    [[nodiscard]] std::size_t
    pending_reply_count() const noexcept {
        return _client.pending_reply_count();
    }

    template <typename Ret, typename Func, typename... Args>
    requires std::invocable<Func, Reply<Ret> &&>
    RedisPipeline &
    command(Func &&func, std::string const &name, Args &&...args) {
        _client.template command<Ret>(std::forward<Func>(func), name, std::forward<Args>(args)...);
        return *this;
    }

    /** @brief Drain pending replies (calls `client().await()`). */
    Redis<QB_IO_> &
    flush() {
        return _client.await();
    }
};

// ============================================================================
// Redis Consumer (Pub/Sub)
// ============================================================================

/**
 * @class RedisConsumer
 * @brief CRTP base for Redis Pub/Sub consumers
 *
 * Drives the RESP message loop for subscription-style connections: it tracks
 * predicted subscription state, reconciles the per-channel confirmation frames a
 * single (P)SUBSCRIBE/(P)UNSUBSCRIBE produces, and routes out-of-band MESSAGE /
 * PMESSAGE frames to the derived consumer. Concrete consumers
 * (`RedisCallbackConsumer`, `RedisCoroConsumer`) derive from this via CRTP and
 * implement the `on(message&&)` / `on(error&&)` / `on(disconnected&&)` sinks.
 *
 * @par Destruction
 * A client destroyed directly from its own callback is undefined behaviour, as in 3.3.0: let the callback own the last
 * reference, or call `disconnect()` and destroy the client once the callback has returned. A Debug build of the module stops
 * there and says so (Huly QB-1363). That callback is one that a read of the consumer runs: the callback of a reply,
 * `on_message`, `on_error`, `on_gap`. Outside that read, the callback of a command that ends without a reply,
 * `on_disconnected`, `on_down`, `on_connected`, `on_retry` and the callback of a `connect(callback)` may destroy it.
 *
 * @tparam QB_IO_   I/O transport type (e.g. qb::io::transport::tcp)
 * @tparam Derived  CRTP derived consumer type
 */
template <typename QB_IO_, typename Derived>
class RedisConsumer
    : public connector<QB_IO_, RedisConsumer<QB_IO_, Derived>>
    , public connection_commands<Derived>
    , public subscription_commands<Derived> {
    friend class connector<QB_IO_, RedisConsumer<QB_IO_, Derived>>;
    friend class connection_commands<Derived>;
    friend class subscription_commands<Derived>;
    template <typename, typename>
    friend class handshake_writer;
    friend class HandshakeClient<RedisConsumer<QB_IO_, Derived>>;

    constexpr Derived &
    derived() {
        return static_cast<Derived &>(*this);
    }

public:
    using redis_protocol = typename connector<QB_IO_, RedisConsumer<QB_IO_, Derived>>::redis_protocol;

private:
    enum class MsgType { SUBSCRIBE, UNSUBSCRIBE, PSUBSCRIBE, PUNSUBSCRIBE, SSUBSCRIBE, SUNSUBSCRIBE, MESSAGE, PMESSAGE, SMESSAGE, UNKNOWN };

    static MsgType
    msg_type(const std::string_view &type) {
        static const qb::unordered_flat_map<std::string_view, MsgType> str_to_enum{
            {"message", MsgType::MESSAGE},           {"pmessage", MsgType::PMESSAGE},       {"smessage", MsgType::SMESSAGE},
            {"subscribe", MsgType::SUBSCRIBE},       {"unsubscribe", MsgType::UNSUBSCRIBE}, {"psubscribe", MsgType::PSUBSCRIBE},
            {"punsubscribe", MsgType::PUNSUBSCRIBE}, {"ssubscribe", MsgType::SSUBSCRIBE},   {"sunsubscribe", MsgType::SUNSUBSCRIBE}
        };

        auto it = str_to_enum.find(type);
        return it != str_to_enum.end() ? it->second : MsgType::UNKNOWN;
    }

    /**
     * @struct PendingReply
     * @brief One pending command-reply slot plus its confirmation accounting.
     *
     * A single SUBSCRIBE/UNSUBSCRIBE/PSUBSCRIBE/PUNSUBSCRIBE command with N
     * channels makes Redis emit N separate confirmation frames, but the caller
     * registered exactly one handler. `remaining` counts how many confirmations
     * must still arrive before the handler resolves; intermediate confirmations
     * are absorbed without popping, so the reply/command FIFO never desyncs.
     * Regular commands (HELLO, AUTH, …) use `remaining == 1`.
     */
    struct PendingReply {
        std::unique_ptr<IReply> handler;
        int                     remaining;
        /// True for (P)SUBSCRIBE/(P)UNSUBSCRIBE handlers. Lets the dispatcher tell a
        /// subscription-confirmation handler apart from a regular command handler so a
        /// server that emits more confirmations than predicted cannot pop and
        /// cross-resolve an unrelated command at the head of the FIFO.
        bool is_subscription = false;
    };

    std::deque<PendingReply> _replies;

    /**
     * @struct HeldCommand
     * @brief A command submitted while the consumer was not ready, waiting for the handshake.
     * @details A plain command is serialized at once (`bytes` at the front of `_held_out`); a
     *          (P)(UN)SUBSCRIBE keeps its arguments and is serialized when it leaves, because its
     *          confirmation count is predicted against the subscriptions of the connection it reaches.
     *          It waits until the consumer is ready, or fails once when the consumer goes down.
     */
    struct HeldCommand {
        std::unique_ptr<IReply>  handler;
        std::size_t              bytes    = 0;
        const char              *pubsub   = nullptr; ///< the verb of a held (P|S)(UN)SUBSCRIBE, else null
        bool                     is_unsub = false;
        subscription_kind        kind     = subscription_kind::channel;
        std::vector<std::string> names;
    };

    detail::chained_queue<HeldCommand> _held;
    qb::allocator::pipe<char>          _held_out;

    /// One command put on the link joins `_replies`. What is thrown leaves `handler` the caller's (`serialize_kept_()`).
    void
    queue_reply_(std::unique_ptr<IReply> &handler, int const remaining, bool const is_subscription) {
        PendingReply entry{std::move(handler), remaining, is_subscription};
        try {
            _replies.push_back(std::move(entry));
        } catch (...) {
            handler = std::move(entry.handler);
            throw;
        }
    }

    /// Predicted active subscriptions, advanced synchronously at send time so the
    /// expected confirmation count of "unsubscribe-all" (UNSUBSCRIBE/PUNSUBSCRIBE
    /// with no argument) is exact even when pipelined behind pending subscribes.
    qb::unordered_flat_set<std::string> _pred_channels;
    qb::unordered_flat_set<std::string> _pred_patterns;
    qb::unordered_flat_set<std::string> _pred_shards;
    bool                                _reset_pending = false;

    /// The subscriptions the SERVER confirmed: what a reconnection replays (R5). A confirmation frame adds or
    /// removes its name, a successful RESET clears both; a lost connection keeps them.
    qb::unordered_flat_set<std::string> _confirmed_channels;
    qb::unordered_flat_set<std::string> _confirmed_patterns;
    qb::unordered_flat_set<std::string> _confirmed_shards;

    detail::hook_of<std::function<void(qb::io::gap_info const &)>> _on_gap;

protected:
    /// A hole is pending in the stream: the marker goes before the next item, or at the next ready (R5, R7).
    bool             _gap_pending = false;
    qb::io::gap_info _gap{};

    /// Coalesce one more loss into the pending gap: a reconnect among them names the gap, drops add up.
    void
    mark_gap_(qb::io::gap_reason reason, std::uint64_t lost) noexcept {
        if (!_gap_pending) {
            _gap         = qb::io::gap_info{reason, lost};
            _gap_pending = true;
            return;
        }
        if (reason == qb::io::gap_reason::reconnect)
            _gap.reason = qb::io::gap_reason::reconnect;
        _gap.lost += lost;
    }

    /// A message received that nobody is given: counted, and in the pending gap (R7).
    void
    lose_message_() noexcept {
        mark_gap_(qb::io::gap_reason::overflow, 1);
        ++this->stats_mut_().messages_dropped;
    }

    /// The marker of the pending gap: an empty channel, which a published message never has, and `kind` gap.
    [[nodiscard]] qb::redis::message
    gap_marker_() const {
        qb::redis::message marker;
        marker.kind = qb::redis::message_kind::gap;
        marker.gap  = _gap;
        return marker;
    }

    /// The marker of the pending gap was delivered or queued: the gap is closed, on_gap is told.
    void
    gap_flushed_() {
        const qb::io::gap_info gap = _gap;
        _gap_pending               = false;
        _gap                       = qb::io::gap_info{};
        gap_told_(gap);
    }

    /// A marker has entered the stream, or ended it: counted, and on_gap is told. Last: the hook may destroy the consumer.
    void
    gap_told_(qb::io::gap_info const gap) {
        ++this->stats_mut_().gaps;
        const auto hook = _on_gap; // shared with this call: the hook may replace itself, or destroy the consumer
        if (!hook)
            return;
        try {
            hook->value(gap);
        } catch (const std::exception &ex) {
            QB_LOG_WARN("[qbm][redis] on_gap hook error: " << ex.what());
        } catch (...) {
            QB_LOG_WARN("[qbm][redis] on_gap hook threw a non-std exception");
        }
    }

private:
    using last_call = typename connector<QB_IO_, RedisConsumer<QB_IO_, Derived>>::last_call;

    /// Refuse a command before anything of it is written.
    QB_NOINLINE void
    refuse_(std::unique_ptr<IReply> handler, std::string const &reason) {
        const last_call last{*this, handler};
        handler->fail(reason);
    }

    template <typename Ret, typename Func, typename... Args>
    requires std::invocable<Func, Reply<Ret> &&>
    Derived &
    command(Func &&func, std::string_view const name, Args &&...args) {
        std::unique_ptr<IReply> handler = this->template handler_of_<TReply<Func, Ret>>(std::forward<Func>(func));
        if (!handler) [[unlikely]]
            return derived();
        if (!this->ready_()) [[unlikely]] {
            hold_command_(std::move(handler), name, std::forward<Args>(args)...);
            return derived();
        }
        if (auto error = this->try_put_command([&](std::size_t) { queue_reply_(handler, 1, false); }, name, std::forward<Args>(args)...))
            refuse_(std::move(handler), *error); // nothing queued, nothing written (Huly QB-255)
        return derived();
    }

    /// The command groups' form: the verb resolved at compile time.
    template <typename Ret, typename Func, typename... Args>
    requires std::invocable<Func, Reply<Ret> &&>
    Derived &
    command(Func &&func, known_verb const verb, Args &&...args) {
        return command<Ret>(std::forward<Func>(func), verb.name(), std::forward<Args>(args)...);
    }

    /// The handshake's write path for a plain command: straight to the link.
    template <typename Ret, typename Func, typename... Args>
    void
    direct_command_(Func &&func, std::string_view const name, Args &&...args) {
        std::unique_ptr<IReply> handler = this->template handler_of_<TReply<Func, Ret>>(std::forward<Func>(func));
        if (!handler) [[unlikely]]
            return;
        if (auto error = this->try_put_command([&](std::size_t) { queue_reply_(handler, 1, false); }, name, std::forward<Args>(args)...))
            refuse_(std::move(handler), *error);
    }

    /// A plain command submitted while not ready: held, or failed on the next loop pass when idle or down.
    template <typename... Args>
    QB_NOINLINE void
    hold_command_(std::unique_ptr<IReply> handler, std::string_view const name, Args &&...args) {
        if (!this->holding_()) {
            this->fail_soon_(std::move(handler), this->refusal_text_());
            return;
        }
        if (auto error = this->serialize_kept_(
                _held_out,
                [&](std::size_t const bytes) {
                    auto &entry   = _held.emplace_back();
                    entry.handler = std::move(handler);
                    entry.bytes   = bytes;
                },
                name, std::forward<Args>(args)...))
            refuse_(std::move(handler), *error);
    }

    // RESET is a reply-ordered barrier for Pub/Sub state. Do not infer its
    // outcome at send time: after an error the old subscriptions still exist.
    // Until its reply arrives, later Pub/Sub commands have no reliable count.
    template <typename Func>
    struct ResetCompletion {
        static_assert(qb::detail::owns_callable<Func, Reply<status> &&>::value);
        RedisConsumer                      *owner;
        qb::detail::handed_callable_t<Func> callback; ///< handed on with this object to the command's handler

        ResetCompletion(RedisConsumer *consumer, Func &&func)
            : owner(consumer)
            , callback(qb::detail::to_own<Func>(func)) {}

        void
        operator()(Reply<status> &&reply) {
            owner->_reset_pending = false;
            if (reply.ok()) {
                owner->_pred_channels.clear();
                owner->_pred_patterns.clear();
                owner->_pred_shards.clear();
                owner->_confirmed_channels.clear(); // the server forgot them: nothing to replay
                owner->_confirmed_patterns.clear();
                owner->_confirmed_shards.clear();
            }
            callback(std::move(reply));
        }
    };

    template <typename Func>
    Derived &
    reset_session_command(Func &&func) {
        if (_reset_pending) {
            std::forward<Func>(func)(Reply<status>{false, {}, nullptr, "RESET already pending"});
            return derived();
        }
        const client_life<Func> life{*this};
        ResetCompletion<Func>   completion{this, std::forward<Func>(func)};
        if (!life) [[unlikely]]
            return derived();
        _reset_pending = true;
        try {
            return command<status>(std::move(completion), "RESET");
        } catch (...) {
            if (life)
                _reset_pending = false;
            throw;
        }
    }

    /**
     * @brief Compute the number of confirmation frames Redis will emit and
     *        advance the predicted-subscription state accordingly.
     *
     * SUBSCRIBE/PSUBSCRIBE/SSUBSCRIBE acknowledge once per channel argument (even
     * repeats), so the count is the argument count. The UNSUBSCRIBE forms with
     * explicit names acknowledge once per name; with no name they acknowledge once
     * per currently-subscribed name of their kind (or once when none are). One path
     * for the three kinds (Huly QB-127).
     */
    int
    predict_confirmations(bool is_unsub, subscription_kind kind, const std::vector<std::string> &names) {
        auto &set = kind == subscription_kind::pattern ? _pred_patterns : kind == subscription_kind::shard ? _pred_shards : _pred_channels;
        if (!is_unsub) {
            std::vector<std::string const *> added;
            for (auto const &n : names)
                if (!set.contains(n))
                    added.push_back(&n);
            std::size_t done = 0;
            try {
                for (; done < added.size(); ++done)
                    set.insert(*added[done]);
            } catch (...) { // the command does not leave: none of its names is predicted
                while (done > 0)
                    set.erase(*added[--done]);
                throw;
            }
            return static_cast<int>(names.size());
        }
        if (names.empty()) {
            const int n = std::max<int>(1, static_cast<int>(set.size()));
            set.clear();
            return n;
        }
        for (auto const &n : names)
            set.erase(n);
        return static_cast<int>(names.size());
    }

    /**
     * @brief Issue a (P)SUBSCRIBE/(P)UNSUBSCRIBE and register a single handler
     *        that resolves only after all of its confirmation frames arrive.
     *
     * @param func       Reply<subscription> callback.
     * @param cmd      Redis command verb ("SUBSCRIBE", "PUNSUBSCRIBE", "SSUBSCRIBE", …).
     * @param is_unsub True for the UNSUBSCRIBE forms.
     * @param kind     Channel, pattern or shard channel: the set of names it manages.
     * @param names    Channel/pattern arguments (empty ⇒ unsubscribe-all).
     */
    template <typename Func>
    requires std::invocable<Func, Reply<qb::redis::subscription> &&>
    Derived &
    pubsub_command(Func &&func, const char *cmd, bool is_unsub, subscription_kind kind, const std::vector<std::string> &names) {
        auto handler = this->template handler_of_<TReply<Func, qb::redis::subscription>>(std::forward<Func>(func));
        if (!handler) [[unlikely]]
            return derived();
        if (_reset_pending) {
            refuse_(std::move(handler), "RESET pending; await its reply before Pub/Sub commands");
            return derived();
        }
        if (!this->ready_()) [[unlikely]] {
            hold_pubsub_(std::move(handler), cmd, is_unsub, kind, names);
            return derived();
        }
        put_pubsub_(std::move(handler), cmd, is_unsub, kind, names);
        return derived();
    }

    /// Serialize a (P|S)(UN)SUBSCRIBE on the link and predict its confirmations.
    void
    put_pubsub_(std::unique_ptr<IReply> handler, const char *cmd, bool is_unsub, subscription_kind kind,
                const std::vector<std::string> &names) {
        if (auto error = write_pubsub_(handler, cmd, is_unsub, kind, names))
            refuse_(std::move(handler), *error);
    }

    /// put_pubsub_() but the failure, returned: the handler is then the caller's still.
    [[nodiscard]] std::optional<std::string>
    write_pubsub_(std::unique_ptr<IReply> &handler, const char *cmd, bool is_unsub, subscription_kind kind,
                  const std::vector<std::string> &names) {
        // Serialized first, the prediction advanced only for a command that will reach the server (Huly QB-255).
        const auto keep = [&](std::size_t) {
            queue_reply_(handler, 1, true);
            try {
                _replies.back().remaining = predict_confirmations(is_unsub, kind, names);
            } catch (...) {
                handler = std::move(_replies.back().handler);
                _replies.pop_back();
                throw;
            }
        };
        return names.empty() ? this->try_put_command(keep, cmd) : this->try_put_command(keep, cmd, names);
    }

    /// The handshake's write path for a (P|S)(UN)SUBSCRIBE: straight to the link.
    template <typename Func>
    void
    direct_pubsub_command_(Func &&func, const char *cmd, bool is_unsub, subscription_kind kind, const std::vector<std::string> &names) {
        if (auto handler = this->template handler_of_<TReply<Func, qb::redis::subscription>>(std::forward<Func>(func))) [[likely]]
            put_pubsub_(std::move(handler), cmd, is_unsub, kind, names);
    }

    /// A (P|S)(UN)SUBSCRIBE submitted while not ready: held with its arguments, or failed soon when idle or down.
    QB_NOINLINE void
    hold_pubsub_(std::unique_ptr<IReply> handler, const char *cmd, bool is_unsub, subscription_kind kind,
                 const std::vector<std::string> &names) {
        if (!this->holding_()) {
            this->fail_soon_(std::move(handler), this->refusal_text_());
            return;
        }
        auto  kept_names = names;
        auto &entry      = _held.emplace_back();
        entry.handler    = std::move(handler);
        entry.pubsub     = cmd;
        entry.is_unsub   = is_unsub;
        entry.kind       = kind;
        entry.names      = std::move(kept_names);
    }

    /// Ready: the held work leaves in submission order; a held (P|S)(UN)SUBSCRIBE is predicted now.
    void
    on_ready_() {
        if (!_held.empty()) {
            const auto link = this->told_link_();
            while (!_held.empty()) {
                auto                      &entry = _held.front(); // held until it is on the link, its place in the replies taken
                std::optional<std::string> error;
                if (entry.pubsub)
                    error = write_pubsub_(entry.handler, entry.pubsub, entry.is_unsub, entry.kind, entry.names);
                else
                    this->put_held_bytes_(_held_out, entry.bytes, [this, &entry] { queue_reply_(entry.handler, 1, false); });
                HeldCommand refused;
                if (error)
                    refused.handler = std::move(entry.handler);
                _held.pop_front();
                if (error) {
                    fail_held_entry_(refused, *error);
                    if (!link.holds())
                        return; // that callback ended the link: what is held now is the next one's
                }
            }
            _held_out.reset();
            this->arm_write_();
        }
        derived().consumer_ready_();
    }

    void
    fail_held_entry_(HeldCommand &entry, const std::string &reason) {
        const last_call last{*this, entry.handler};
        try {
            entry.handler->fail(reason);
        } catch (const std::exception &ex) {
            QB_LOG_WARN("[qbm][redis] consumer callback error: " << ex.what());
        } catch (...) {
            QB_LOG_WARN("[qbm][redis] consumer callback threw a non-std exception");
        }
    }

    /// Down: what was held fails once, with the reason; a failure callback that destroys the consumer discards the rest.
    void
    on_down_(const std::string &reason) {
        const auto alive = this->connector_alive();
        auto       held  = std::move(_held);
        _held_out.reset();
        for (; !held.empty(); held.pop_front()) {
            fail_held_entry_(held.front(), reason);
            if (!*alive)
                return;
        }
        derived().consumer_down_();
    }

    Derived &
    self_() noexcept {
        return derived();
    }

    // The consumer's part of each transition; RedisCallbackConsumer and RedisCoroConsumer hide the ones they need.
    void
    consumer_ready_() {}
    void
    consumer_down_() {}
    void
    consumer_lifecycle_start_() {}

    template <typename Ret, typename... Args>
    Reply<Ret>
    command(std::string const &name, Args &&...args) {
        Reply<Ret> value{};
        auto       func = [&value](auto &&reply) {
            value = std::forward<Reply<Ret>>(reply);
        };
        command<Ret>(std::move(func), name, std::forward<Args>(args)...).await();
        return value;
    }

    void
    on(typename redis_protocol::message msg) {
        // disconnect_now() can defer the teardown until this read dispatch returns: the frames the same read
        // brought behind the one whose callback ended the link are the dead link's, as for the client. Delivered,
        // the next message reached a callback that had just disconnected -- or the consumer of the lifecycle it
        // had just begun.
        if (!this->link_open_())
            return;
        try {
            if (!msg.reply) {
                throw ProtoError("Null reply received");
            }
            auto &raw = *msg.reply;

            // Regular command reply (HELLO map, etc.) - not pub/sub
            if (!reply::is_array_or_push(raw)) {
                if (!_replies.empty()) {
                    auto handler = std::move(_replies.front().handler);
                    _replies.pop_front();
                    try {
                        this->complete_(handler, msg.reply);
                    } catch (const std::exception &e) {
                        QB_LOG_WARN("[qbm][redis] consumer error: " << e.what());
                    }
                } else {
                    throw ProtoError("Unexpected non-pub/sub reply with no pending command");
                }
                return;
            }

            if (reply::get_pubsub_size(raw) == 0) {
                throw ProtoError("Invalid message format");
            }
            auto const *elem0 = reply::get_pubsub_element(raw, 0);
            if (!elem0)
                throw ProtoError("Invalid message format");
            auto type = msg_type(reply::parse<std::string_view>(*elem0));

            switch (type) {
                case MsgType::MESSAGE:
                case MsgType::SMESSAGE: // sharded pub/sub (Redis 7+, Huly QB-127): the shape of a message, delivered as one
                    take_message_<qb::redis::message>(raw);
                    return;
                case MsgType::PMESSAGE:
                    take_message_<qb::redis::pmessage>(raw);
                    return;
                case MsgType::SUBSCRIBE:
                case MsgType::UNSUBSCRIBE:
                case MsgType::PSUBSCRIBE:
                case MsgType::PUNSUBSCRIBE:
                case MsgType::SSUBSCRIBE:
                case MsgType::SUNSUBSCRIBE: {
                    confirm_(type, raw); // the server's word on what this consumer is subscribed to
                    // A subscription confirmation. One (P)SUBSCRIBE/(P)UNSUBSCRIBE
                    // over N channels yields N confirmations but only one handler:
                    // absorb the intermediate confirmations and resolve on the last
                    // so the reply/command FIFO stays aligned.
                    if (_replies.empty())
                        throw ProtoError("Subscription confirmation with no pending command");
                    auto &front = _replies.front();
                    if (!front.is_subscription) {
                        // A confirmation frame arrived but the head of the FIFO is a
                        // regular command — the server emitted more confirmations than we
                        // predicted. Drop this stray confirmation instead of popping and
                        // cross-resolving the unrelated command (which would silently
                        // desync the reply/command FIFO for the connection's lifetime).
                        QB_LOG_WARN("[qbm][redis] dropping unexpected subscription confirmation "
                                    "(FIFO head is a regular command)");
                        return;
                    }
                    if (front.remaining > 1) {
                        --front.remaining;
                        return; // keep the handler for the remaining confirmations
                    }
                    auto handler = std::move(front.handler);
                    _replies.pop_front();
                    try {
                        this->complete_(handler, msg.reply);
                    } catch (const std::exception &e) {
                        QB_LOG_WARN("[qbm][redis] consumer error: " << e.what());
                    }
                    return;
                }
                default:
                    break;
            }

            // A RESP3 PUSH frame of a kind this consumer does not know -- `invalidate` from
            // client-side caching (CLIENT TRACKING on this connection), whatever a later server
            // adds -- is OUT OF
            // BAND: it answers no command, so it must not pop the handler at the head of the
            // FIFO. Until 3.2 it did exactly that (Huly QB-141), the class of defect the
            // `is_subscription` guard above was written to kill on the confirmation side, and
            // one that desynchronises the reply/command FIFO for the connection's lifetime.
            // Dropped, and said so; the plain client discards every push the same way. A RESP2
            // ARRAY whose first element is not a pub/sub kind is a different thing and keeps
            // its path below: in subscriber mode that is the reply to a command -- `PING`
            // answers `["pong", ""]` -- and it belongs to the FIFO head.
            if (reply::is_push(raw)) {
                QB_LOG_WARN("[qbm][redis] dropping PUSH frame of unknown kind '" << reply::parse<std::string_view>(*elem0)
                                                                                 << "' (out of band: it resolves no pending command)");
                return;
            }

            if (!_replies.empty()) {
                auto handler = std::move(_replies.front().handler);
                _replies.pop_front();
                try {
                    this->complete_(handler, msg.reply);
                } catch (const std::exception &e) {
                    QB_LOG_WARN("[qbm][redis] consumer error: " << e.what());
                }
            } else {
                throw ProtoError("Unknown message type");
            }
        } catch (std::bad_alloc const &) {
            // Something of this frame could not be kept, a confirmed name or a line of a log: what follows it would be
            // counted against another command. The link ends, and tells the commands in flight (Huly QB-1284).
            QB_LOG_CRIT("[qbm][redis] no memory for a frame read; dropping connection");
            this->drop_unresponsive_link_();
        } catch (std::exception &e) {
            if (!_replies.empty()) {
                const auto link    = this->told_link_();
                auto       handler = std::move(_replies.front().handler);
                _replies.pop_front();
                try {
                    const last_call last{*this, handler};
                    (*handler)(nullptr); // Completes awaitable with error
                } catch (const std::exception &ex) {
                    QB_LOG_WARN("[qbm][redis] consumer callback error while reporting a protocol error: " << ex.what());
                } catch (...) {
                    QB_LOG_WARN("[qbm][redis] consumer callback threw a non-std exception while reporting a protocol error");
                }
                if (!link.holds())
                    return; // that callback ended the link: on_error is told nothing more of it
            }
            on(qb::redis::error{detail::told_text(e.what()), nullptr});
        }
    }

    /**
     * @brief Hand a published message out, contained in its own try/catch like every other handler dispatch.
     * @details A throwing user message callback (or a malformed MESSAGE frame) must NOT propagate to `on()`'s own catch,
     *          which would fail an unrelated pending command and desync the FIFO: a pub/sub message has no pending reply
     *          of its own. One there is no memory for is one more lost, and the stream says so (Huly QB-1284).
     */
    template <typename Message>
    void
    take_message_(ReplyValue const &raw) {
        ++this->stats_mut_().messages_received;
        bool kept = false;
        try {
            derived().on([&raw, &kept] {
                auto message = parse<Message>(raw);
                kept         = true;
                return message;
            }());
        } catch (std::bad_alloc const &e) {
            if (!kept)
                lose_message_();
            QB_LOG_WARN("[qbm][redis] message handler error: " << e.what());
        } catch (const std::exception &e) {
            QB_LOG_WARN("[qbm][redis] message handler error: " << e.what());
        }
    }

    /// Record what a confirmation frame says: a name subscribed or unsubscribed, server-side.
    void
    confirm_(MsgType type, const ReplyValue &raw) {
        auto const *name = reply::get_pubsub_element(raw, 1);
        if (!name || name->is_null())
            return; // UNSUBSCRIBE from nothing: no name
        auto value = std::string{reply::parse<std::string_view>(*name)};
        switch (type) {
            case MsgType::SUBSCRIBE:
                _confirmed_channels.insert(std::move(value));
                break;
            case MsgType::UNSUBSCRIBE:
                _confirmed_channels.erase(value);
                break;
            case MsgType::PSUBSCRIBE:
                _confirmed_patterns.insert(std::move(value));
                break;
            case MsgType::PUNSUBSCRIBE:
                _confirmed_patterns.erase(value);
                break;
            case MsgType::SSUBSCRIBE:
                _confirmed_shards.insert(std::move(value));
                break;
            case MsgType::SUNSUBSCRIBE:
                _confirmed_shards.erase(value);
                break;
            default:
                break;
        }
    }

    /// The session a reconnection replays: the confirmed subscriptions (R5).
    [[nodiscard]] bool
    has_session_to_replay_() const noexcept {
        return !_confirmed_channels.empty() || !_confirmed_patterns.empty() || !_confirmed_shards.empty();
    }

    /**
     * @brief Replay the confirmed subscriptions through the handshake's handle (R5).
     * @details Copied before the first suspension: the confirmations of the replay land in the same sets.
     *          Messages for a channel confirmed early may arrive before the replay ends; they queue behind the
     *          gap marker the lost connection left pending.
     */
    qb::io::async::task<std::optional<std::string>>
    replay_session_(typename connector<QB_IO_, RedisConsumer<QB_IO_, Derived>>::handshake_client &hs) {
        std::vector<std::string> channels(_confirmed_channels.begin(), _confirmed_channels.end());
        std::vector<std::string> patterns(_confirmed_patterns.begin(), _confirmed_patterns.end());
        std::vector<std::string> shards(_confirmed_shards.begin(), _confirmed_shards.end());
        if (!channels.empty()) {
            auto r = co_await hs.subscribe(channels);
            if (!r)
                co_return r.error();
        }
        if (!patterns.empty()) {
            auto r = co_await hs.psubscribe(patterns);
            if (!r)
                co_return r.error();
        }
        // One SSUBSCRIBE per shard channel: on a cluster, names of several slots in one call are refused
        // (CROSSSLOT), and the consumer does not compute slots.
        for (auto const &shard : shards) {
            auto r = co_await hs.ssubscribe(shard);
            if (!r)
                co_return r.error();
        }
        co_return std::nullopt;
    }

    /// The link is gone (the connector's on(disconnected)). Runs nothing of the application's: fail_next_in_flight_() does.
    void
    on_link_lost_() {
        // Predicted subscription state is meaningless across a reconnect. A RESET in flight clears
        // _reset_pending through its own completion, failed below; a held one keeps it set.
        _pred_channels.clear();
        _pred_patterns.clear();
        _pred_shards.clear();
        // Whatever the server publishes until the next connection is ready is lost: a gap (R5). A link that
        // never carried a message -- the first connection's failed handshake -- leaves none.
        if (this->ever_ready_())
            mark_gap_(qb::io::gap_reason::reconnect, 0);
    }

    /// Whether a command sent on the link waits for its reply.
    [[nodiscard]] bool
    has_in_flight_() const noexcept {
        return !_replies.empty();
    }

    /// Whether a command waits for the client to be ready.
    [[nodiscard]] bool
    holds_commands_() const noexcept {
        return !_held.empty();
    }

    /// Fail the next command the lost link had in flight; false when none is left. `_replies` holds that link's alone
    /// until the last has failed: only a ready client adds to it. The callback runs last: it may wait for the next link,
    /// which fails the rest from inside it, or destroy the consumer.
    bool
    fail_next_in_flight_() {
        if (_replies.empty())
            return false;
        auto handler = std::move(_replies.front().handler);
        _replies.pop_front();
        const last_call last{*this, handler};
        try {
            (*handler)(nullptr);
        } catch (const std::exception &ex) {
            QB_LOG_WARN("[qbm][redis] consumer callback error: " << ex.what());
        } catch (...) {
            // Runs from dispose() under the libev C callback: a non-std exception
            // escaping here would terminate the process.
            QB_LOG_WARN("[qbm][redis] consumer callback threw a non-std exception");
        }
        return true;
    }

    /// A connect() leaves idle or down: a consumer's stream reopens (R6).
    void
    on_lifecycle_start_() {
        derived().consumer_lifecycle_start_();
    }

    void
    on(qb::redis::error &&error) { // handler-access: this class's own on(message) calls it
        QB_LOG_WARN("[qbm][redis] parse error: " << error.what);
        if constexpr (has_method_on<Derived, void, qb::redis::error>::value)
            derived().on(std::forward<qb::redis::error>(error));
    }

public:
    RedisConsumer() = default;
    explicit RedisConsumer(qb::io::uri uri)
        : connector<QB_IO_, RedisConsumer<QB_IO_, Derived>>(std::move(uri)) {}

    /** @brief The client's `await()`, over this consumer's commands: see `Redis::await()`. */
    Derived &
    await() {
        this->pump_while_([this] { return !_replies.empty() || !_held.empty() || this->_failing_soon != 0; });
        return derived();
    }

    /** @brief Number of subscription/command replies still awaited, sent or held (debugging). */
    [[nodiscard]] std::size_t
    pending_reply_count() const noexcept {
        return _replies.size() + _held.size();
    }

    /**
     * @brief Called each time a gap marker enters the stream, with what it carries (R5, R7).
     * @details A reconnection leaves a gap of unknown size (`gap_reason::reconnect`); a full queue one of
     *          `lost` dropped messages (`gap_reason::overflow`). Consecutive losses coalesce into one marker.
     *          Told just before `cb_consumer`'s `on_message` is given the marker, once `co_consumer`'s queue has taken it, or
     *          as its `receive()` gives the marker of a hole the stream ended on. A
     *          `disconnect()` made here is the last word on that link: the message behind the marker goes with it, and so
     *          does the marker of a `cb_consumer`; a `co_consumer` still receives the marker it had queued.
     */
    Derived &
    on_gap(std::function<void(qb::io::gap_info const &)> hook) {
        if (hook)
            this->set_hook_(_on_gap, std::move(hook));
        else
            this->drop_hook_(_on_gap);
        return derived();
    }

    template <typename T, typename Func>
    [[nodiscard]] auto
    make_coro_command(Func &&operation) {
        return make_redis_awaiter<T>(std::forward<Func>(operation));
    }
};

// ============================================================================
// Callback Consumer
// ============================================================================

/**
 * @class RedisCallbackConsumer
 * @brief Pub/Sub consumer with callback-based message handling
 *
 * Set on_message(), on_error(), on_disconnected() before subscribing.
 *
 * @par Destruction
 * As `RedisConsumer` says: not directly from a callback that its own read runs, `on_message` first. Let the callback own the
 * last reference, or call `disconnect()` and destroy the consumer once the callback has returned.
 */
template <typename QB_IO_>
class RedisCallbackConsumer : public RedisConsumer<QB_IO_, RedisCallbackConsumer<QB_IO_>> {
    friend struct has_method_on<RedisCallbackConsumer<QB_IO_>, void, qb::redis::error>;
    friend RedisConsumer<QB_IO_, RedisCallbackConsumer<QB_IO_>>;

    using cb_msg_t  = std::function<void(qb::redis::message &&)>;
    using cb_err_t  = std::function<void(qb::redis::error &&)>;
    using cb_disc_t = std::function<void(qb::io::down_reason)>;

    // Sinks default to a no-op and are NEVER left empty (the ctor and setters below fall back to the
    // no-op), so dispatch is an UNCONDITIONAL call — no per-event `if (cb)` branch. This matters for
    // `_on_message` under a busy subscription: the happy path is a single indirect call, nothing to
    // predict or skip. A sink may be replaced from within its own running handler: a sink runs under
    // the consumer's read, which keeps what is replaced until it is over (`detail::ended_callables`) --
    // but for the marker told at ready, whose call holds a share of its own.
    // By pointer, never null: a sink that owns the last reference to the consumer ends after the setter is done with it.
    detail::hook_of<cb_msg_t> _on_message = std::make_shared<detail::kept_hook<cb_msg_t>>([](qb::redis::message &&) {});
    detail::hook_of<cb_err_t> _on_error   = std::make_shared<detail::kept_hook<cb_err_t>>([](qb::redis::error &&) {});

    // Exception safety of the user callable is handled UPSTREAM: RedisConsumer::on wraps the
    // message/pmessage dispatch in try/catch, and qb::protocol::redis::onMessage adds a
    // catch(...) backstop before the libev noexcept boundary — so a throwing handler is contained
    // and never terminates. These dispatchers therefore stay branch-free.
    void
    on(qb::redis::message &&msg) {
        if (this->_gap_pending) [[unlikely]]
            if (!deliver_gap_())
                return; // the ended link's, as the frames behind it: the loss that follows leaves a gap of its own
        _on_message->value(std::move(msg));
    }

    /// The pending gap's marker, through on_message, before the next item (R5). False when on_gap or on_message ended the
    /// link: nothing more is told of what it brought.
    [[nodiscard]] QB_NOINLINE bool
    deliver_gap_() {
        const auto link   = this->told_link_();
        auto       marker = this->gap_marker_();
        this->gap_flushed_();
        if (!link.holds())
            return false;
        const auto sink = _on_message;
        sink->value(std::move(marker));
        return link.holds();
    }

    /// Ready: the pending gap's marker goes out even when no message follows yet. This runs from the handshake,
    /// not from a dispatch that contains a throwing callback, so it contains its own.
    void
    consumer_ready_() {
        if (!this->_gap_pending)
            return;
        try {
            (void) deliver_gap_();
        } catch (const std::exception &ex) {
            QB_LOG_WARN("[qbm][redis] cb_consumer on_message error (gap marker): " << ex.what());
        } catch (...) {
            QB_LOG_WARN("[qbm][redis] cb_consumer on_message threw a non-std exception (gap marker)");
        }
    }

    void
    on(qb::redis::error &&error) {
        _on_error->value(std::move(error));
    }

public:
    explicit RedisCallbackConsumer(qb::io::uri uri = {}, cb_msg_t &&on_message = cb_msg_t{}, cb_err_t &&on_error = cb_err_t{},
                                   cb_disc_t &&on_disconnected = cb_disc_t{})
        : RedisConsumer<QB_IO_, RedisCallbackConsumer<QB_IO_>>(std::move(uri)) {
        // Keep the no-op default unless a real callable was supplied — a passed-but-empty sink must
        // not leave the member empty (dispatch is branch-free and would throw bad_function_call).
        if (on_message)
            _on_message->value = std::move(on_message);
        if (on_error)
            _on_error->value = std::move(on_error);
        if (on_disconnected)
            this->on_disconnected(std::move(on_disconnected)); // the connector's: once per ready connection lost
    }

    RedisCallbackConsumer &
    on_message(cb_msg_t &&cb) {
        if (!cb)
            cb = [](qb::redis::message &&) {
            };
        this->set_hook_(_on_message, std::move(cb));
        return *this;
    }

    RedisCallbackConsumer &
    on_error(cb_err_t &&cb) {
        if (!cb)
            cb = [](qb::redis::error &&) {
            };
        this->set_hook_(_on_error, std::move(cb));
        return *this;
    }
};

// ============================================================================
// Coroutine Consumer (receive() API)
// ============================================================================

/**
 * @class RedisCoroConsumer
 * @brief Pub/Sub consumer with coroutine-based receive() API.
 *
 * Use receive() to pull messages sequentially: co_await consumer.receive()
 * suspends until a message arrives. Returns std::nullopt when the channel
 * is closed (e.g. disconnected).
 *
 * @code
 * co_await consumer.subscribe("mychan");
 * while (auto msg = co_await consumer.receive()) {
 *     process(*msg);
 * }
 * @endcode
 *
 * The internal message queue defaults to DEFAULT_MSG_CAPACITY slots.
 * Pass a larger capacity to the URI constructor if bursty pub/sub can
 * outpace your receive loop. Optional on_message_dropped() reports drops
 * when the buffer is full (otherwise a warning is logged).
 *
 * The queue closes when the consumer goes down -- disconnect(), a peer drop with no
 * auto-reconnect armed, a run that gave up: receive() yields what was already
 * received, the gap marker of messages dropped that none told yet, then std::nullopt
 * for as long as the consumer stays down, so the loop above ends. After the next
 * connect() receive() serves the new connection, starting with anything received
 * before and not yet read. A loss that an auto-reconnect recovers from leaves the
 * queue open: receive() waits, then yields a gap marker (`msg->is_gap()`) ahead of
 * the new link's messages. Every new link, a reconnection's or a connect()'s, replays
 * the subscriptions the server had confirmed before the consumer is ready.
 *
 * @par Destruction
 * As `RedisConsumer` says: not directly from a callback that its own read runs. Let the callback own the last reference, or
 * call `disconnect()` and destroy the consumer once the callback has returned.
 */
template <typename QB_IO_>
class RedisCoroConsumer : public RedisConsumer<QB_IO_, RedisCoroConsumer<QB_IO_>> {
    friend RedisConsumer<QB_IO_, RedisCoroConsumer<QB_IO_>>;

    /// Default buffered capacity for co_await receive() (tune for burst tolerance).
    static constexpr size_t DEFAULT_MSG_CAPACITY = 8192;

    using message_drop_callback = std::function<void(qb::redis::message &&)>;
    using message_channel       = qb::io::async::channel<qb::redis::message>;

    size_t                                 _msg_capacity = DEFAULT_MSG_CAPACITY;
    std::unique_ptr<message_channel>       _msg_channel  = std::make_unique<message_channel>(DEFAULT_MSG_CAPACITY);
    detail::hook_of<message_drop_callback> _on_message_dropped;
    /// The pending gap holds a reconnection the stream went past -- ready again, and no room for its marker: a hole inside
    /// the stream, as a dropped message is, where the loss of the last link is only what the stream ended on.
    bool _hole_untold = false;

    /**
     * @brief Queue the pending gap's marker, with room left for the item behind it (R5, R7).
     * @return Whether it was queued: a full queue keeps the gap pending, and the item is one more loss.
     */
    QB_NOINLINE bool
    queue_gap_() {
        auto &channel = *_msg_channel;
        if (channel.is_closed())
            return false;
        if (channel.capacity() >= 2 && channel.size() + 2 > channel.capacity())
            return false; // no room for the marker AND what follows it: keep coalescing
        if (!queued_(this->gap_marker_()))
            return false;
        _hole_untold = false;
        this->gap_flushed_();
        return true;
    }

    /// Whether the stream, if it ended now, would end on a hole no marker told: messages dropped, or a reconnection it went past.
    [[nodiscard]] bool
    ends_on_a_hole_() const noexcept {
        return this->_gap_pending && (this->_gap.lost != 0 || _hole_untold);
    }

    /**
     * @brief The marker of the hole a stream ended on, which the queue never had a place for: given once, by receive(), in
     *        front of the stream's end (Huly QB-1284).
     * @details It says what a marker queued before the last link was lost would have said: `overflow` and the messages
     *          dropped, `reconnect` when the stream went past one. The loss the stream ended on stays pending, for the next
     *          lifecycle's ready, as when nothing was dropped. on_gap is told last: it may destroy the consumer.
     */
    [[nodiscard]] QB_NOINLINE qb::redis::message
                              last_gap_() {
        qb::redis::message marker;
        marker.kind        = qb::redis::message_kind::gap;
        marker.gap         = qb::io::gap_info{_hole_untold ? qb::io::gap_reason::reconnect : qb::io::gap_reason::overflow, this->_gap.lost};
        _hole_untold       = false;
        this->_gap         = qb::io::gap_info{};
        this->_gap_pending = this->ever_ready_();
        this->gap_told_(marker.gap);
        return marker;
    }

    /// Whether `item` joined the queue. A place there is no memory for is a place there is not (Huly QB-1284).
    [[nodiscard]] bool
    queued_(qb::redis::message &&item) noexcept {
        try {
            return _msg_channel->try_send(std::move(item));
        } catch (std::bad_alloc const &) {
            return false;
        }
    }

    /// The queue was full: one more message lost, counted in the pending gap (R7).
    QB_NOINLINE void
    drop_message_(qb::redis::message &&msg) {
        this->lose_message_();
        if (const auto hook = _on_message_dropped) { // shared with this call, as on_gap is
            try {
                hook->value(std::move(msg));
            } catch (const std::exception &ex) {
                QB_LOG_WARN("[qbm][redis] coro consumer on_message_dropped error: " << ex.what());
            } catch (...) {
                QB_LOG_WARN("[qbm][redis] coro consumer on_message_dropped threw a non-std exception");
            }
        } else {
            QB_LOG_WARN("[qbm][redis] coro consumer: message dropped (buffer full)");
        }
    }

    void
    enqueue_pubsub_message(qb::redis::message &&msg) {
        if (this->_gap_pending) [[unlikely]] {
            const auto link = this->told_link_();
            if (!queue_gap_()) {
                drop_message_(std::move(msg));
                return;
            }
            if (!link.holds())
                return; // on_gap ended the link: neither queued nor told dropped, as the frames behind it
        }
        if (queued_(std::move(msg))) [[likely]]
            return;
        drop_message_(std::move(msg));
    }

    /// Ready: the pending gap's marker joins the stream even when no message follows yet. With no room for it, the stream
    /// goes on past the reconnection it tells.
    void
    consumer_ready_() {
        if (this->_gap_pending && !queue_gap_())
            _hole_untold = this->_gap.reason == qb::io::gap_reason::reconnect;
    }

    /// Down: the stream ends -- receive() delivers what was queued, the marker of a hole none told, then std::nullopt (R6).
    void
    consumer_down_() {
        _msg_channel->close();
    }

    /**
     * @brief A connect() leaves idle or down: the stream of the new lifecycle.
     * @details A channel closes for good, and the consumer outlives its lifecycles: the queue `down` closed is
     *          replaced, carrying over in order what was received and not yet read. A receiver the close woke
     *          and that resumes after the swap sees the old channel gone and yields std::nullopt (the channel's
     *          own liveness guard); what it would have drained is in the new queue.
     */
    void
    consumer_lifecycle_start_() {
        if (!_msg_channel->is_closed())
            return;
        auto fresh = std::make_unique<message_channel>(_msg_capacity);
        _msg_channel.swap(fresh);
        while (auto unread = fresh->try_recv())
            if (!queued_(std::move(*unread))) // never full, same capacity and at most as many: no memory
                this->lose_message_();
    }

    void
    on(qb::redis::message &&msg) {
        enqueue_pubsub_message(std::move(msg));
    }

    void
    on(qb::redis::pmessage &&msg) {
        // pmessage inherits from message; store as message (pattern is in base)
        qb::redis::message m = std::move(msg);
        enqueue_pubsub_message(std::move(m));
    }

public:
    RedisCoroConsumer() = default;

    explicit RedisCoroConsumer(qb::io::uri uri, size_t message_channel_capacity = DEFAULT_MSG_CAPACITY)
        : RedisConsumer<QB_IO_, RedisCoroConsumer<QB_IO_>>(std::move(uri))
        , _msg_capacity(message_channel_capacity)
        , _msg_channel(std::make_unique<message_channel>(message_channel_capacity)) {}

    /**
     * @brief Optional callback when the internal queue is full and a message is dropped.
     * @return *this
     */
    RedisCoroConsumer &
    on_message_dropped(message_drop_callback cb) {
        if (cb)
            this->set_hook_(_on_message_dropped, std::move(cb));
        else
            this->drop_hook_(_on_message_dropped);
        return *this;
    }

    /** @brief Configured capacity of the internal pub/sub message queue. */
    [[nodiscard]] size_t
    message_channel_capacity() const noexcept {
        return _msg_capacity;
    }

    /**
     * @brief Receive the next pub/sub message (coroutine awaitable).
     * @return std::optional<message> - has value when a message arrived, or
     *         a gap marker (`is_gap()`: a reconnection or a full queue left a
     *         hole there); nullopt only once the consumer is DOWN and what it
     *         queued is read -- `down_reason()` says why. A loss an armed run
     *         recovers from does not end it (Huly QB-126b).
     *
     * A stream that ends on a hole no marker told -- the queue was full, or had no
     * memory, when messages were dropped, and none came after; or it went past a
     * reconnection the same way -- gives that marker once, after what was queued and
     * before the first nullopt: it is counted and `on_gap` told then (Huly QB-1284).
     * The loss of the link the stream ended on is no such hole.
     *
     * Direct coroutine member (NOT an immediately-invoked lambda `[this]{...}()`):
     * the lambda closure would be a temporary destroyed at the end of this call,
     * leaving the coroutine frame referencing freed memory for `this`
     * (dangling-closure UAF — ASan-blind stack corruption that crashes under some
     * compilers' frame layouts). The consumer object owns the coroutine's `this`.
     */
    [[nodiscard]] qb::io::async::task<std::optional<qb::redis::message>>
    receive() {
        // What is queued is taken at once: nothing runs in between, and no wait is made.
        if (auto queued = _msg_channel->try_recv())
            co_return queued;
        if (!_msg_channel->is_closed()) {
            const auto alive  = this->connector_alive(); // the consumer may be destroyed while this waits
            auto       waited = co_await _msg_channel->recv();
            if (waited || !*alive)
                co_return waited;
        }
        // The stream has ended, and what it queued is read: the hole it ended on, once, then nothing.
        if (_msg_channel->is_closed() && ends_on_a_hole_()) [[unlikely]]
            co_return last_gap_();
        co_return std::nullopt;
    }

    ~RedisCoroConsumer() {
        _msg_channel->close();
    }
};

// ============================================================================
// Handshake write handle
// ============================================================================

/**
 * @class handshake_writer
 * @brief What every `HandshakeClient` shares: the write path of one handshake, and nothing past it.
 * @details A command written while the handshake it was made for runs on its link goes straight to the wire,
 *          ahead of everything the client holds; any other time -- before, after, through a copy that
 *          outlived the hook -- it fails with "handshake over" and writes nothing. Copyable: a copy is the
 *          same handle.
 * @tparam Owner the client or consumer class whose connector made it
 * @tparam Self  the HandshakeClient specialization (CRTP, for the command mixins)
 */
template <typename Owner, typename Self>
class handshake_writer {
protected:
    Owner                *_owner;
    std::shared_ptr<bool> _alive;
    std::uint64_t         _id;

    constexpr Self &
    self() {
        return static_cast<Self &>(*this);
    }

    template <typename>
    friend class client_life;
    [[nodiscard]] std::shared_ptr<bool> const &
    life_() const noexcept {
        return _alive;
    }

public:
    handshake_writer(Owner &owner, std::shared_ptr<bool> alive, std::uint64_t id) noexcept
        : _owner(&owner)
        , _alive(std::move(alive))
        , _id(id) {}

    /** @brief Whether a command written now reaches the handshake's link. */
    [[nodiscard]] bool
    live() const noexcept {
        return *_alive && _owner->handshake_live_(_id);
    }

    /** @brief Send a raw command on the handshake's link (callback API); "handshake over" once it ended. */
    template <typename Ret, typename Func, typename... Args>
    requires std::invocable<Func, Reply<Ret> &&>
    Self &
    command(Func &&func, std::string const &name, Args &&...args) {
        if (!live()) {
            TReply<Func, Ret>{std::forward<Func>(func)}.fail("handshake over");
            return self();
        }
        _owner->template direct_command_<Ret>(std::forward<Func>(func), name, std::forward<Args>(args)...);
        return self();
    }

    /// The command groups' form: the verb resolved at compile time.
    template <typename Ret, typename Func, typename... Args>
    requires std::invocable<Func, Reply<Ret> &&>
    Self &
    command(Func &&func, known_verb const verb, Args &&...args) {
        if (!live()) {
            TReply<Func, Ret>{std::forward<Func>(func)}.fail("handshake over");
            return self();
        }
        _owner->template direct_command_<Ret>(std::forward<Func>(func), verb.name(), std::forward<Args>(args)...);
        return self();
    }

    /**
     * @brief Send a raw command on the handshake's link and await its reply (co_await API).
     * @details The awaitable keeps a copy of the handle, which is the same handle: awaited once the hook is over, it fails
     *          with "handshake over".
     */
    template <typename Ret, typename... Args>
    auto
    command(std::string const &name, Args &&...args) {
        return make_redis_awaiter<Ret>(
            [handle = self(), name = name,
             args_tuple = std::make_tuple(detail::kept_argument(std::forward<Args>(args))...)](auto &&callback) mutable {
                std::apply([&handle, &callback,
                            &name](auto &&...a) { handle.template command<Ret>(std::move(callback), name, std::forward<decltype(a)>(a)...); },
                           std::move(args_tuple));
            });
    }

    template <typename T, typename Func>
    [[nodiscard]] auto
    make_coro_command(Func &&operation) {
        return make_redis_awaiter<T>(std::forward<Func>(operation));
    }
};

/**
 * @brief The plain client's handshake handle: its whole command surface, on the handshake's link.
 */
template <typename QB_IO_>
class HandshakeClient<Redis<QB_IO_>>
    : public handshake_writer<Redis<QB_IO_>, HandshakeClient<Redis<QB_IO_>>>
    , public connection_commands<HandshakeClient<Redis<QB_IO_>>>
    , public server_commands<HandshakeClient<Redis<QB_IO_>>>
    , public key_commands<HandshakeClient<Redis<QB_IO_>>>
    , public string_commands<HandshakeClient<Redis<QB_IO_>>>
    , public list_commands<HandshakeClient<Redis<QB_IO_>>>
    , public hash_commands<HandshakeClient<Redis<QB_IO_>>>
    , public set_commands<HandshakeClient<Redis<QB_IO_>>>
    , public sorted_set_commands<HandshakeClient<Redis<QB_IO_>>>
    , public hyperloglog_commands<HandshakeClient<Redis<QB_IO_>>>
    , public geo_commands<HandshakeClient<Redis<QB_IO_>>>
    , public scripting_commands<HandshakeClient<Redis<QB_IO_>>>
    , public publish_commands<HandshakeClient<Redis<QB_IO_>>>
    , public stream_commands<HandshakeClient<Redis<QB_IO_>>>
    , public bitmap_commands<HandshakeClient<Redis<QB_IO_>>>
    , public transaction_commands<HandshakeClient<Redis<QB_IO_>>>
    , public cluster_commands<HandshakeClient<Redis<QB_IO_>>>
    , public acl_commands<HandshakeClient<Redis<QB_IO_>>>
    , public module_commands<HandshakeClient<Redis<QB_IO_>>>
    , public function_commands<HandshakeClient<Redis<QB_IO_>>> {
    using writer = handshake_writer<Redis<QB_IO_>, HandshakeClient<Redis<QB_IO_>>>;

public:
    using writer::command;
    using writer::writer;
    using publish_commands<HandshakeClient<Redis<QB_IO_>>>::publish;
    using server_commands<HandshakeClient<Redis<QB_IO_>>>::command;
};

/**
 * @brief A consumer's handshake handle: the connection and subscription commands, on the handshake's link.
 */
template <typename QB_IO_, typename Derived>
class HandshakeClient<RedisConsumer<QB_IO_, Derived>>
    : public handshake_writer<RedisConsumer<QB_IO_, Derived>, HandshakeClient<RedisConsumer<QB_IO_, Derived>>>
    , public connection_commands<HandshakeClient<RedisConsumer<QB_IO_, Derived>>>
    , public subscription_commands<HandshakeClient<RedisConsumer<QB_IO_, Derived>>> {
    using writer = handshake_writer<RedisConsumer<QB_IO_, Derived>, HandshakeClient<RedisConsumer<QB_IO_, Derived>>>;
    friend class subscription_commands<HandshakeClient<RedisConsumer<QB_IO_, Derived>>>;

    /// subscription_commands' entry point: a (P)(UN)SUBSCRIBE on the handshake's link.
    template <typename Func>
    requires std::invocable<Func, Reply<qb::redis::subscription> &&>
    HandshakeClient &
    pubsub_command(Func &&func, const char *cmd, bool is_unsub, subscription_kind kind, const std::vector<std::string> &names) {
        if (!this->live()) {
            TReply<Func, qb::redis::subscription>{std::forward<Func>(func)}.fail("handshake over");
            return *this;
        }
        this->_owner->direct_pubsub_command_(std::forward<Func>(func), cmd, is_unsub, kind, names);
        return *this;
    }

public:
    using writer::command;
    using writer::writer;
};

// ============================================================================
// Retrying view (Huly QB-133)
// ============================================================================

namespace retry_detail {

/// The arguments of a serialized command, its verb excluded: the RESP array `put_in_pipe` wrote, read back.
[[nodiscard]] inline bool
read_command_frame(std::string_view frame, std::vector<std::string> &parts) {
    auto line = [&frame](std::size_t &pos, char tag) -> std::optional<long long> {
        if (pos >= frame.size() || frame[pos] != tag)
            return std::nullopt;
        const auto end = frame.find("\r\n", pos);
        if (end == std::string_view::npos)
            return std::nullopt;
        long long n = 0;
        for (std::size_t i = pos + 1; i < end; ++i) {
            if (frame[i] < '0' || frame[i] > '9')
                return std::nullopt;
            n = n * 10 + (frame[i] - '0');
        }
        pos = end + 2;
        return n;
    };
    std::size_t pos   = 0;
    const auto  count = line(pos, '*');
    if (!count || *count < 1)
        return false;
    for (long long i = 0; i < *count; ++i) {
        const auto len = line(pos, '$');
        if (!len || pos + static_cast<std::size_t>(*len) + 2 > frame.size())
            return false;
        if (i > 0) // the verb is the view's own `name`
            parts.emplace_back(frame.substr(pos, static_cast<std::size_t>(*len)));
        pos += static_cast<std::size_t>(*len) + 2;
    }
    return pos == frame.size();
}

[[nodiscard]] inline bool
equals_folded(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size())
        return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        const auto ca = (a[i] >= 'a' && a[i] <= 'z') ? static_cast<char>(a[i] - 'a' + 'A') : a[i];
        if (ca != b[i])
            return false;
    }
    return true;
}

/**
 * @brief Whether an idempotent write stays one with these arguments: SET with NX, XX or GET does not (its reply
 *        would depend on the first attempt), nor ZADD with INCR (it accumulates).
 */
[[nodiscard]] inline bool
idempotent_form(std::string_view verb, std::vector<std::string> const &parts) noexcept {
    if (equals_folded(verb, "SET")) {
        for (std::size_t i = 2; i < parts.size(); ++i) // after the key and the value
            if (equals_folded(parts[i], "NX") || equals_folded(parts[i], "XX") || equals_folded(parts[i], "GET"))
                return false;
        return true;
    }
    if (equals_folded(verb, "ZADD")) {
        for (std::size_t i = 1; i < parts.size(); ++i) // a member spelled INCR counts too: the view errs on no retry
            if (equals_folded(parts[i], "INCR"))
                return false;
        return true;
    }
    return true;
}

/// A server error worth another attempt: the first word of LOADING, BUSY, TRYAGAIN or MASTERDOWN.
[[nodiscard]] inline bool
transient_server_error(std::string_view error) noexcept {
    const auto word = error.substr(0, error.find(' '));
    return word == "LOADING" || word == "BUSY" || word == "TRYAGAIN" || word == "MASTERDOWN";
}

} // namespace retry_detail

/// The callback of one attempt. Its end releases nothing: the state sees to the end of what the application gave.
template <typename State>
struct attempt_reply {
    std::shared_ptr<State> state;

    template <typename Told>
    void
    operator()(Told &&reply) const {
        state->settle(std::forward<Told>(reply));
    }
};
template <typename State>
inline constexpr bool ends_quietly_v<attempt_reply<State>> = true;

/**
 * @brief The plain client's retrying view: its command surface, each eligible command retried
 *        (`Redis::retrying()`, `qb::redis::command_retry`).
 * @details The transaction commands are left out: MULTI through a view would leave the client unaware of the
 *          transaction it then runs. A command the view retries is serialized once, when it is submitted, and
 *          every attempt sends the same arguments; an ineligible one passes through to the client unchanged.
 */
template <typename QB_IO_>
class RetryingClient<Redis<QB_IO_>>
    : public connection_commands<RetryingClient<Redis<QB_IO_>>>
    , public server_commands<RetryingClient<Redis<QB_IO_>>>
    , public key_commands<RetryingClient<Redis<QB_IO_>>>
    , public string_commands<RetryingClient<Redis<QB_IO_>>>
    , public list_commands<RetryingClient<Redis<QB_IO_>>>
    , public hash_commands<RetryingClient<Redis<QB_IO_>>>
    , public set_commands<RetryingClient<Redis<QB_IO_>>>
    , public sorted_set_commands<RetryingClient<Redis<QB_IO_>>>
    , public hyperloglog_commands<RetryingClient<Redis<QB_IO_>>>
    , public geo_commands<RetryingClient<Redis<QB_IO_>>>
    , public scripting_commands<RetryingClient<Redis<QB_IO_>>>
    , public publish_commands<RetryingClient<Redis<QB_IO_>>>
    , public stream_commands<RetryingClient<Redis<QB_IO_>>>
    , public bitmap_commands<RetryingClient<Redis<QB_IO_>>>
    , public cluster_commands<RetryingClient<Redis<QB_IO_>>>
    , public acl_commands<RetryingClient<Redis<QB_IO_>>>
    , public module_commands<RetryingClient<Redis<QB_IO_>>>
    , public function_commands<RetryingClient<Redis<QB_IO_>>> {
    using Client = Redis<QB_IO_>;

    Client                  *_client;
    std::shared_ptr<bool>    _alive; ///< the client's liveness token: a pending retry never touches a client gone
    qb::redis::command_retry _retry;

    template <typename>
    friend class client_life;
    [[nodiscard]] std::shared_ptr<bool> const &
    life_() const noexcept {
        return _alive;
    }

    friend class connection_commands<RetryingClient>;
    /// `reset()` through the view closes the client's open transaction, as the client's own `reset()` records.
    template <typename Func, typename Submit>
    void
    close_transaction_(Func &&func, Submit const &submit) {
        if (*_alive) [[likely]]
            _client->close_transaction_(std::forward<Func>(func), submit);
        else // as every entry point of the view: never a client gone
            submit(std::forward<Func>(func));
    }

    /// One command being retried: the arguments it was serialized with, the attempts made, its callback -- owned as a
    /// command of the client owns it (`Func` as the call deduced it).
    template <typename Ret, typename Func>
    struct attempt_state final
        : std::enable_shared_from_this<attempt_state<Ret, Func>>
        , shared_callable {
        static_assert(qb::detail::owns_callable<Func, Reply<Ret> &&>::value);
        Client                            *client;
        std::shared_ptr<bool>              alive;
        qb::redis::command_retry           retry;
        std::string                        name;
        std::vector<std::string>           parts;
        qb::detail::owned_callable_t<Func> callback;
        std::optional<Reply<Ret>>          last; ///< the failure a retry waits behind: the outcome if it is not issued again
        int                                attempts = 0;
        bool                               held     = false; ///< counted in the client's view-held commands
        bool                               told     = false; ///< the callback had its outcome

        attempt_state(Client *c, std::shared_ptr<bool> a, qb::redis::command_retry r, std::string n, std::vector<std::string> p, Func &&f)
            : client(c)
            , alive(std::move(a))
            , retry(std::move(r))
            , name(std::move(n))
            , parts(std::move(p))
            , callback(qb::detail::to_own<Func>(f)) {}

        attempt_state(attempt_state const &)            = delete;
        attempt_state &operator=(attempt_state const &) = delete;

        /// A retry dropped unissued (the loop cleared with its timer pending) leaves await() nothing to wait for.
        ~attempt_state() {
            release();
        }

        void
        hold() noexcept {
            if (!std::exchange(held, true))
                client->view_hold_();
        }

        void
        release() noexcept {
            if (std::exchange(held, false) && *alive)
                client->view_release_();
        }

        void
        issue() {
            ++attempts;
            auto self = this->shared_from_this();
            client->template command<Ret>(attempt_reply<attempt_state>{std::move(self)}, name, parts);
        }

        /// Whether `reply`'s failure is worth another attempt: no answer while the client can still carry the
        /// command, or a transient server error. A terminal client (down, idle) never is.
        [[nodiscard]] bool
        retryable(Reply<Ret> const &reply) const {
            const auto state = client->state();
            if (state == qb::io::connection_state::down || state == qb::io::connection_state::idle)
                return false;
            if (reply.raw() == nullptr)
                return reply.error() == "disconnected" || reply.error() == "command timed out";
            return retry_detail::transient_server_error(reply.error());
        }

        /// The last outcome reaches the caller, once.
        void
        deliver(Reply<Ret> &&reply) {
            told = true;
            callback(std::move(reply));
        }

        void
        settle(Reply<Ret> &&reply) {
            if (!ends_quietly_v<qb::detail::owned_callable_t<Func>> || retry.backoff.on_retry)
                client->let_go_(this->shared_from_this());
            if (reply.ok() || !retry.backoff.allows_attempt(attempts) || !retryable(reply)) {
                deliver(std::move(reply));
                return;
            }
            static thread_local std::mt19937 rng{std::random_device{}()};
            const qb::duration               wait = retry.backoff.next_delay(attempts, &rng);
            if (retry.backoff.on_retry) { // a retry scheduled, before its wait
                try {
                    retry.backoff.on_retry(attempts, wait);
                } catch (...) {
                    QB_LOG_WARN("[qbm][redis] command_retry on_retry threw");
                }
                if (!*alive)
                    return; // it destroyed the client: the retry is dropped, never called
            }
            last = std::move(reply);
            hold(); // outside the client's queues until it is issued again: await() waits for it
            auto again = [self = this->shared_from_this()] {
                if (!*self->alive)
                    return; // the client is gone: the retry is dropped, never called
                self->release();
                // A multi() submitted during the backoff: issued now, the command would be queued inside that
                // transaction. Its last failure is the outcome.
                bool issued = false;
                if (!self->client->multi_submitted_()) {
                    try {
                        self->issue();
                        issued = true;
                    } catch (...) {
                        if (self->told || !*self->alive)
                            throw; // the callback's own
                    }
                }
                if (issued) {
                    if (*self->alive)
                        self->client->count_retry_(); // stats().retries counts what is issued again
                    return;
                }
                self->client->let_go_(self);
                self->deliver(std::move(*self->last));
            };
            try {
                if (wait > qb::duration::zero())
                    qb::io::async::callback(std::move(again), wait);
                else
                    qb::io::async::defer(std::move(again)); // never inside the failing callback
            } catch (...) {
                // No memory for the retry: this failure is the outcome (Huly QB-1284).
                release();
                deliver(std::move(*last));
            }
        }
    };

    /// Whether `name` may be retried, and its arguments then (serialized once); false passes it through.
    template <typename... Args>
    [[nodiscard]] bool
    eligible_(std::string_view const name, command_traits const traits, std::vector<std::string> &parts, Args const &...args) const {
        if (traits.blocking || _client->multi_submitted_())
            return false;
        if (!traits.read_only && !(traits.idempotent && _retry.idempotent_writes))
            return false;
        qb::allocator::pipe<char> frame;
        try {
            put_in_pipe(frame, name, args...);
        } catch (...) {
            return false; // the client refuses it the same way, and says why
        }
        if (!retry_detail::read_command_frame(std::string_view{frame.begin(), frame.size()}, parts))
            return false;
        return traits.read_only || retry_detail::idempotent_form(name, parts);
    }

public:
    RetryingClient(Client &client, std::shared_ptr<bool> alive, qb::redis::command_retry retry)
        : _client(&client)
        , _alive(std::move(alive))
        , _retry(std::move(retry)) {}

    using publish_commands<RetryingClient<Redis<QB_IO_>>>::publish;
    using server_commands<RetryingClient<Redis<QB_IO_>>>::command;

private:
    /// Retried when eligible, else passed to the client as it came (`verb`: the name, or the resolved verb).
    template <typename Ret, typename Func, typename Verb, typename... Args>
    RetryingClient &
    submit_(Func &&func, Verb const &verb, std::string_view const name, command_traits const traits, Args &&...args) {
        assert(*_alive && "a retrying view must not outlive its client");
        if (!*_alive) [[unlikely]] {
            TReply<Func, Ret>{std::forward<Func>(func)}.fail("the client is gone");
            return *this;
        }
        std::vector<std::string> parts;
        if (!eligible_(name, traits, parts, args...)) {
            _client->template command<Ret>(std::forward<Func>(func), verb, std::forward<Args>(args)...);
            return *this;
        }
        using State        = attempt_state<Ret, Func>;
        const auto attempt = std::make_shared<State>(_client, _alive, _retry, std::string{name}, std::move(parts), std::forward<Func>(func));
        if (*_alive) [[likely]] // else the callback's own end destroyed the client
            attempt->issue();
        return *this;
    }

public:
    /** @brief The policy this view retries with. */
    [[nodiscard]] qb::redis::command_retry const &
    policy() const noexcept {
        return _retry;
    }

    /**
     * @brief Send a raw command through the view (callback API): retried when eligible, else passed through.
     * @details @p func is called once, with the last outcome. Retried or not, the command owns it as the client's own
     *          `command()` does, or refuses it at compile time.
     */
    template <typename Ret, typename Func, typename... Args>
    requires std::invocable<Func, Reply<Ret> &&>
    RetryingClient &
    command(Func &&func, std::string const &name, Args &&...args) {
        return submit_<Ret>(std::forward<Func>(func), name, name, command_traits_of(name), std::forward<Args>(args)...);
    }

    /// The command groups' form: the verb resolved at compile time, its traits read at its row.
    template <typename Ret, typename Func, typename... Args>
    requires std::invocable<Func, Reply<Ret> &&>
    RetryingClient &
    command(Func &&func, known_verb const verb, Args &&...args) {
        return submit_<Ret>(std::forward<Func>(func), verb, verb.name(), verb.traits(), std::forward<Args>(args)...);
    }

    /**
     * @brief Send a raw command through the view and await its last outcome (co_await API).
     * @details The awaitable keeps a copy of the view, as those of the command groups do: it may be awaited once the view
     *          it was made on is gone. The client must still live.
     */
    template <typename Ret, typename... Args>
    auto
    command(std::string const &name, Args &&...args) {
        return make_coro_command<Ret>(
            [view = *this, name = name,
             args_tuple = std::make_tuple(detail::kept_argument(std::forward<Args>(args))...)](auto &&callback) mutable {
                std::apply([&view, &callback,
                            &name](auto &&...a) { view.template command<Ret>(std::move(callback), name, std::forward<decltype(a)>(a)...); },
                           std::move(args_tuple));
            });
    }

    template <typename T, typename Func>
    [[nodiscard]] auto
    make_coro_command(Func &&operation) {
        return make_redis_awaiter<T>(std::forward<Func>(operation));
    }
};

/**
 * @brief The plain client's redirect-following view: its command surface, each command's `MOVED` / `ASK`
 *        followed to the node that serves the slot (`Redis::following_redirects()`, `qb::redis::redirect_policy`).
 * @details The transaction commands are left out, as on the retrying view. A command is serialized once, when it
 *          is submitted, and every node it is sent to gets the same arguments; one submitted inside MULTI passes
 *          through to the client unchanged. An `ASK` is followed by `ASKING` then the command, back to back on the
 *          node's connection -- `ASKING` holds for one command -- and a `MOVED` by the command alone. The client
 *          that answered a redirection names the host of one with an empty host; a `?` host is not followed.
 */
template <typename QB_IO_>
class RedirectingClient<Redis<QB_IO_>>
    : public connection_commands<RedirectingClient<Redis<QB_IO_>>>
    , public server_commands<RedirectingClient<Redis<QB_IO_>>>
    , public key_commands<RedirectingClient<Redis<QB_IO_>>>
    , public string_commands<RedirectingClient<Redis<QB_IO_>>>
    , public list_commands<RedirectingClient<Redis<QB_IO_>>>
    , public hash_commands<RedirectingClient<Redis<QB_IO_>>>
    , public set_commands<RedirectingClient<Redis<QB_IO_>>>
    , public sorted_set_commands<RedirectingClient<Redis<QB_IO_>>>
    , public hyperloglog_commands<RedirectingClient<Redis<QB_IO_>>>
    , public geo_commands<RedirectingClient<Redis<QB_IO_>>>
    , public scripting_commands<RedirectingClient<Redis<QB_IO_>>>
    , public publish_commands<RedirectingClient<Redis<QB_IO_>>>
    , public stream_commands<RedirectingClient<Redis<QB_IO_>>>
    , public bitmap_commands<RedirectingClient<Redis<QB_IO_>>>
    , public cluster_commands<RedirectingClient<Redis<QB_IO_>>>
    , public acl_commands<RedirectingClient<Redis<QB_IO_>>>
    , public module_commands<RedirectingClient<Redis<QB_IO_>>>
    , public function_commands<RedirectingClient<Redis<QB_IO_>>> {
    using Client = Redis<QB_IO_>;

public:
    /// The client of the node at a host and a port, or nullptr when there is none.
    using resolver = std::function<Client *(std::string const &host, std::uint16_t port)>;

private:
    Client                    *_client;
    std::shared_ptr<bool>      _alive; ///< the client's liveness token
    resolver                   _resolve;
    qb::redis::redirect_policy _policy;

    template <typename>
    friend class client_life;
    [[nodiscard]] std::shared_ptr<bool> const &
    life_() const noexcept {
        return _alive;
    }

    friend class connection_commands<RedirectingClient>;
    /// `reset()` through the view closes the client's open transaction, as the client's own `reset()` records.
    template <typename Func, typename Submit>
    void
    close_transaction_(Func &&func, Submit const &submit) {
        if (*_alive) [[likely]]
            _client->close_transaction_(std::forward<Func>(func), submit);
        else // as every entry point of the view: never a client gone
            submit(std::forward<Func>(func));
    }

    /// One command being followed: the arguments it was serialized with, where it was last sent, its callback -- owned as
    /// a command of the client owns it (`Func` as the call deduced it).
    template <typename Ret, typename Func>
    struct hop_state final
        : std::enable_shared_from_this<hop_state<Ret, Func>>
        , shared_callable {
        static_assert(qb::detail::owns_callable<Func, Reply<Ret> &&>::value);
        Client                            *origin;
        std::shared_ptr<bool>              origin_alive;
        resolver                           resolve;
        qb::redis::redirect_policy         policy;
        std::string                        name;
        std::vector<std::string>           parts;
        qb::detail::owned_callable_t<Func> callback;
        Client                            *current;
        std::shared_ptr<bool>              current_alive;
        std::optional<Reply<Ret>>          last; ///< the redirection being followed: the outcome if it is not sent on
        int                                redirects = 0;
        bool                               held      = false; ///< counted in the origin's view-held commands
        bool                               told      = false; ///< the callback had its outcome

        hop_state(Client *c, std::shared_ptr<bool> a, resolver r, qb::redis::redirect_policy p, std::string n, std::vector<std::string> args,
                  Func &&f)
            : origin(c)
            , origin_alive(a)
            , resolve(std::move(r))
            , policy(std::move(p))
            , name(std::move(n))
            , parts(std::move(args))
            , callback(qb::detail::to_own<Func>(f))
            , current(c)
            , current_alive(std::move(a)) {}

        hop_state(hop_state const &)            = delete;
        hop_state &operator=(hop_state const &) = delete;

        /// A command dropped on another node (its client destroyed, a resolver of one's own) leaves the origin's
        /// await() nothing to wait for. On the origin's own queue there is no hold: the origin counts it there.
        ~hop_state() {
            if (std::exchange(held, false) && *origin_alive)
                origin->view_release_();
        }

        /// Counted in the origin's view-held commands while it sits on another client's queue (Huly QB-129).
        void
        hold_while_elsewhere() noexcept {
            const bool elsewhere = current != origin;
            if (std::exchange(held, elsewhere) != elsewhere)
                elsewhere ? origin->view_hold_() : origin->view_release_();
        }

        void
        issue(bool asking) {
            auto self = this->shared_from_this();
            if (asking) // one command: ASKING and the command leave back to back, on one connection
                current->template command<qb::redis::status>([](Reply<qb::redis::status> &&) {}, "ASKING");
            current->template command<Ret>([self](Reply<Ret> &&reply) { self->settle(std::move(reply)); }, name, parts);
        }

        /// The outcome reaches the caller, once: the origin's hold on the command ends with it.
        void
        deliver(Reply<Ret> &&reply) {
            told = true;
            if (std::exchange(held, false))
                origin->view_release_();
            origin->let_go_(this->shared_from_this());
            callback(std::move(reply));
        }

        /// The client a server's refusal names, nullptr when it names none: the refusal is then the caller's.
        [[nodiscard]] Client *
        next_node(Reply<Ret> const &reply, bool &asking) const {
            try {
                const auto to = parse_redirection(reply.error());
                if (!to || to->host == "?")
                    return nullptr;
                asking                 = to->kind == ReplyErrorType::ASK;
                const std::string host = to->host.empty() && *current_alive ? std::string{current->uri().host()} : to->host;
                return host.empty() || !resolve ? nullptr : resolve(host, to->port);
            } catch (std::exception const &ex) {
                QB_LOG_WARN("[qbm][redis] redirect resolver threw: " << ex.what());
            } catch (...) {
                QB_LOG_WARN("[qbm][redis] redirect resolver threw a non-std exception");
            }
            return nullptr;
        }

        void
        settle(Reply<Ret> &&reply) {
            if (!*origin_alive)
                return; // the client the command was sent through is gone: dropped, never called, as on that client
            // Only a server's answer redirects: a failure without one (no link, a timeout) is the caller's as it is.
            if (reply.ok() || reply.raw() == nullptr || redirects >= policy.max_redirects) {
                deliver(std::move(reply));
                return;
            }
            bool          asking = false;
            Client *const next   = next_node(reply, asking);
            if (!*origin_alive)
                return; // the resolver destroyed the client: dropped, never called
            if (next == nullptr) {
                deliver(std::move(reply));
                return;
            }
            current       = next;
            current_alive = next->connector_alive();
            last          = std::move(reply);
            hold_while_elsewhere(); // the origin's await() waits for a command on another node's queue
            try {
                // Never inside the reply callback that redirected: the next node may be the client dispatching it.
                qb::io::async::defer([self = this->shared_from_this(), asking] { self->follow(asking); });
            } catch (...) { // no memory to follow it: the redirection is the outcome (Huly QB-1284)
                deliver(std::move(*last));
                return;
            }
            ++redirects;
            origin->count_redirect_();
        }

        void
        follow(bool const asking) {
            if (!*origin_alive)
                return;
            if (!*current_alive) {
                deliver(Reply<Ret>{false, {}, nullptr, told_text("the redirection's node is gone")});
                return;
            }
            if (!current->multi_submitted_()) { // else, sent on, it would be queued inside that transaction
                try {
                    issue(asking);
                    return;
                } catch (...) {
                    if (told || !*origin_alive)
                        throw; // the callback's own
                }
            }
            deliver(std::move(*last));
        }
    };

    template <typename Ret, typename Func, typename Verb, typename... Args>
    RedirectingClient &
    submit_(Func &&func, Verb const &verb, std::string_view const name, Args &&...args) {
        assert(*_alive && "a redirect-following view must not outlive its client");
        if (!*_alive) [[unlikely]] {
            TReply<Func, Ret>{std::forward<Func>(func)}.fail("the client is gone");
            return *this;
        }
        std::vector<std::string> parts;
        bool                     serialized = !_client->multi_submitted_();
        if (serialized) {
            qb::allocator::pipe<char> frame;
            try {
                put_in_pipe(frame, name, args...);
                serialized = retry_detail::read_command_frame(std::string_view{frame.begin(), frame.size()}, parts);
            } catch (...) {
                serialized = false; // the client refuses it the same way, and says why
            }
        }
        if (!serialized) { // the client's own command, which keeps the callback itself
            _client->template command<Ret>(std::forward<Func>(func), verb, std::forward<Args>(args)...);
            return *this;
        }
        using State = hop_state<Ret, Func>;
        const auto hop =
            std::make_shared<State>(_client, _alive, _resolve, _policy, std::string{name}, std::move(parts), std::forward<Func>(func));
        if (*_alive) [[likely]] // else the callback's own end destroyed the client
            hop->issue(false);
        return *this;
    }

public:
    RedirectingClient(Client &client, std::shared_ptr<bool> alive, resolver resolve, qb::redis::redirect_policy policy)
        : _client(&client)
        , _alive(std::move(alive))
        , _resolve(std::move(resolve))
        , _policy(std::move(policy)) {}

    using publish_commands<RedirectingClient<Redis<QB_IO_>>>::publish;
    using server_commands<RedirectingClient<Redis<QB_IO_>>>::command;

    /** @brief The policy this view follows redirections with. */
    [[nodiscard]] qb::redis::redirect_policy const &
    policy() const noexcept {
        return _policy;
    }

    /**
     * @brief Send a raw command through the view (callback API), its redirections followed.
     * @details @p func is called once, with the last outcome. Followed or not, the command owns it as the client's own
     *          `command()` does, or refuses it at compile time.
     */
    template <typename Ret, typename Func, typename... Args>
    requires std::invocable<Func, Reply<Ret> &&>
    RedirectingClient &
    command(Func &&func, std::string const &name, Args &&...args) {
        return submit_<Ret>(std::forward<Func>(func), name, name, std::forward<Args>(args)...);
    }

    /// The command groups' form: the verb resolved at compile time.
    template <typename Ret, typename Func, typename... Args>
    requires std::invocable<Func, Reply<Ret> &&>
    RedirectingClient &
    command(Func &&func, known_verb const verb, Args &&...args) {
        return submit_<Ret>(std::forward<Func>(func), verb, verb.name(), std::forward<Args>(args)...);
    }

    /**
     * @brief Send a raw command through the view and await its last outcome (co_await API).
     * @details The awaitable keeps a copy of the view, as those of the command groups do: it may be awaited once the view
     *          it was made on is gone. The client, and the pool or the resolver's own clients, must still live.
     */
    template <typename Ret, typename... Args>
    auto
    command(std::string const &name, Args &&...args) {
        return make_coro_command<Ret>(
            [view = *this, name = name,
             args_tuple = std::make_tuple(detail::kept_argument(std::forward<Args>(args))...)](auto &&callback) mutable {
                std::apply([&view, &callback,
                            &name](auto &&...a) { view.template command<Ret>(std::move(callback), name, std::forward<decltype(a)>(a)...); },
                           std::move(args_tuple));
            });
    }

    template <typename T, typename Func>
    [[nodiscard]] auto
    make_coro_command(Func &&operation) {
        return make_redis_awaiter<T>(std::forward<Func>(operation));
    }
};

} // namespace detail

// ============================================================================
// Type aliases
// ============================================================================

/** @brief Alias for the main Redis client */
template <typename QB_IO_>
using database = detail::Redis<QB_IO_>;

/**
 * @struct tcp
 * @brief TCP transport type aliases for Redis client and consumers
 */
struct tcp {
    using client = detail::Redis<qb::io::transport::tcp>;
    /** @brief Callback pipelining helper; see detail::RedisPipeline */
    using pipeline = detail::RedisPipeline<qb::io::transport::tcp>;

    template <typename Derived>
    using consumer = detail::RedisConsumer<qb::io::transport::tcp, Derived>;

    using cb_consumer = detail::RedisCallbackConsumer<qb::io::transport::tcp>;
    using co_consumer = detail::RedisCoroConsumer<qb::io::transport::tcp>;

#ifdef QB_HAS_SSL
    struct ssl {
        using client   = detail::Redis<qb::io::transport::stcp>;
        using pipeline = detail::RedisPipeline<qb::io::transport::stcp>;

        template <typename Derived>
        using consumer = detail::RedisConsumer<qb::io::transport::stcp, Derived>;

        using cb_consumer = detail::RedisCallbackConsumer<qb::io::transport::stcp>;
        using co_consumer = detail::RedisCoroConsumer<qb::io::transport::stcp>;
    };
#endif
};

namespace detail {
/// The URI scheme a node client is named with: `rediss` for the TLS client, `tcp` otherwise (informative only).
template <typename Client>
inline constexpr char const *node_scheme = "tcp";
#ifdef QB_HAS_SSL
template <>
inline constexpr char const *node_scheme<Redis<qb::io::transport::stcp>> = "rediss";
#endif
} // namespace detail

/**
 * @class node_pool
 * @brief The clients of a cluster's nodes, by host and port, created on first use -- what a redirect-following
 *        view (`following_redirects(pool)`) sends a redirected command through (Huly QB-129).
 * @tparam Client The client class (`qb::redis::tcp::client`, `qb::redis::tcp::ssl::client`).
 * @details `get(host, port)` creates the node's client, hands it to the `configure` callback -- where the
 *          session a node needs is set: `with_auth`, `with_resp3`, `set_verify_peer`, `set_handshake`, ... -- and
 *          starts its connection; commands sent to it meanwhile are held until it is ready. A node whose client
 *          went down (a refused handshake, a lost link with no reconnection armed) is connected again the next
 *          time it is asked for. The pool owns its clients, on the thread that made them; the clients die with
 *          it, and a view that resolves through a pool gone resolves nothing. Its destructor disconnects each node,
 *          so what was in flight on one fails there, inside the destructor: a callback or a hook that runs then and
 *          asks the pool for a node is refused -- `get()` returns nullptr from the destructor's first step to its
 *          last --, where it made a node, or connected one again, in the table the destructor was walking.
 */
template <typename Client>
class node_pool {
    std::function<void(Client &)> _configure;
    qb::duration                  _connect_timeout;
    /// Cleared when the destructor begins. Declared before the nodes, so that it outlives them: what a node's client
    /// owns and destroys with it reads it still.
    std::shared_ptr<bool>                                   _alive = std::make_shared<bool>(true);
    qb::unordered_map<std::string, std::unique_ptr<Client>> _nodes;

    [[nodiscard]] static std::string
    key_(std::string const &host, std::uint16_t const port) {
        // An IPv6 host comes unbracketed in a redirection; the URI brackets it.
        return (host.find(':') == std::string::npos ? host : "[" + host + "]") + ":" + std::to_string(port);
    }

public:
    /**
     * @param configure Called once per node client, before its first connection: the session it needs
     * @param connect_timeout Each connection's bound
     */
    explicit node_pool(std::function<void(Client &)> configure = {}, qb::duration connect_timeout = std::chrono::seconds(3))
        : _configure(std::move(configure))
        , _connect_timeout(connect_timeout) {}

    node_pool(node_pool const &)            = delete;
    node_pool &operator=(node_pool const &) = delete;

    ~node_pool() {
        *_alive = false;
        // A command redirected to a node and still in flight fails, as on a lost link, instead of vanishing with its
        // client: the view's caller hears from it, and the origin's await() returns.
        for (auto &node : _nodes)
            if (node.second)
                node.second->disconnect();
    }

    /**
     * @brief The client of the node at @p host : @p port -- created, configured and connecting on first use,
     *        connected again when it went down; nullptr once the pool is being destroyed
     */
    [[nodiscard]] Client *
    get(std::string const &host, std::uint16_t const port) {
        if (!*_alive)
            return nullptr; // the pool is going: no node is made, none connected again, as its resolver answers
        const auto key = key_(host, port);
        auto       it  = _nodes.find(key);
        if (it == _nodes.end()) {
            auto client = std::make_unique<Client>(qb::io::uri{std::string{detail::node_scheme<Client>} + "://" + key});
            if (_configure)
                _configure(*client);
            it = _nodes.emplace(key, std::move(client)).first;
            it->second->connect([](bool) {}, _connect_timeout);
        } else if (const auto state = it->second->state();
                   state == qb::io::connection_state::down || state == qb::io::connection_state::idle) // idle: that connect threw
            it->second->connect([](bool) {}, _connect_timeout);
        return it->second.get();
    }

    /// The client of that node when the pool has one, without creating it.
    [[nodiscard]] Client *
    find(std::string const &host, std::uint16_t const port) const {
        const auto it = _nodes.find(key_(host, port));
        return it == _nodes.end() ? nullptr : it->second.get();
    }

    /// How many node clients the pool holds.
    [[nodiscard]] std::size_t
    size() const noexcept {
        return _nodes.size();
    }

    /// A resolver over this pool that resolves nothing once the pool is gone.
    [[nodiscard]] std::function<Client *(std::string const &, std::uint16_t)>
    resolver() {
        return [this, alive = _alive](std::string const &host, std::uint16_t const port) -> Client * {
            return *alive ? get(host, port) : nullptr;
        };
    }
};

inline constexpr auto no_check = [](auto &&) {
};

} // namespace qb::redis

#endif // QBM_REDIS_H
