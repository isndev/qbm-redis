/*
 * qb - C++ Actor Framework
 * Copyright (C) 2011-2026 isndev (cpp.actor). All rights reserved.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use it except in compliance with the License.
 * See the License for the specific terms.
 */

/**
 * @file redis_integration_fixture.h
 * @brief Shared skip-not-fail base for qbm-redis integration (`REQUIRES live`) tests.
 *
 * Integration tests need a live `redis:6379`. This header centralizes the ONE contract
 * every integration fixture of this module shares -- a missing daemon skips, never fails:
 *
 *   - the endpoint is overridable via the `REDIS_URI` environment variable;
 *   - a case whose daemon no client of this process ever reached is `GTEST_SKIP`-ped, never thrown
 *     (a daemon reached before, or one that refuses FLUSHALL, fails it: QB_REDIS_CONNECT_OR_SKIP);
 *     a binary of which every case skipped exits with qb's no-case-ran code, which its entry's
 *     `SKIP_RETURN_CODE` reports **Skipped, not Failed**; the sentinel the skip prints decides nothing.
 *
 * Replaces the legacy `ProtocolModesTestBase` behaviour (hardcoded `tcp://localhost:6379`,
 * `throw std::runtime_error` after a 20 s retry).
 */

#ifndef QBM_REDIS_TESTS_SHARED_REDIS_INTEGRATION_FIXTURE_H
#define QBM_REDIS_TESTS_SHARED_REDIS_INTEGRATION_FIXTURE_H

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <gtest/gtest.h>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <qb/io/async.h>
#include <qb/io/async/coroutine.h>
#include <qbm/redis/redis.h>

#if defined(_WIN32)
#include <process.h>
#else
#include <unistd.h>
#endif

namespace qb::redis::test {

/// The phrase a fixture's skip prints when no client of this process ever reached the daemon, for the reader of the
/// output: no verdict reads it (`REQUIRES live` sets no skip expression; the exit code decides, cmake/qbTestMain.cmake in qb).
inline constexpr const char *kDaemonUnreachableSentinel = "QBM_INTEGRATION_SKIP_DAEMON_UNREACHABLE";

/// Redis' stable diagnostic for a command the server version does not implement.
/// Permission, transport and decoder errors must fail their test instead of being
/// relabelled as an old-server capability skip.
[[nodiscard]] inline bool
is_unknown_command_error(std::string_view error) {
    return error.find("unknown command") != std::string_view::npos;
}

/// Redis endpoint, overridable via `REDIS_URI` (local daemon / container / CI), default
/// `tcp://localhost:6379`.
[[nodiscard]] inline std::string
redis_test_uri() {
    if (const char *env = std::getenv("REDIS_URI"); env != nullptr && *env != '\0')
        return std::string(env);
    return "tcp://localhost:6379";
}

/**
 * @brief The URIs a client of this process reached (connected and flushed), process-wide. A fixture whose client
 * cannot reach one of them FAILS -- the daemon was there and went away, or it refuses this client -- and never prints
 * @ref kDaemonUnreachableSentinel, which says "this binary's daemon is unreachable": a skip there would hide the case's
 * failure, and a binary every case of which skipped reads Skipped (QB_REDIS_CONNECT_OR_SKIP).
 */
[[nodiscard]] inline std::set<std::string> &
redis_reached_uris() {
    static std::set<std::string> reached;
    return reached;
}

/**
 * @brief The URIs a whole budget of @ref redis_connect was spent on, with the words that budget ended on, process-wide:
 * every budget spent on a URI that ANSWERED -- a client connected and FLUSHALL kept failing (NOAUTH, a replica's
 * READONLY, -MISCONF, -LOADING, a server frozen past the budget), whether or not this process had reached it --, or on
 * a URI this process reached before (the daemon went away mid-binary). A later fixture of the process fails at once
 * with those words: one budget per binary, never one per case left (a binary with more than 14 cases left would
 * otherwise overrun the integration tier's 300 s and report a Timeout, its later cases silent). A daemon absent from
 * the start latches apart (the sentinel, @ref redis_connect).
 */
[[nodiscard]] inline std::map<std::string, std::string> &
redis_lost_uris() {
    static std::map<std::string, std::string> lost;
    return lost;
}

/// How a connection attempt of @ref redis_connect ended, in the client's own words.
struct redis_connect_outcome {
    bool        ok             = false; ///< connected and flushed
    bool        connected      = false; ///< a client connected (this one, or one the latch remembers) and FLUSHALL kept failing
    bool        reached_before = false; ///< a client of this process reached this URI before
    std::string why;                    ///< the client's down reason, or the server's last answer to FLUSHALL
};

/**
 * @brief Attempt to connect (and flushall) within a bounded window, saying how it ended.
 *
 * Tolerates a transiently-busy single-threaded server (a prior test's EVAL busy-loop can keep
 * the server frozen): each attempt uses a 1 s command deadline so it fails fast instead of
 * hanging, and retries until @p budget elapses. Never throws — the caller decides what an
 * outcome that is not `ok` means (@ref QB_REDIS_CONNECT_OR_SKIP: the sentinel only for a daemon this process never
 * reached; a client that connected and could not flush, or a URI reached before, is a failure).
 *
 * @note The budget is spent AT MOST ONCE per process for a daemon that is absent, and once for a daemon that went away.
 *       If a full budget elapses without a single successful connect, and no client of this process ever reached the
 *       URI, the daemon is taken to be absent and every later call returns at once — otherwise the cost is `test cases
 *       x budget`, which overruns CTest's integration-tier timeout instead of skipping. If a full budget fails against
 *       a URI that answered (a client connected, FLUSHALL refused) or that this process reached before, every later
 *       call returns at once with that budget's words (@ref redis_lost_uris): a failure each, never 20 s each. See the
 *       implementation comment.
 */
[[nodiscard]] inline redis_connect_outcome
redis_connect(qb::redis::tcp::client &redis, std::chrono::seconds budget = std::chrono::seconds(20)) {
    // A daemon that is simply ABSENT is absent for the whole process, and this helper runs once
    // per TEST CASE (gtest builds a fresh fixture for each). Re-spending the full budget every
    // time makes the no-daemon path cost cases x budget, which overruns ctest's 300 s
    // integration-tier timeout well before the binary can report its skips:
    //   connection-commands  16 cases x 20 s = 320 s  -> killed at 300.01 s
    //   pipeline             15 cases x 20 s = 300 s  -> killed at 300.01 s
    // Both were observed as ***Timeout rather than ***Skipped. So latch the verdict: once an
    // attempt has burned the whole budget WITHOUT EVER CONNECTING to a URI no client of this process reached, every
    // later fixture in this process returns at once, not ok, and the suite skips in seconds.
    //
    // The retry loop still does the job it was written for. It defends against a server that IS
    // there but is transiently frozen by a prior test's EVAL busy-loop — in that case connect()
    // succeeds and only the flushall fails, so `out.connected` is true and the absent latch stays off; once the budget
    // is spent that is a daemon that answers and refuses, a FAILURE with its answer (-BUSY, -MISCONF, -LOADING, NOAUTH),
    // never the sentinel -- and latched apart (redis_lost_uris), as a daemon this process reached before and that went
    // away: the first fixture spends the budget (it may be back, or thaw), every later one fails at once with its words.
    static std::atomic<bool> daemon_absent{false};
    redis_connect_outcome    out;
    const std::string        uri = redis_test_uri();
    out.reached_before           = redis_reached_uris().count(uri) != 0;
    if (daemon_absent.load(std::memory_order_relaxed)) {
        out.why = "the client's connect failed -- an earlier fixture of this process spent its whole budget with no connect";
        return out;
    }
    if (const auto lost = redis_lost_uris().find(uri); lost != redis_lost_uris().end()) {
        out.connected = true; // a client of this process connected to it: a failure, never the sentinel
        out.why       = lost->second + " -- not asked again: an earlier fixture of this process spent its whole budget on it";
        return out;
    }

    qb::io::async::init();
    const auto give_up = std::chrono::steady_clock::now() + budget;
    for (;;) {
        redis.set_command_timeout(std::chrono::seconds(1));
        const bool connected = qb::io::async::run_sync(redis.connect());
        out.connected        = out.connected || connected;
        bool flushed         = false;
        if (connected) {
            auto reply = qb::io::async::run_sync(redis.flushall());
            flushed    = reply.ok();
            if (!flushed)
                out.why = "the client connected, and FLUSHALL kept failing for " + std::to_string(budget.count()) + " s -- "
                          + std::string{reply.error()};
        } else if (!out.connected) {
            out.why = std::string{"the client's connect failed -- "} + std::string{qb::io::down_reason_name(redis.down_reason())};
        }
        redis.set_command_timeout(qb::duration::zero());
        if (flushed) {
            redis_reached_uris().insert(uri);
            out.ok = true;
            out.why.clear();
            return out;
        }
        if (std::chrono::steady_clock::now() >= give_up) {
            if (!out.connected && !out.reached_before)
                daemon_absent.store(true, std::memory_order_relaxed);
            else
                redis_lost_uris().emplace(uri, out.why);
            return out;
        }
        redis.disconnect();
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
    }
}

/// @ref redis_connect, its outcome read as "connected and flushed".
[[nodiscard]] inline bool
redis_try_connect(qb::redis::tcp::client &redis, std::chrono::seconds budget = std::chrono::seconds(20)) {
    return redis_connect(redis, budget).ok;
}

/// What a fixture's failure says: a daemon that answered and refused, or one a client of this process reached before.
[[nodiscard]] inline std::string
redis_refused(redis_connect_outcome const &outcome) {
    const char *before = outcome.reached_before ? ", which a client of this process reached before: " : ": ";
    return "redis at " + redis_test_uri() + before + outcome.why;
}

/// What a fixture prints after @ref kDaemonUnreachableSentinel: the URI and the client's own words.
[[nodiscard]] inline std::string
redis_unreachable(redis_connect_outcome const &outcome) {
    return " (redis at " + redis_test_uri() + ": " + outcome.why + ")";
}

} // namespace qb::redis::test

/**
 * In a fixture's `SetUp` (GTEST_SKIP and FAIL return from the function they are written in): connect @p client
 * (@ref qb::redis::test::redis_connect), and when it did not, the sentinel -- the binary's daemon is unreachable: the
 * case skips, and a binary every case of which skipped reads Skipped -- only for a daemon no client of this process
 * ever reached, this client included; a daemon that answered and refused FLUSHALL, or one reached before in this
 * process (gone mid-binary), is a FAILURE with the client's own words, which a skip would hide.
 */
#define QB_REDIS_CONNECT_OR_SKIP(client)                                                     \
    do {                                                                                     \
        const auto qb_redis_outcome_ = ::qb::redis::test::redis_connect(client);             \
        if (qb_redis_outcome_.ok)                                                            \
            break;                                                                           \
        if (qb_redis_outcome_.connected || qb_redis_outcome_.reached_before)                 \
            FAIL() << ::qb::redis::test::redis_refused(qb_redis_outcome_);                   \
        const auto qb_redis_said_ = ::qb::redis::test::redis_unreachable(qb_redis_outcome_); \
        GTEST_SKIP() << ::qb::redis::test::kDaemonUnreachableSentinel << qb_redis_said_;     \
    } while (0)

namespace qb::redis::test {

/**
 * @brief Base fixture for non-parameterized redis integration tests.
 *
 * Derive and use `redis` in the test body. `SetUp()` connects-or-skips (QB_REDIS_CONNECT_OR_SKIP: the sentinel only
 * for a daemon this process never reached, a failure with the client's own words otherwise). Parameterized
 * protocol-mode suites keep their own `TestWithParam` base but MUST write QB_REDIS_CONNECT_OR_SKIP in their own
 * `SetUp` (the skip and the failure must execute in `SetUp`'s scope, not a helper's). A derived `SetUp` that calls this
 * one returns after it on `IsSkipped() || HasFatalFailure()`: FAIL() returned from the base's `SetUp` alone, and the
 * derived one would go on with a client that is not connected, a second failure after the one that says why.
 */
class RedisIntegrationTest : public ::testing::Test {
protected:
    qb::redis::tcp::client redis{redis_test_uri()};

    void
    SetUp() override {
        QB_REDIS_CONNECT_OR_SKIP(redis);
    }

    void
    TearDown() override {
        // Best-effort cleanup; ignore the result so teardown never reds an otherwise-green test.
        //
        // Nothing after a SetUp that skipped or FAILED, nor after a fatal failure of the body -- `IsSkipped() ||
        // HasFatalFailure()`, the condition a derived SetUp returns on: the next SetUp flushes first. Nor on a client that
        // is not connected -- a test whose client lost its link: an idle or down client fails FLUSHALL on the next loop
        // pass (redis.h's submit_unready_), and one whose connection or reconnection run is in progress HOLDS it, under the
        // unbounded command timeout redis_connect() left (zero: no deadline) -- a run that does not end never answers.
        if (IsSkipped() || HasFatalFailure() || !redis.is_connected())
            return;
        (void) qb::io::async::run_sync(redis.flushall());
    }
};

namespace detail {
[[nodiscard]] inline int
process_id_for_keys() noexcept {
#if defined(_WIN32)
    return static_cast<int>(_getpid());
#else
    return static_cast<int>(getpid());
#endif
}
} // namespace detail

/// RESP wire protocol the parameterized suites exercise.
enum class ProtocolMode { RESP2, RESP3 };

/**
 * @brief Base fixture for RESP2/RESP3 parameterized integration suites.
 *
 * Same API as the legacy `protocol_test_common.h` `ProtocolModesTestBase`, but built on the
 * shared skip-not-throw + env-overridable contract: SetUp connects, skips or fails as RedisIntegrationTest's does
 * (QB_REDIS_CONNECT_OR_SKIP; it never throws): a daemon down from the start reports Skipped, not Failed. Derive, add
 * `INSTANTIATE_PROTOCOL_MODES(SuiteName)`, and use `protocol_key()` for per-mode/per-pid keys.
 */
class ProtocolModesTestBase : public ::testing::TestWithParam<ProtocolMode> {
protected:
    qb::redis::tcp::client redis{redis_test_uri()};

    void
    SetUp() override {
        QB_REDIS_CONNECT_OR_SKIP(redis);
    }

    void
    TearDown() override {
        // Same guard as RedisIntegrationTest::TearDown -- nothing after a SetUp that skipped or failed or a body's fatal
        // failure, nor on a client that is not connected (idle or down it fails FLUSHALL, in a run it holds it).
        if (IsSkipped() || HasFatalFailure() || !redis.is_connected())
            return;
        (void) qb::io::async::run_sync(redis.flushall());
    }

    /// Per-mode, per-pid key (e.g. "base:resp3:pid12345"). NOTE: this does NOT by itself make
    /// concurrent runs safe — SetUp/TearDown issue a *global* FLUSHALL that would wipe a sibling
    /// process's keys regardless of how unique they are. The real isolation is the
    /// `RESOURCE_LOCK qb_redis_integration` set on every integration target in tests/CMakeLists.txt,
    /// which serializes these binaries under CTest so only one touches the shared daemon at a time.
    /// The per-pid suffix is belt-and-suspenders (keeps keys distinct in logs / if a stray run
    /// overlaps); it is NOT a substitute for the lock. Running two integration binaries as bare
    /// parallel processes (outside CTest's resource scheduler) IS unsafe — their FLUSHALLs collide.
    std::string
    protocol_key(const char *base) const {
        return std::string(base) + (GetParam() == ProtocolMode::RESP3 ? ":resp3" : ":resp2") + ":pid"
               + std::to_string(detail::process_id_for_keys());
    }
};

} // namespace qb::redis::test

// ── Legacy public-API surface ───────────────────────────────────────────────
// The pre-restructure protocol_test_common.h exposed these names at global scope.
// Re-export them so integration files migrated from that header compile unchanged
// (e.g. `class Foo : public ProtocolModesTestBase`, `GetParam() == ProtocolMode::RESP3`).
using ::qb::redis::test::ProtocolMode;
using ::qb::redis::test::ProtocolModesTestBase;
using ::qb::redis::test::RedisIntegrationTest;

/// Back-compat for the legacy `protocol_test_common.h` brace-init form
/// `qb::redis::tcp::client{REDIS_URI_PROTOCOL}`. Env-aware (honors `REDIS_URI`).
#define REDIS_URI_PROTOCOL {::qb::redis::test::redis_test_uri()}

/** Suppress nodiscard for cleanup/setup calls where the result is intentionally ignored. */
#define CO_IGNORE(expr) (void) (expr)

/**
 * @brief Pump the event loop until `completed` or a watchdog deadline expires.
 *
 * Replaces the unsafe `while (!completed) run(EVRUN_NOWAIT)` busy-spin (no diagnostic on hang).
 * The watchdog is a `scoped_callback`: destroying it at function exit stops the timer. Do NOT
 * use `async::callback` — it self-deletes only after fire, so a lambda capturing `&timed_out`
 * could run after `timed_out` left scope on an early finish → UB near the deadline.
 */
inline void
run_coro_test_until(const bool &completed, qb::duration timeout = std::chrono::seconds(30)) {
    bool timed_out = false;
    auto watchdog  = qb::io::async::scoped_callback([&timed_out]() noexcept { timed_out = true; }, timeout);
    (void) watchdog;
    while (!completed && !timed_out) {
        qb::io::async::run(EVRUN_NOWAIT);
    }
    if (!completed) {
        ADD_FAILURE() << "Redis coroutine test exceeded " << qb::detail::to_ev_seconds(timeout) << "s watchdog — likely a hung await.";
    }
}

#define PROTOCOL_ENSURE_RESP3()                                 \
    if (GetParam() == ::qb::redis::test::ProtocolMode::RESP3) { \
        auto _h = co_await redis.hello(3);                      \
        EXPECT_TRUE(_h.ok()) << _h.error();                     \
        if (!_h.ok()) {                                         \
            done = true;                                        \
            co_return;                                          \
        }                                                       \
    }

#define PROTOCOL_ENSURE_RESP3_VAR(done_var)                     \
    if (GetParam() == ::qb::redis::test::ProtocolMode::RESP3) { \
        auto _h = co_await redis.hello(3);                      \
        EXPECT_TRUE(_h.ok()) << _h.error();                     \
        if (!_h.ok()) {                                         \
            done_var = true;                                    \
            co_return;                                          \
        }                                                       \
    }

#define PROTOCOL_ENSURE_RESP3_CONSUMER(consumer_var, done_var)  \
    if (GetParam() == ::qb::redis::test::ProtocolMode::RESP3) { \
        auto _h = co_await consumer_var.hello(3);               \
        EXPECT_TRUE(_h.ok()) << _h.error();                     \
        if (!_h.ok()) {                                         \
            done_var = true;                                    \
            co_return;                                          \
        }                                                       \
    }

#define PROTOCOL_ENSURE_RESP3_CLIENT(client_var, done_var)      \
    if (GetParam() == ::qb::redis::test::ProtocolMode::RESP3) { \
        auto _h = co_await client_var.hello(3);                 \
        EXPECT_TRUE(_h.ok()) << _h.error();                     \
        if (!_h.ok()) {                                         \
            done_var = true;                                    \
            co_return;                                          \
        }                                                       \
    }

#define INSTANTIATE_PROTOCOL_MODES(SuiteName)                                                                                   \
    INSTANTIATE_TEST_SUITE_P(Resp2AndResp3, SuiteName,                                                                          \
                             ::testing::Values(::qb::redis::test::ProtocolMode::RESP2, ::qb::redis::test::ProtocolMode::RESP3), \
                             [](const ::testing::TestParamInfo<::qb::redis::test::ProtocolMode> &info) {                        \
                                 return info.param == ::qb::redis::test::ProtocolMode::RESP3 ? "RESP3" : "RESP2";               \
                             })

#endif // QBM_REDIS_TESTS_SHARED_REDIS_INTEGRATION_FIXTURE_H
