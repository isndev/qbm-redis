/*
 * qb - C++ Actor Framework
 * Copyright (C) 2011-2026 isndev (cpp.actor). All rights reserved.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *         http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 *         limitations under the License.
 */

/**
 * @file integration/connection/reconnect-resilience.cpp
 * @brief Live auto-reconnect + command-timeout resilience for qb::redis::tcp::client,
 *        RESP2 and RESP3.
 *
 * Integration tier — needs a live redis (env `REDIS_URI`, default tcp://localhost:6379).
 * Tagged `slow` (its waits run into the seconds). The lifetime/UAF case
 * (`DestroyDuringInflightReconnectNoUAF`) was promoted to the system tier
 * (system/connection/reconnect-lifetime-uaf.cpp) since it only needs a loopback listener, not a
 * live daemon.
 *
 * Determinism vs the legacy test-reconnect.cpp:
 *   - `EXHAUSTS_ATTEMPTS` now asserts the observer fired EXACTLY twice (== 2), not >= 1.
 *   - The command the deadline ends is one the server never answers -- `CLIENT REPLY OFF` --, not one it answers late: a
 *     stall, however long, races the client's deadline whenever the test process itself is held up.
 *   - The in-flight disconnect case holds its reply instead of delaying it: a BLPOP on a key nobody
 *     pushes, seen blocked by the server before the disconnect (Huly QB-1272).
 */

#include <chrono>
#include <cstdint>
#include <gtest/gtest.h>
#include <memory>
#include <optional>
#include <string>
#include <vector>
#include <qb/io/async.h>
#include <qb/io/async/coroutine.h>
#include "../../shared/redis_integration_fixture.h"
#include <qbm/redis/redis.h>

using namespace qb::io;
using namespace std::chrono_literals;
using namespace qb::redis::test;

namespace {

// Pump the loop until `pred()` holds or `timeout` elapses; returns whether it held.
// At least twenty passes are made, however long one of them is held up: what has arrived by then is read.
template <typename Pred>
bool
run_until(Pred &&pred, std::chrono::milliseconds timeout = 30000ms) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    for (int passes = 0; !pred() && (passes < 20 || std::chrono::steady_clock::now() < deadline); ++passes)
        qb::io::async::run(EVRUN_NOWAIT);
    return pred();
}

/// CLIENT KILL from another connection: a loss the client did not ask for -- the peer's, which an armed
/// reconnection run recovers from -- unlike its own disconnect(), which is terminal (Huly QB-126a).
qb::io::async::task<bool>
kill_from_outside(long long id) {
    qb::redis::tcp::client executioner{qb::io::uri{redis_test_uri()}};
    if (!co_await executioner.connect())
        co_return false;
    auto killed = co_await executioner.client_kill("", id);
    co_return killed.ok() && killed.result() == 1;
}

/// The connection's protocol as the server reports it: HELLO with no version changes nothing.
long long
reported_proto(qb::redis::tcp::client &client) {
    auto r = qb::io::async::run_sync(client.command<qb::json>("HELLO"));
    if (!r.ok())
        return -1;
    const auto &j = r.result();
    if (j.is_object() && j.contains("proto"))
        return j["proto"].get<long long>();
    if (j.is_array())
        for (std::size_t i = 0; i + 1 < j.size(); i += 2)
            if (j[i].is_string() && j[i].get<std::string>() == "proto")
                return j[i + 1].get<long long>();
    return -1;
}

/// Whether a CLIENT LIST line shows its connection blocked in a BLPOP: flag `b`, `cmd=blpop`.
[[nodiscard]] bool
blocked_in_blpop(std::string const &line) {
    const auto value = [&line](std::string const &field) -> std::string {
        const auto at = line.find(" " + field + "=");
        if (at == std::string::npos)
            return {};
        const auto from = at + field.size() + 2;
        return line.substr(from, line.find_first_of(" \r\n", from) - from);
    };
    return value("flags").find('b') != std::string::npos && value("cmd") == "blpop";
}

class ReconnectProtocolModesTest : public ProtocolModesTestBase {};

} // namespace

INSTANTIATE_PROTOCOL_MODES(ReconnectProtocolModesTest);

// ============================================================================
// 1. A connection the server kills is recovered by the armed run, and the handshake -- RESP3 here --
//    is replayed on the new connection by itself: no poll, no hello(3) by hand (Huly QB-126a).
// ============================================================================
TEST_P(ReconnectProtocolModesTest, AUTO_RECONNECT_AFTER_THE_SERVER_KILLS_THE_CONNECTION) {
    qb::redis::tcp::client client{qb::io::uri{redis_test_uri()}};
    const long long        proto = GetParam() == ProtocolMode::RESP3 ? 3 : 2;
    client.with_resp3(proto == 3);
    int connected = 0;
    client.on_connected([&connected] { ++connected; });
    ASSERT_TRUE(qb::io::async::run_sync(client.connect()));
    ASSERT_EQ(connected, 1);
    EXPECT_EQ(reported_proto(client), proto);

    client.enable_auto_reconnect(
        qb::redis::RetryPolicy{}.with_initial_delay(50ms).with_max_delay(200ms).with_connect_timeout(2s).with_jitter(false));
    const auto id = qb::io::async::run_sync(client.client_id());
    ASSERT_TRUE(id.ok()) << id.error();
    ASSERT_TRUE(qb::io::async::run_sync(kill_from_outside(id.result())));

    ASSERT_TRUE(run_until([&] { return connected == 2; })) << "the armed run did not bring the connection back";
    EXPECT_TRUE(client.is_connected());
    EXPECT_EQ(reported_proto(client), proto) << "the handshake must replay the protocol on the new connection";
    auto ping = qb::io::async::run_sync(client.ping());
    EXPECT_TRUE(ping.ok()) << ping.error();
}

// ============================================================================
// 2. Auto-reconnect exhausts attempts on an unreachable host: the client is down, retries_exhausted.
//    Observer fires once per failed attempt except the last → exactly 2 for 3 attempts.
// ============================================================================
TEST_P(ReconnectProtocolModesTest, AUTO_RECONNECT_EXHAUSTS_ATTEMPTS) {
    qb::redis::tcp::client client{qb::io::uri{redis_test_uri()}};
    client.with_resp3(GetParam() == ProtocolMode::RESP3);
    ASSERT_TRUE(qb::io::async::run_sync(client.connect()));

    int                                retry_count = 0;
    std::optional<qb::io::down_reason> down;
    client.on_down([&down](qb::io::down_reason r) { down = r; });
    client.enable_auto_reconnect(qb::redis::RetryPolicy{}
                                     .with_max_attempts(3)
                                     .with_initial_delay(50ms)
                                     .with_max_delay(50ms)
                                     .with_connect_timeout(300ms)
                                     .with_jitter(false)
                                     .with_on_retry([&](int /*attempt*/, qb::duration /*wait*/) { ++retry_count; }));

    // Point the client at an unreachable host so every reconnect attempt fails fast, then lose the
    // connection the way a run recovers from.
    const auto id = qb::io::async::run_sync(client.client_id());
    ASSERT_TRUE(id.ok()) << id.error();
    client.set_uri(qb::io::uri{"tcp://127.0.0.1:1"}); // below every ephemeral range: nothing of the machine listens there
    ASSERT_TRUE(qb::io::async::run_sync(kill_from_outside(id.result())));

    ASSERT_TRUE(run_until([&] { return down.has_value(); })) << "the run never ended";
    EXPECT_EQ(*down, qb::io::down_reason::retries_exhausted);
    EXPECT_EQ(client.state(), qb::io::connection_state::down);
    EXPECT_FALSE(client.is_connected());
    EXPECT_FALSE(client.is_reconnecting());
    // on_retry fires once after each failed attempt except the last: 3 attempts → exactly 2.
    EXPECT_EQ(retry_count, 2);
}

// ============================================================================
// 3. No run without a policy, and none after an explicit disconnect() even with one (R1).
// ============================================================================
TEST_P(ReconnectProtocolModesTest, AUTO_RECONNECT_CAN_BE_DISABLED) {
    qb::redis::tcp::client client{qb::io::uri{redis_test_uri()}};
    ASSERT_TRUE(qb::io::async::run_sync(client.connect()));

    client.enable_auto_reconnect();
    client.disable_auto_reconnect();
    const auto id = qb::io::async::run_sync(client.client_id());
    ASSERT_TRUE(id.ok()) << id.error();
    ASSERT_TRUE(qb::io::async::run_sync(kill_from_outside(id.result())));

    ASSERT_TRUE(run_until([&] { return client.state() == qb::io::connection_state::down; }));
    EXPECT_EQ(client.down_reason(), qb::io::down_reason::peer);
    EXPECT_FALSE(client.is_reconnecting());
}

TEST_P(ReconnectProtocolModesTest, EXPLICIT_DISCONNECT_IS_TERMINAL_WITH_A_POLICY_ARMED) {
    qb::redis::tcp::client client{qb::io::uri{redis_test_uri()}};
    ASSERT_TRUE(qb::io::async::run_sync(client.connect()));
    client.enable_auto_reconnect(qb::redis::RetryPolicy{}.with_initial_delay(1ms).with_jitter(false));

    client.disconnect();
    EXPECT_EQ(client.state(), qb::io::connection_state::down);
    EXPECT_EQ(client.down_reason(), qb::io::down_reason::user);
    // Bounded, not a guarantee-by-sleep: no run may start the whole window.
    bool started = false;
    (void) run_until([&] { return (started = client.is_reconnecting() || client.is_connected()); }, 300ms);
    EXPECT_FALSE(started) << "an explicit disconnect() must start no run";
}

// ============================================================================
// 4. is_reconnecting() is false before any connect attempt.
// ============================================================================
TEST_P(ReconnectProtocolModesTest, IS_RECONNECTING_INITIALLY_FALSE) {
    qb::redis::tcp::client client{qb::io::uri{redis_test_uri()}};
    EXPECT_FALSE(client.is_reconnecting());
    EXPECT_FALSE(client.is_connected());
}

// ============================================================================
// 5. Commands in flight when the connection drops fail gracefully (_ok == false).
// ============================================================================
TEST_P(ReconnectProtocolModesTest, COMMANDS_FAIL_GRACEFULLY_ON_DISCONNECT) {
    qb::redis::tcp::client client{qb::io::uri{redis_test_uri()}};

    bool initially_connected = false;
    auto setup               = [&client, &initially_connected]() -> qb::io::async::task<void> {
        bool connected = co_await client.connect();
        if (connected && GetParam() == ProtocolMode::RESP3) {
            auto h    = co_await client.hello(3);
            connected = h.ok();
        }
        initially_connected = connected; // set LAST: the whole setup has finished when the test sees it
    };
    qb::io::async::coro_scheduler().spawn(setup());
    ASSERT_TRUE(run_until([&] { return initially_connected; }));

    bool callback_fired = false;
    bool reply_ok       = true;
    client.ping([&](auto &&reply) {
        callback_fired = true;
        reply_ok       = reply.ok();
    });

    client.disconnect();
    client.await(); // drain the queue

    EXPECT_TRUE(callback_fired);
    EXPECT_FALSE(reply_ok);
}

// ============================================================================
// 6. On the shared fixture client, a command submitted while the run is in progress is held, then answered
//    once the killed connection is back with its handshake. It is submitted from on_disconnected, where the
//    client reads `reconnecting` by contract: the run's first attempt is immediate, so a RESP2 client with
//    nothing to handshake is ready again a loop pass or two after the loss -- before run_sync() has seen the
//    kill's own reply. A poll for is_reconnecting() after the kill found that run already over (Huly QB-1090,
//    with QB-1103's prompt pump): the hooks and the counters say what happened, the state only where it is.
// ============================================================================
TEST_P(ReconnectProtocolModesTest, RECONNECT_THEN_PING) {
    struct observed {
        int                                     lost      = 0;
        int                                     connected = 0;
        std::optional<qb::io::connection_state> state_at_loss;
        std::uint64_t                           held_at_loss = 0;
        std::optional<bool>                     ping_ok;
        std::string                             ping;
    };
    // Shared with the hooks and the PING's callback, which may still run if an assertion below returns early.
    const auto seen = std::make_shared<observed>();
    redis.with_resp3(GetParam() == ProtocolMode::RESP3); // the next handshake applies it
    redis.enable_auto_reconnect(
        qb::redis::RetryPolicy{}.with_initial_delay(50ms).with_max_delay(200ms).with_connect_timeout(2s).with_jitter(false));
    redis.on_connected([seen] { ++seen->connected; });
    redis.on_disconnected([this, seen](qb::io::down_reason) {
        ++seen->lost;
        seen->state_at_loss = redis.state();
        seen->held_at_loss  = redis.stats().held;
        redis.ping([seen](qb::redis::Reply<std::string> &&reply) {
            seen->ping_ok = reply.ok();
            seen->ping    = reply.ok() ? reply.result() : reply.error();
        });
    });
    const auto id = qb::io::async::run_sync(redis.client_id());
    ASSERT_TRUE(id.ok()) << id.error();
    const auto before = redis.stats();
    ASSERT_TRUE(qb::io::async::run_sync(kill_from_outside(id.result())));
    ASSERT_TRUE(run_until([&] { return seen->ping_ok.has_value(); }))
        << "the PING submitted at the loss was never answered (losses seen: " << seen->lost << ")";

    EXPECT_EQ(seen->lost, 1) << "the client sees the kill, once";
    EXPECT_EQ(qb::io::connection_state_name(seen->state_at_loss.value_or(qb::io::connection_state::idle)), "reconnecting")
        << "a policy is armed: the loss starts a run";
    EXPECT_EQ(redis.stats().held, seen->held_at_loss + 1) << "submitted while the run is in progress: held";
    EXPECT_TRUE(*seen->ping_ok) << seen->ping;
    EXPECT_EQ(seen->ping, "PONG");
    EXPECT_EQ(seen->connected, 1) << "one reconnection";
    EXPECT_EQ(redis.stats().reconnects, before.reconnects + 1);
    EXPECT_TRUE(redis.is_connected());
}

// ============================================================================
// 7. Disconnect while a command is in flight: the pending command must fail
//    gracefully ("disconnected"), no crash, no desync. The reply is HELD, not
//    delayed: a BLPOP on a key nobody pushes has no answer before its server-side
//    timeout (30s), and a second connection sees the server hold it blocked before
//    the disconnect -- in flight by construction, on any host. A calibrated EVAL
//    stall raced a 50ms send-flush settle here, and a probe slowed by a loaded host
//    sized the stall under the settle: the reply came first (Huly QB-1272).
// ============================================================================
TEST_P(ReconnectProtocolModesTest, DISCONNECT_WITH_SLOW_COMMAND_IN_FLIGHT) {
    qb::redis::tcp::client client{qb::io::uri{redis_test_uri()}};

    bool ready = false;
    qb::io::async::coro_scheduler().spawn([&]() -> qb::io::async::task<void> {
        bool connected = co_await client.connect();
        if (connected && GetParam() == ProtocolMode::RESP3) {
            auto h    = co_await client.hello(3);
            connected = h.ok();
        }
        ready = connected; // set LAST: the whole setup has finished when the test sees it
    });
    ASSERT_TRUE(run_until([&] { return ready; }));
    const auto id = qb::io::async::run_sync(client.client_id());
    ASSERT_TRUE(id.ok()) << id.error();

    struct outcome {
        bool        done = false;
        bool        ok   = true;
        std::string error;
    };
    // Shared with the coroutine, which outlives this scope if an assertion below returns early: past
    // its first suspension it touches only `seen`. A BLPOP creates no key, so nothing is left behind.
    const auto        seen = std::make_shared<outcome>();
    const std::string key  = protocol_key("qbm_inflight_blpop");
    qb::io::async::coro_scheduler().spawn([&client, seen, key]() -> qb::io::async::task<void> {
        auto r      = co_await client.blpop(std::vector<std::string>{key}, 30);
        seen->ok    = r.ok();
        seen->error = r.ok() ? std::string{} : r.error();
        seen->done  = true;
    });
    // In flight, not queued: the server holds the BLPOP blocked on this connection. A 50ms settle
    // stood for that and could not prove it.
    qb::redis::tcp::client observer{qb::io::uri{redis_test_uri()}};
    ASSERT_TRUE(qb::io::async::run_sync(observer.connect()));
    bool        held = false;
    std::string last;
    const auto  until = std::chrono::steady_clock::now() + 20s; // the BLPOP is held 30 s
    while (!held && !seen->done && std::chrono::steady_clock::now() < until) {
        const auto line = qb::io::async::run_sync(observer.command<std::string>("CLIENT", "LIST", "ID", std::to_string(id.result())));
        last            = line.ok() ? line.result() : line.error();
        held            = line.ok() && blocked_in_blpop(line.result());
    }
    observer.disconnect();
    ASSERT_FALSE(seen->done) << "the BLPOP was answered before the disconnect (ok=" << seen->ok << "): " << seen->error;
    ASSERT_TRUE(held) << "the server never held the BLPOP blocked; last CLIENT LIST: " << last;

    client.disconnect();
    // The disconnect fails the pending command at once: no reply can come.
    ASSERT_TRUE(run_until([&] { return seen->done; }));
    EXPECT_FALSE(seen->ok) << "in-flight command should fail with 'disconnected', not stick";
    EXPECT_EQ(seen->error, "disconnected");
}

// ============================================================================
// 8. Command timeout: a non-blocking command with no reply within the deadline drops
//    the connection and fails the pending command with "timed out"; auto-reconnect then
//    restores the connection. The command is `CLIENT REPLY OFF`: a stock server obeys it and
//    says nothing, to it or to anything after it, so no reply can come before the deadline.
// ============================================================================
TEST_P(ReconnectProtocolModesTest, COMMAND_TIMEOUT_DROPS_CONNECTION) {
    qb::redis::tcp::client client{qb::io::uri{redis_test_uri()}};

    bool ready = false;
    qb::io::async::coro_scheduler().spawn([&]() -> qb::io::async::task<void> {
        bool connected = co_await client.connect();
        if (connected && GetParam() == ProtocolMode::RESP3) {
            auto h    = co_await client.hello(3);
            connected = h.ok();
        }
        ready = connected; // set LAST: the whole setup has finished when the test sees it
    });
    ASSERT_TRUE(run_until([&] { return ready; }));

    client.set_command_timeout(50ms);
    client.enable_auto_reconnect(
        qb::redis::RetryPolicy{}.with_initial_delay(50ms).with_max_delay(200ms).with_connect_timeout(2s).with_jitter(false));

    bool        done = false;
    bool        ok   = true;
    std::string err;
    qb::io::async::coro_scheduler().spawn([&]() -> qb::io::async::task<void> {
        // Not a blocking command: the client's deadline applies, the connection is dropped and the command times out.
        auto r = co_await client.command<std::string>("CLIENT", "REPLY", "OFF");
        ok     = r.ok();
        err    = r.error();
        done   = true;
    });
    ASSERT_TRUE(run_until([&] { return done; }));
    EXPECT_FALSE(ok) << "the server answers nothing to CLIENT REPLY OFF";
    EXPECT_NE(err.find("timed out"), std::string::npos) << "got: " << err;

    EXPECT_TRUE(run_until([&] { return client.is_connected(); })) << "client should auto-reconnect after a command timeout";
}

// ============================================================================
// 9. Command timeout exempts blocking commands: a short client deadline must NOT drop a
//    BLPOP whose server-side timeout governs.
// ============================================================================
TEST_P(ReconnectProtocolModesTest, COMMAND_TIMEOUT_EXEMPTS_BLOCKING) {
    qb::redis::tcp::client client{qb::io::uri{redis_test_uri()}};

    bool ready = false;
    qb::io::async::coro_scheduler().spawn([&]() -> qb::io::async::task<void> {
        bool connected = co_await client.connect();
        if (connected && GetParam() == ProtocolMode::RESP3) {
            auto h    = co_await client.hello(3);
            connected = h.ok();
        }
        ready = connected; // set LAST: the whole setup has finished when the test sees it
    });
    ASSERT_TRUE(run_until([&] { return ready; }));

    bool done = false, ok = false, has_value = true, still_connected = false;
    qb::io::async::coro_scheduler().spawn([&]() -> qb::io::async::task<void> {
        auto                  key  = std::string("qbm_to_blpop_") + (GetParam() == ProtocolMode::RESP3 ? "r3" : "r2");
        [[maybe_unused]] auto _del = co_await client.del(std::vector<std::string>{key});
        client.set_command_timeout(300ms); // shorter than the 1s BLPOP it exempts, and set for that command alone
        auto r          = co_await client.blpop(std::vector<std::string>{key}, 1);
        ok              = r.ok();
        has_value       = r.result().has_value();
        still_connected = client.is_connected();
        done            = true;
    });
    ASSERT_TRUE(run_until([&] { return done; }));

    EXPECT_TRUE(ok) << "blocking command must not be timed out by the client";
    EXPECT_FALSE(has_value); // BLPOP returned nil (server-side timeout)
    EXPECT_TRUE(still_connected);
}
