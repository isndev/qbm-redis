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
 * @file client-assertions.cpp
 * @brief The two misuses of a client that a build with assertions stops on, and what to write instead (Huly QB-1363).
 *
 * System tier: a loopback peer served by the thread's own loop, NO external redis daemon.
 *
 * `await()` from a coroutine, with a command held until the client is ready: the connection is a coroutine too, and waits for
 * the one that runs, so the command never leaves and the wait has no end. The remedy is `co_await` of the command. What a
 * ready client has sent is answered under a coroutine as anywhere: that wait ends, and is allowed.
 *
 * A client destroyed directly from a callback that its own read runs: the read goes on with it. The forms allowed there are a
 * callback that owns the last reference, which ends once the read is over, and `disconnect()`, the client destroyed once the
 * callback has returned. A callback may call `exit()`: it never returns to its read, and a client with static storage is
 * destroyed then, after the thread's loop.
 *
 * Outside a read of the client these may destroy it, and each has its case: the callback of a command that ends without a
 * reply, `on_disconnected`, `on_down`, `on_connected`, `on_retry` of a run and of a command retried, the callback of a
 * `connect(callback)`.
 */

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <gtest/gtest.h>
#include <memory>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>
#include <qb/io/async.h>
#include <qb/io/async/coroutine.h>
#include <qb/io/reconnect.h>
#include <qb/io/tcp/listener.h>
#include <qb/io/tcp/socket.h>
#include <qbm/redis/redis.h>

namespace client_assertions_test {
using namespace std::chrono_literals;

using Client       = qb::redis::tcp::client;
using Consumer     = qb::redis::tcp::cb_consumer;
using CoroConsumer = qb::redis::tcp::co_consumer;

/// Answers +PONG to every command, from a timer of the loop: a wait that turns the loop is answered, under a coroutine too,
/// for a timer is none.
class Peer {
    qb::io::tcp::listener            _listener;
    std::vector<qb::io::tcp::socket> _links;
    std::shared_ptr<bool>            _alive   = std::make_shared<bool>(true);
    bool                             _accepts = true;

    void
    turn() {
        qb::io::tcp::socket next;
        if (_accepts && _listener.accept(next) == qb::io::SocketStatus::Done) {
            next.set_nonblocking(true);
            _links.push_back(std::move(next));
        }
        for (auto &link : _links) {
            char bytes[4096];
            for (int n; (n = link.read(bytes, sizeof(bytes))) > 0;)
                for (int i = 0; i < n; ++i)
                    if (bytes[i] == '*') // no argument of this suite holds one
                        (void) link.write("+PONG\r\n", 7);
        }
        qb::io::async::callback(
            [this, alive = std::weak_ptr{_alive}] {
                if (alive.lock())
                    turn();
            },
            1ms);
    }

public:
    Peer() {
        EXPECT_EQ(_listener.listen_v4(0, "127.0.0.1"), qb::io::SocketStatus::Done);
        _listener.set_nonblocking(true);
        turn();
    }

    [[nodiscard]] qb::io::uri
    uri() const {
        return qb::io::uri{"tcp://127.0.0.1:" + std::to_string(_listener.local_endpoint().port())};
    }

    /// Every link accepted ends, and every attempt to make another is refused.
    void
    leave() {
        _accepts = false;
        _listener.close();
        _links.clear();
    }

    [[nodiscard]] bool
    linked() const {
        return !_links.empty();
    }

    void
    send(std::string const &bytes) {
        for (auto &link : _links)
            (void) link.write(bytes.data(), bytes.size());
    }
};

/// Pump the loop until `pred()` holds or `timeout` elapses; at least twenty passes are made, however long one of them
/// is held up: what has arrived by then is read.
template <typename Pred>
bool
run_until(Pred &&pred, std::chrono::milliseconds timeout = 30000ms) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    for (int passes = 0; !pred() && (passes < 20 || std::chrono::steady_clock::now() < deadline); ++passes)
        qb::io::async::run(EVRUN_NOWAIT);
    return pred();
}

template <typename C>
[[nodiscard]] bool
made_ready(C &client, Peer &peer) {
    client.connect([](bool) {}, peer.uri(), 30s);
    return run_until([&] { return client.state() == qb::io::connection_state::ready && peer.linked(); });
}

template <typename C>
class ClientAssertions : public ::testing::Test {
protected:
    void
    SetUp() override {
        qb::io::async::init();
    }
    void
    TearDown() override {
        qb::io::async::listener::current.reset_coro_scheduler();
        qb::io::async::listener::current.clear();
    }
};
using ConsumerAssertions       = ClientAssertions<Consumer>;
using RetriedCommandAssertions = ClientAssertions<Client>;

using Kinds = ::testing::Types<Client, Consumer, CoroConsumer>;
struct KindNames {
    template <typename C>
    static std::string
    GetName(int) {
        return std::is_same_v<C, Client> ? "Client" : std::is_same_v<C, Consumer> ? "CallbackConsumer" : "CoroutineConsumer";
    }
};
TYPED_TEST_SUITE(ClientAssertions, Kinds, KindNames);

#ifndef NDEBUG // without the assertions, the first misuse has no end, and the second reads what is freed

/// Ends the process of a misuse that nothing stops, on another word than the one expected.
void
bound_this_process() {
    std::thread{[] {
        std::this_thread::sleep_for(10s);
        std::fputs("never stopped\n", stderr);
        std::_Exit(1);
    }}.detach();
}

/// The connection is on its way, or it is lost during the wait and will be made again: the command is held.
template <typename C>
void
await_a_command_held(bool const lost_during_the_wait) {
    bound_this_process();
    Peer peer;
    C    client;
    client.enable_auto_reconnect(qb::io::reconnect_policy{}.with_initial_delay(1h).with_max_delay(1h));
    if (!lost_during_the_wait)
        client.connect([](bool) {}, peer.uri(), 30s);
    else if (!made_ready(client, peer))
        return;
    qb::io::async::coro_scheduler().spawn([](C &client, Peer &peer, bool const lost) -> qb::io::async::task<void> {
        if (lost)
            peer.leave();
        client.ping([&client](auto &&reply) {
            if (!reply.ok())
                client.ping([](auto &&) {}); // held: the reconnection run has begun
        });
        client.await();
        co_return;
    }(client, peer, lost_during_the_wait));
    run_until([] { return false; }, 20s);
}

template <typename C>
void
destroy_in_the_callback_of_a_reply() {
    bound_this_process();
    Peer peer;
    auto client = std::make_unique<C>();
    if (!made_ready(*client, peer))
        return;
    client->ping([&client](auto &&) { client.reset(); });
    run_until([] { return false; }, 20s);
}

void
destroy_in_the_message_sink() {
    bound_this_process();
    Peer peer;
    auto consumer = std::make_unique<Consumer>();
    consumer->on_message([&consumer](qb::redis::message &&) { consumer.reset(); });
    if (!made_ready(*consumer, peer))
        return;
    peer.send("*3\r\n$7\r\nmessage\r\n$1\r\nc\r\n$1\r\nm\r\n");
    run_until([] { return false; }, 20s);
}

TYPED_TEST(ClientAssertions, AwaitFromACoroutineWithACommandHeldIsAsserted) {
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_DEATH(await_a_command_held<TypeParam>(false), "co_await the command instead");
}

TYPED_TEST(ClientAssertions, ACommandHeldOnlyDuringThatWaitIsAssertedToo) {
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_DEATH(await_a_command_held<TypeParam>(true), "co_await the command instead");
}

TYPED_TEST(ClientAssertions, DestroyedByTheCallbackOfItsReplyIsAsserted) {
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_DEATH(destroy_in_the_callback_of_a_reply<TypeParam>(), "let the callback own the last reference");
}

TEST_F(ConsumerAssertions, DestroyedByItsMessageSinkIsAsserted) {
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_DEATH(destroy_in_the_message_sink(), "let the callback own the last reference");
}

#endif

TYPED_TEST(ClientAssertions, AwaitFromACoroutineReturnsWithTheReplyOfAReadyClient) {
    Peer      peer;
    TypeParam client;
    ASSERT_TRUE(made_ready(client, peer));
    bool told = false, returned = false;
    qb::io::async::coro_scheduler().spawn([](TypeParam &client, bool &told, bool &returned) -> qb::io::async::task<void> {
        client.ping([&told](auto &&reply) { told = reply.ok(); });
        client.await();
        returned = true;
        co_return;
    }(client, told, returned));
    ASSERT_TRUE(run_until([&] { return returned; }));
    EXPECT_TRUE(told) << "the wait returned before the reply";
}

TYPED_TEST(ClientAssertions, ACoroutineCoAwaitsACommandHeld) {
    Peer      peer;
    TypeParam client;
    bool      held = false, ok = false, returned = false;
    client.connect([](bool) {}, peer.uri(), 30s);
    qb::io::async::coro_scheduler().spawn([](TypeParam &client, bool &held, bool &ok, bool &returned) -> qb::io::async::task<void> {
        held             = client.state() != qb::io::connection_state::ready;
        auto const reply = co_await client.ping();
        ok               = reply.ok();
        returned         = true;
    }(client, held, ok, returned));
    ASSERT_TRUE(run_until([&] { return returned; }));
    EXPECT_TRUE(held);
    EXPECT_TRUE(ok);
}

TYPED_TEST(ClientAssertions, AwaitOutsideACoroutineReturnsWithTheReplyOfACommandHeld) {
    Peer      peer;
    TypeParam client;
    bool      ok = false;
    client.connect([](bool) {}, peer.uri(), 30s);
    client.ping([&ok](auto &&reply) { ok = reply.ok(); });
    ASSERT_NE(client.state(), qb::io::connection_state::ready);
    client.await();
    EXPECT_TRUE(ok);
}

TYPED_TEST(ClientAssertions, ACallbackThatOwnsTheLastReferenceEndsItsClientOnceTheReadIsOver) {
    Peer peer;
    auto client = std::make_shared<TypeParam>();
    ASSERT_TRUE(made_ready(*client, peer));
    const std::weak_ptr<TypeParam> last{client};
    bool                           told = false, alive = false;
    auto                          &there = *client;
    there.ping([&told, &alive, &last, keep = std::move(client)](auto &&) {
        told  = true;
        alive = !last.expired();
    });
    ASSERT_TRUE(run_until([&] { return told; }));
    EXPECT_TRUE(alive);
    EXPECT_TRUE(run_until([&] { return last.expired(); }));
}

TYPED_TEST(ClientAssertions, ACallbackGivesTheLastReferenceToTheLoop) {
    Peer peer;
    auto client = std::make_shared<TypeParam>();
    ASSERT_TRUE(made_ready(*client, peer));
    const std::weak_ptr<TypeParam> last{client};
    client->ping([&client](auto &&) { qb::io::async::defer([given = std::move(client)] {}); });
    EXPECT_TRUE(run_until([&] { return last.expired(); }));
}

TYPED_TEST(ClientAssertions, ACallbackDisconnectsAndTheClientGoesAfterTheRead) {
    Peer peer;
    auto client = std::make_unique<TypeParam>();
    ASSERT_TRUE(made_ready(*client, peer));
    bool told = false;
    client->ping([&](auto &&) {
        client->disconnect();
        told = true;
    });
    ASSERT_TRUE(run_until([&] { return told; })); // the read that told it has returned
    EXPECT_EQ(client->state(), qb::io::connection_state::down);
    client.reset();
    run_until([] { return false; }, 5ms);
}

TYPED_TEST(ClientAssertions, TheCallbackOfACommandWithoutReplyMayDestroyItsClient) {
    Peer peer;
    auto client = std::make_unique<TypeParam>();
    ASSERT_TRUE(made_ready(*client, peer));
    bool failed = false;
    client->ping([&](auto &&reply) {
        failed = !reply.ok();
        client.reset();
    });
    peer.leave();
    EXPECT_TRUE(run_until([&] { return client == nullptr; }));
    EXPECT_TRUE(failed);
}

TYPED_TEST(ClientAssertions, OnDisconnectedMayDestroyItsClient) {
    Peer peer;
    auto client = std::make_unique<TypeParam>();
    client->on_disconnected([&client](qb::io::down_reason) { client.reset(); });
    ASSERT_TRUE(made_ready(*client, peer));
    peer.leave();
    EXPECT_TRUE(run_until([&] { return client == nullptr; }));
}

TYPED_TEST(ClientAssertions, OnDownMayDestroyItsClient) {
    Peer peer;
    auto client = std::make_unique<TypeParam>();
    client->on_down([&client](qb::io::down_reason) { client.reset(); });
    ASSERT_TRUE(made_ready(*client, peer));
    peer.leave();
    EXPECT_TRUE(run_until([&] { return client == nullptr; }));
}

TYPED_TEST(ClientAssertions, OnConnectedMayDestroyItsClient) {
    Peer peer;
    auto client = std::make_unique<TypeParam>();
    client->on_connected([&client] { client.reset(); });
    client->connect([](bool) {}, peer.uri(), 30s);
    EXPECT_TRUE(run_until([&] { return client == nullptr; }));
}

TYPED_TEST(ClientAssertions, OnRetryMayDestroyItsClient) {
    Peer peer;
    auto client = std::make_unique<TypeParam>();
    client->enable_auto_reconnect(
        qb::io::reconnect_policy{}.with_initial_delay(1ms).with_on_retry([&client](int, qb::duration) { client.reset(); }));
    ASSERT_TRUE(made_ready(*client, peer));
    peer.leave();
    EXPECT_TRUE(run_until([&] { return client == nullptr; }));
}

TYPED_TEST(ClientAssertions, TheCallbackOfAConnectMayDestroyItsClient) {
    Peer peer;
    auto client = std::make_unique<TypeParam>();
    bool ready  = false;
    client->connect(
        [&](bool ok) {
            ready = ok;
            client.reset();
        },
        peer.uri(), 30s);
    EXPECT_TRUE(run_until([&] { return client == nullptr; }));
    EXPECT_TRUE(ready);
}

TEST_F(RetriedCommandAssertions, OnRetryMayDestroyItsClient) {
    Peer peer;
    auto client = std::make_unique<Client>();
    client->enable_auto_reconnect(qb::io::reconnect_policy{}.with_initial_delay(1h).with_max_delay(1h));
    ASSERT_TRUE(made_ready(*client, peer));
    qb::redis::command_retry retry;
    retry.backoff.with_on_retry([&client](int, qb::duration) { client.reset(); });
    client->retrying(retry).get([](auto &&) {}, "k");
    peer.leave();
    EXPECT_TRUE(run_until([&] { return client == nullptr; }));
}

/// The program ends in the callback of a reply, with a code of its own: the destructors of its statics run under that read.
template <typename C>
void
exit_in_the_callback_of_a_reply() {
    static C client;
    Peer     peer;
    if (!made_ready(client, peer))
        std::_Exit(1);
    client.ping([](auto &&) { std::exit(7); });
    run_until([] { return false; });
    std::_Exit(2);
}

TYPED_TEST(ClientAssertions, ACallbackMayEndTheProgramWithItsClientInStaticStorage) {
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_EXIT(exit_in_the_callback_of_a_reply<TypeParam>(), ::testing::ExitedWithCode(7), "^$");
}

} // namespace client_assertions_test
