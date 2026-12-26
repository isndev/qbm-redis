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

//
// System tier: in-process plumbing over a loopback socket. NO external redis
// daemon, NO RESOURCE_LOCK. This is the AddressSanitizer regression for the
// client-lifetime-vs-in-flight-reconnect use-after-free.
//
// What is exercised
// -----------------
// Destroying the client while an auto-reconnect connect is in flight must not
// use-after-free the connector. The reconnect task is spawned (detached), so it
// outlives the client; its connect_awaiter completion lambda touches the client
// (`_client.setup_connection(_client._uri, ...)`) and must check the client's
// liveness (connector_alive()), not just the awaiter's own validity flag (which
// stays true on the still-alive reconnect coroutine frame). See redis.h
// connect_awaiter::await_suspend.
//
// Why a loopback listener (no live redis)
// ---------------------------------------
// The UAF is only reachable when the connect SUCCEEDS (raw_io is open) while the
// client is dead — a failed/timed-out connect never touches _client. A redis
// client with no handshake configured is ready as soon as its transport is (no
// server reply is needed for connect() to return true), so we point BOTH the
// initial connect AND the reconnect at a local listening socket that is bound +
// listen()'d; the test accepts only the first connection, to drop it. The kernel
// completes the 3-way handshake from its backlog, so each connect succeeds and the
// completion reaches the client — with NO redis daemon involved.
//
// We destroy the client after the reconnect starts but before the connect
// completes, then pump so the lambda fires against the freed client. With the
// fix it detects the dead client and exits cleanly; before the fix
// AddressSanitizer reports heap-use-after-free in setup_connection.
//
// NOTE: on a non-ASan build this test has no value-level assertion to make about
// the UAF itself (the bug is a memory error, not an observable return value), so
// it intentionally ends in SUCCEED(): it documents that the sequence completes
// without crashing. Its teeth are in the ASan CI run.
//

#include <gtest/gtest.h>
#include <string>
#include <qb/io/async.h>
#include <qb/io/async/coroutine.h>
// Cross-platform socket layer: platform socket headers + the socket_type alias,
// inet::invalid_socket and the QB_CLOSESOCKET() shim. Winsock is initialised by
// qb-io's global ws2_32 guard (linked via the qb-io / qb-redis sockets used here).
#include <qb/io/system/sys__socket.h>
#include <qbm/redis/redis.h>

using namespace qb::io;
using namespace std::chrono_literals;

namespace {

// Pump the loop until `pred()` is true or `timeout` elapses; returns pred's
// final value. Deterministic (no fixed sleep): bounded by a wall-clock deadline
// only as a hang watchdog, not as a timing assumption.
// At least twenty passes are made, however long one of them is held up: what has arrived by then is read.
template <typename Pred>
bool
run_until(Pred &&pred, std::chrono::milliseconds timeout = 30000ms) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    for (int passes = 0; !pred() && (passes < 20 || std::chrono::steady_clock::now() < deadline); ++passes)
        qb::io::async::run(EVRUN_NOWAIT);
    return pred();
}

// Open a loopback TCP listener on an ephemeral port (accepted from only to drop a connection).
// Returns the fd (caller closes) and writes the chosen port to `port`.
socket_type
open_loopback_listener(int &port) {
    const socket_type lfd = ::socket(AF_INET, SOCK_STREAM, 0);
    EXPECT_NE(lfd, qb::io::inet::invalid_socket);
    sockaddr_in addr{};
    addr.sin_family      = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port        = 0; // ephemeral
    EXPECT_EQ(::bind(lfd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)), 0);
    EXPECT_EQ(::listen(lfd, 16), 0);
    socklen_t alen = sizeof(addr);
    EXPECT_EQ(::getsockname(lfd, reinterpret_cast<sockaddr *>(&addr), &alen), 0);
    port = ntohs(addr.sin_port);
    return lfd;
}

} // namespace

// ASan regression: destroy the client mid-reconnect; the in-flight connect's
// completion lambda must not touch the freed connector.
TEST(ReconnectLifetime, DestroyDuringInflightReconnectNoUAF) {
    qb::io::async::init();

    int               port = 0;
    const socket_type lfd  = open_loopback_listener(port);
    ASSERT_NE(lfd, qb::io::inet::invalid_socket);

    const auto uri = qb::io::uri{"tcp://127.0.0.1:" + std::to_string(port)};

    // Initial connect goes to the loopback listener: the TCP handshake completes
    // from the backlog, so connect() succeeds with NO redis daemon.
    auto client = std::make_unique<qb::redis::tcp::client>(uri);
    ASSERT_TRUE(qb::io::async::run_sync(client->connect())) << "loopback listener should complete the TCP handshake";

    // Enable auto-reconnect (same loopback target) and drop the connection from the server side so a
    // reconnect is spawned: an explicit disconnect() is terminal and starts no run (Huly QB-126a). A 2s
    // connect timeout leaves a comfortable window in which the connect is in flight.
    client->enable_auto_reconnect(
        qb::redis::RetryPolicy{}.with_max_attempts(3).with_initial_delay(50ms).with_connect_timeout(2s).with_jitter(false));
    const socket_type sfd = ::accept(lfd, nullptr, nullptr); // the server end of the first connection
    ASSERT_NE(sfd, qb::io::inet::invalid_socket);
    QB_CLOSESOCKET(sfd); // the peer drops

    // Reconnect started: the connect to the listener is registered and in flight
    // (its completion lambda runs on a later loop iteration, not this one).
    ASSERT_TRUE(run_until([&] { return client->is_reconnecting(); }, 2000ms)) << "auto-reconnect did not start";

    // Destroy the client while the (about-to-succeed) connect is in flight.
    client.reset();

    // Pump so the connect completes and the lambda fires against the freed
    // client. With the fix the lambda's connector_alive() check short-circuits;
    // before the fix ASan reports heap-use-after-free in setup_connection.
    for (int i = 0; i < 500; ++i)
        qb::io::async::run(EVRUN_NOWAIT);

    QB_CLOSESOCKET(lfd);
    SUCCEED() << "no crash / no ASan use-after-free during mid-reconnect destruction";
}

// ASan regression for the SIBLING path: the callback-based connect() overload
// (connect(func, uri, timeout)) whose completion lambda ALSO captures the client
// by raw `this` and runs on a later loop iteration. qb::io::async::tcp::connect
// self-holds that lambda in a shared_ptr<connector> to its deadline, so a client
// destroyed mid-connect would have setup_connection() run on freed memory. The
// coroutine connect_awaiter was guarded (test above); this overload was the gap.
TEST(ConnectLifetime, DestroyDuringInflightCallbackConnectNoUAF) {
    qb::io::async::init();

    int               port = 0;
    const socket_type lfd  = open_loopback_listener(port);
    ASSERT_NE(lfd, qb::io::inet::invalid_socket);

    const auto uri = qb::io::uri{"tcp://127.0.0.1:" + std::to_string(port)};

    auto client = std::make_unique<qb::redis::tcp::client>(uri);

    // Callback connect: registers an async connect whose completion lambda captures the client by
    // raw `this` and fires on a LATER loop iteration. Deliberately do NOT pump the loop here, so the
    // connect is still in flight when we destroy the client below.
    bool cb_ran = false;
    client->connect([&cb_ran](bool) { cb_ran = true; }, uri, 2s);

    // Destroy the client while the (about-to-succeed) connect is in flight.
    client.reset();

    // Pump so the connect completes and the completion lambda fires against the freed client. With
    // the fix its connector_alive() check short-circuits (and never calls the user callback); before
    // the fix ASan reports heap-use-after-free in setup_connection.
    for (int i = 0; i < 500; ++i)
        qb::io::async::run(EVRUN_NOWAIT);

    QB_CLOSESOCKET(lfd);
    EXPECT_FALSE(cb_ran) << "completion for a destroyed client must be suppressed, not run on freed memory";
    SUCCEED() << "no crash / no ASan use-after-free during mid-connect destruction (callback path)";
}

// No in-file main(): links the framework's shared gtest-main.

// ASan regression (Huly QB-202): the command-deadline watcher is a lazy coroutine -- arm_deadline()
// spawns it on every command call, and it first runs at the scheduler's next drain. Destroyed right
// after a command, before the loop runs, the client used to be read by that first run
// (_reply_progress, _command_timeout) out of freed memory.
TEST(DeadlineLifetime, DestroyRightAfterACommandArmedTheDeadlineNoUAF) {
    qb::io::async::init();

    int               port = 0;
    const socket_type lfd  = open_loopback_listener(port);
    ASSERT_NE(lfd, qb::io::inet::invalid_socket);

    auto client = std::make_unique<qb::redis::tcp::client>(qb::io::uri{"tcp://127.0.0.1:" + std::to_string(port)});
    ASSERT_TRUE(qb::io::async::run_sync(client->connect())) << "loopback listener should complete the TCP handshake";
    client->set_command_timeout(std::chrono::seconds(5));

    // The listener never answers: the command stays in flight and arm_deadline() spawns the watcher.
    client->command<std::string>([](qb::redis::Reply<std::string> &&) {}, "PING");
    client.reset(); // before any loop pass: the watcher has not run yet

    for (int i = 0; i < 50; ++i)
        qb::io::async::run(EVRUN_NOWAIT);

    QB_CLOSESOCKET(lfd);
    SUCCEED(); // the teeth are in the ASan run
}
