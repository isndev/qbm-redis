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
 * @file lifecycle-in-reply-handler.cpp
 * @brief A reply handler that ends the connection and begins another one before it returns.
 *
 * System tier: a loopback socket and NO external redis daemon. The test is the server.
 *
 * A reply handler runs inside the read loop's dispatch of the client's own link. `disconnect()` called there cannot
 * tear the link down under the handler: the teardown -- `on(disconnected)`, the failure of what was in flight -- runs
 * right after the handler returns. A lifecycle begun in the same handler must not install its link over the one whose
 * teardown is still owed:
 *   - `connect()` opens its socket asynchronously: its link is installed from the loop, after that teardown;
 *   - `setup_connection()` adopts an opened socket: it is handed the next link at once.
 * Either way the old link ends once -- its in-flight commands fail, `on_disconnected` fires -- and the new one comes
 * up, takes commands and answers them; nothing the old link's read had buffered reaches the new one. The consumers
 * share the connector: the messages one read brought behind the one whose callback ended the link are dropped too.
 * Outside any dispatch `setup_connection()` installs its link before it returns, as it always did.
 *
 * The wait for the old link's end is a part of the attempt that makes it, under the attempt's one deadline (Huly QB-1284):
 * a handler that runs the loop past it is told that its connect failed, and the handshake has what that wait left.
 */

#include <gtest/gtest.h>
#include <algorithm>
#include <chrono>
#include <memory>
#include <string>
#include <type_traits>
#include <vector>
#include <qb/io/async.h>
#include <qb/io/async/coroutine.h>
#include <qb/io/tcp/listener.h>
#include <qb/io/tcp/socket.h>
#include <qbm/redis/redis.h>

using namespace std::chrono_literals;

namespace lifecycle_in_reply_handler_test {

using Client = qb::redis::tcp::client;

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

/// Run the loop until something the client always tells: it bounds each of its attempts itself. How soon a closed port refuses
/// one is the platform's -- Windows asks it again for two seconds --, so no clock of this file's is set on it.
template <typename Pred>
void
run_until_told(Pred &&pred) {
    while (!pred())
        qb::io::async::run(EVRUN_NOWAIT);
}

/// The server end of one connection: reads whole RESP commands (their verbs kept), writes raw replies.
struct Peer {
    qb::io::tcp::socket      sock;
    std::string              buffer;
    std::vector<std::string> verbs;

    void
    parse() {
        for (;;) {
            if (buffer.empty() || buffer[0] != '*')
                return;
            auto line_end = buffer.find("\r\n");
            if (line_end == std::string::npos)
                return;
            const int   argc = std::stoi(buffer.substr(1, line_end - 1));
            std::size_t pos  = line_end + 2;
            std::string verb;
            for (int i = 0; i < argc; ++i) {
                line_end = buffer.find("\r\n", pos);
                if (line_end == std::string::npos)
                    return;
                const auto len = static_cast<std::size_t>(std::stoul(buffer.substr(pos + 1, line_end - pos - 1)));
                pos            = line_end + 2;
                if (buffer.size() < pos + len + 2)
                    return;
                if (i == 0)
                    verb = buffer.substr(pos, len);
                pos += len + 2;
            }
            buffer.erase(0, pos);
            verbs.push_back(std::move(verb));
        }
    }

    /// Pump the loop until `n` more commands arrived.
    bool
    expect(std::size_t n, std::chrono::milliseconds timeout = 30000ms) {
        const std::size_t want = verbs.size() + n;
        return run_until(
            [&] {
                char buf[4096];
                for (int r; (r = sock.read(buf, sizeof(buf))) > 0;)
                    buffer.append(buf, static_cast<std::size_t>(r));
                parse();
                return verbs.size() >= want;
            },
            timeout);
    }

    void
    send(std::string const &raw) {
        ASSERT_EQ(sock.write(raw.data(), raw.size()), static_cast<int>(raw.size()));
    }
};

struct FakeRedis {
    qb::io::tcp::listener listener;
    std::uint16_t         port = 0;

    FakeRedis() {
        EXPECT_EQ(listener.listen_v4(0, "127.0.0.1"), qb::io::SocketStatus::Done);
        listener.set_nonblocking(true);
        port = listener.local_endpoint().port();
    }
    [[nodiscard]] qb::io::uri
    uri() const {
        return qb::io::uri{"tcp://127.0.0.1:" + std::to_string(port)};
    }
    std::unique_ptr<Peer>
    accept(std::chrono::milliseconds timeout = 30000ms) {
        auto peer     = std::make_unique<Peer>();
        bool accepted = false;
        if (!run_until([&] { return accepted || (accepted = listener.accept(peer->sock) == qb::io::SocketStatus::Done); }, timeout))
            return nullptr;
        peer->sock.set_nonblocking(true);
        return peer;
    }
};

std::string
bulk(std::string const &s) {
    return "$" + std::to_string(s.size()) + "\r\n" + s + "\r\n";
}

/// A RESP3 push frame of a published message, as a subscribed consumer receives it.
std::string
push_message(std::string const &channel, std::string const &payload) {
    return ">3\r\n" + bulk("message") + bulk(channel) + bulk(payload);
}

/// Sets `*marked` once `wait` has passed, from the loop.
qb::io::async::task<void>
mark_after(std::chrono::milliseconds wait, bool *marked) {
    co_await qb::io::async::sleep(wait);
    *marked = true;
}

/// What the client told its application, in order.
struct Told {
    std::vector<std::string> events;
    int                      downs = 0;

    void
    watch(Client &client) {
        client.on_disconnected([this](qb::io::down_reason cause) {
            ++downs;
            events.push_back(std::string{"disconnected:"} + std::string{qb::io::down_reason_name(cause)});
        });
    }
};

class LifecycleInReplyHandler : public ::testing::Test {
protected:
    void
    SetUp() override {
        qb::io::async::init();
    }
    void
    TearDown() override {
        if (qb::io::async::listener::current.has_coro_scheduler()) {
            qb::io::async::run_for(5ms);
            qb::io::async::listener::current.reset_coro_scheduler();
        }
        qb::io::async::listener::current.clear();
    }

    /// Connect `client` to `server` and return the server end.
    static std::unique_ptr<Peer>
    connect(Client &client, FakeRedis &server) {
        auto done = std::make_shared<bool>(false);
        client.connect([done](bool) { *done = true; }, client.uri(), 30s);
        auto peer = server.accept();
        EXPECT_TRUE(peer);
        EXPECT_TRUE(run_until([&] { return *done; }));
        return peer;
    }
};

} // namespace lifecycle_in_reply_handler_test

using namespace lifecycle_in_reply_handler_test;

TEST_F(LifecycleInReplyHandler, DisconnectThenConnectFromAReplyHandlerEndsTheOldLinkThenBringsTheNewOneUp) {
    FakeRedis server;
    Client    client{server.uri()};
    Told      told;
    told.watch(client);
    auto first = connect(client, server);
    ASSERT_TRUE(first);

    int  replies = 0, failed_in_flight = 0;
    bool connected_again = false, connect_called = false;
    client.command<std::string>(
        [&](qb::redis::Reply<std::string> &&) {
            ++replies;
            client.disconnect();
            client.connect(
                [&](bool ok) {
                    connected_again = ok;
                    connect_called  = true;
                },
                client.uri());
        },
        "GET", "a");
    client.command<std::string>(
        [&](qb::redis::Reply<std::string> &&r) {
            if (!r.ok())
                ++failed_in_flight;
        },
        "GET", "b"); // in flight when the handler of the first disconnects: it fails with the link
    ASSERT_TRUE(first->expect(2));
    first->send(bulk("va"));

    auto second = server.accept();
    ASSERT_TRUE(second) << "the connect() made in the reply handler opened no connection";
    ASSERT_TRUE(run_until([&] { return connect_called; }));
    EXPECT_TRUE(connected_again);
    EXPECT_EQ(replies, 1);
    EXPECT_EQ(failed_in_flight, 1) << "what was in flight on the old link failed with it";
    EXPECT_EQ(told.downs, 1) << "the old link's end is told once";
    EXPECT_EQ(client.state(), qb::io::connection_state::ready);

    std::string answer;
    client.command<std::string>(
        [&](qb::redis::Reply<std::string> &&r) {
            if (r.ok())
                answer = r.result();
        },
        "GET", "c");
    ASSERT_TRUE(second->expect(1));
    second->send(bulk("vc"));
    ASSERT_TRUE(run_until([&] { return !answer.empty(); }));
    EXPECT_EQ(answer, "vc") << "the new link answers";
}

TEST_F(LifecycleInReplyHandler, DisconnectThenSetupConnectionFromAReplyHandlerEndsTheOldLinkThenBringsTheNewOneUp) {
    FakeRedis server;
    Client    client{server.uri()};
    Told      told;
    told.watch(client);
    auto first = connect(client, server);
    ASSERT_TRUE(first);

    int  replies = 0, failed_in_flight = 0, stray = 0;
    bool adopted = false, socket_opened = false;
    client.command<std::string>(
        [&](qb::redis::Reply<std::string> &&) {
            ++replies;
            client.disconnect();
            qb::io::tcp::socket fresh;
            socket_opened = fresh.connect_v4("127.0.0.1", server.port) == 0; // loopback: connected when it returns
            adopted       = client.setup_connection(server.uri(), std::move(fresh));
        },
        "GET", "a");
    client.command<std::string>(
        [&](qb::redis::Reply<std::string> &&r) {
            if (r.ok())
                ++stray; // the old link's second reply, read by the same read as the first, must not be delivered
            else
                ++failed_in_flight;
        },
        "GET", "b");
    ASSERT_TRUE(first->expect(2));
    first->send(bulk("va") + bulk("vb")); // both replies in one read: the slicing loop goes on after the handler

    auto second = server.accept();
    ASSERT_TRUE(second) << "the socket the handler opened was not accepted";
    ASSERT_TRUE(run_until([&] { return client.state() == qb::io::connection_state::ready; }))
        << "the adopted link never came up: state " << static_cast<int>(client.state());
    EXPECT_TRUE(socket_opened);
    EXPECT_TRUE(adopted);
    EXPECT_EQ(replies, 1);
    EXPECT_EQ(stray, 0) << "a reply of the link the handler ended was delivered after it";
    EXPECT_EQ(failed_in_flight, 1) << "what was in flight on the old link failed with it";
    EXPECT_EQ(told.downs, 1) << "the old link's end is told once";

    std::string answer;
    client.command<std::string>(
        [&](qb::redis::Reply<std::string> &&r) {
            if (r.ok())
                answer = r.result();
        },
        "GET", "c");
    ASSERT_TRUE(second->expect(1));
    EXPECT_EQ(second->verbs.back(), "GET") << "the new link carries the new command";
    second->send(bulk("vc"));
    ASSERT_TRUE(run_until([&] { return !answer.empty(); }));
    EXPECT_EQ(answer, "vc") << "the new link answers";
}

TEST_F(LifecycleInReplyHandler, AConnectMadeInAReplyHandlerThatThenRunsTheLoopWaitsForTheOldLinkToEnd) {
    // The handler ends the link, begins another lifecycle, then runs the loop itself -- a synchronous wait on some
    // other work. The loop it runs completes the new transport's connect while the old link's teardown is still
    // owed (it runs when this handler returns): the new link must not be installed under it.
    FakeRedis server;
    Client    client{server.uri()};
    Told      told;
    told.watch(client);
    auto first = connect(client, server);
    ASSERT_TRUE(first);

    std::unique_ptr<Peer> second;
    int                   replies = 0, stray = 0, failed_in_flight = 0;
    bool                  connected_again = false, connect_called = false, called_under_the_handler = false;
    client.command<std::string>(
        [&](qb::redis::Reply<std::string> &&) {
            ++replies;
            client.disconnect();
            client.connect(
                [&](bool ok) {
                    connected_again = ok;
                    connect_called  = true;
                },
                client.uri());
            // The new transport reached the listener, then turns of the loop: its installation waits.
            EXPECT_TRUE(run_until([&] { return second || (second = server.accept(0ms)); }));
            run_until([&] { return connect_called; }, 300ms);
            called_under_the_handler = connect_called;
        },
        "GET", "a");
    client.command<std::string>(
        [&](qb::redis::Reply<std::string> &&r) {
            if (r.ok())
                ++stray;
            else
                ++failed_in_flight;
        },
        "GET", "b");
    ASSERT_TRUE(first->expect(2));
    first->send(bulk("va") + bulk("vb"));

    ASSERT_TRUE(run_until([&] { return replies == 1; }));
    ASSERT_TRUE(second) << "the connect() made in the reply handler opened no connection";
    ASSERT_TRUE(run_until([&] { return connect_called; })) << "state " << static_cast<int>(client.state());
    EXPECT_FALSE(called_under_the_handler) << "the new link came up under the handler of the link it replaces";
    EXPECT_TRUE(connected_again);
    EXPECT_EQ(replies, 1);
    EXPECT_EQ(stray, 0) << "a reply of the link the handler ended was delivered after it";
    EXPECT_EQ(failed_in_flight, 1) << "what was in flight on the old link failed with it";
    EXPECT_EQ(told.downs, 1) << "the old link's end is told once";
    EXPECT_EQ(client.state(), qb::io::connection_state::ready);

    std::string answer;
    client.command<std::string>(
        [&](qb::redis::Reply<std::string> &&r) {
            if (r.ok())
                answer = r.result();
        },
        "GET", "c");
    ASSERT_TRUE(second->expect(1));
    second->send(bulk("vc"));
    ASSERT_TRUE(run_until([&] { return !answer.empty(); }));
    EXPECT_EQ(answer, "vc") << "the new link answers";
}

TEST_F(LifecycleInReplyHandler, AConnectThatReachesNothingUnderTheHandlerLeavesTheOldLinksCauseAlone) {
    // The attempt fails without a link, under the handler, before the old link's end is told: that end is still the
    // application's own disconnect(), told once, and the client goes down once, for the attempt.
    FakeRedis server;
    Client    client{server.uri()};
    Told      told;
    told.watch(client);
    client.on_down(
        [&](qb::io::down_reason cause) { told.events.push_back(std::string{"down:"} + std::string{qb::io::down_reason_name(cause)}); });
    auto first = connect(client, server);
    ASSERT_TRUE(first);
    qb::io::uri nowhere;
    {
        FakeRedis gone;
        nowhere = gone.uri();
    }
    bool handled = false, called = false, connected = true;
    client.command<std::string>(
        [&](qb::redis::Reply<std::string> &&) {
            client.disconnect();
            client.connect(
                [&](bool ok) {
                    called    = true;
                    connected = ok;
                },
                nowhere);
            run_until_told([&] { return called; }); // without waiting for the handler, which waits here
            handled = true;
        },
        "GET", "a");
    ASSERT_TRUE(first->expect(1));
    first->send(bulk("va"));
    ASSERT_TRUE(run_until([&] { return handled; }));
    run_until([] { return false; }, 20ms);
    EXPECT_FALSE(connected);
    EXPECT_EQ(told.events, (std::vector<std::string>{"down:peer", "disconnected:user"}));
    EXPECT_EQ(client.state(), qb::io::connection_state::down);
    EXPECT_EQ(client.down_reason(), qb::io::down_reason::peer);
}

TEST_F(LifecycleInReplyHandler, ASetupConnectionMadeInAReplyHandlerThatThenRunsTheLoopWaitsForTheOldLinkToEnd) {
    // As above with an adopted socket: the adoption runs at the scheduler's next drain, which the handler's own loop
    // reaches while the old link's teardown is still owed.
    FakeRedis server;
    Client    client{server.uri()};
    Told      told;
    told.watch(client);
    auto first = connect(client, server);
    ASSERT_TRUE(first);

    int  replies = 0, stray = 0, failed_in_flight = 0;
    bool adopted = false, ready_under_the_handler = false;
    client.command<std::string>(
        [&](qb::redis::Reply<std::string> &&) {
            ++replies;
            client.disconnect();
            qb::io::tcp::socket fresh;
            ASSERT_EQ(fresh.connect_v4("127.0.0.1", server.port), 0);
            adopted = client.setup_connection(server.uri(), std::move(fresh));
            run_until([&] { return client.state() == qb::io::connection_state::ready; }, 300ms);
            ready_under_the_handler = client.state() == qb::io::connection_state::ready;
        },
        "GET", "a");
    client.command<std::string>(
        [&](qb::redis::Reply<std::string> &&r) {
            if (r.ok())
                ++stray;
            else
                ++failed_in_flight;
        },
        "GET", "b");
    ASSERT_TRUE(first->expect(2));
    first->send(bulk("va") + bulk("vb"));

    auto second = server.accept();
    ASSERT_TRUE(second) << "the socket the handler opened was not accepted";
    ASSERT_TRUE(run_until([&] { return client.state() == qb::io::connection_state::ready; }))
        << "the adopted link never came up: state " << static_cast<int>(client.state());
    EXPECT_TRUE(adopted);
    EXPECT_FALSE(ready_under_the_handler) << "the adopted link came up under the handler of the link it replaces";
    EXPECT_EQ(replies, 1);
    EXPECT_EQ(stray, 0) << "a reply of the link the handler ended was delivered after it";
    EXPECT_EQ(failed_in_flight, 1) << "what was in flight on the old link failed with it";
    EXPECT_EQ(told.downs, 1) << "the old link's end is told once";

    std::string answer;
    client.command<std::string>(
        [&](qb::redis::Reply<std::string> &&r) {
            if (r.ok())
                answer = r.result();
        },
        "GET", "c");
    ASSERT_TRUE(second->expect(1));
    second->send(bulk("vc"));
    ASSERT_TRUE(run_until([&] { return !answer.empty(); }));
    EXPECT_EQ(answer, "vc") << "the new link answers";
}

TEST_F(LifecycleInReplyHandler, AConnectMadeWhenTheLinkIsLostThatThenRunsTheLoopWaitsForTheTeardownToEnd) {
    // The peer closes. The command in flight fails from inside the link's teardown, and its callback connects again
    // and runs the loop: the new transport connects while that teardown is still running -- the watcher of the old
    // link is stopped, and its transport ended, only after the callback returns.
    FakeRedis server;
    Client    client{server.uri()};
    Told      told;
    told.watch(client);
    auto first = connect(client, server);
    ASSERT_TRUE(first);

    std::unique_ptr<Peer> second;
    int                   failures        = 0;
    bool                  connected_again = false, connect_called = false, called_under_the_teardown = false;
    client.command<std::string>(
        [&](qb::redis::Reply<std::string> &&r) {
            if (r.ok())
                return;
            ++failures;
            client.connect(
                [&](bool ok) {
                    connected_again = ok;
                    connect_called  = true;
                },
                client.uri());
            // The new transport reached the listener, then turns of the loop: its installation waits.
            EXPECT_TRUE(run_until([&] { return second || (second = server.accept(0ms)); }));
            run_until([&] { return connect_called; }, 300ms);
            called_under_the_teardown = connect_called;
        },
        "GET", "a");
    ASSERT_TRUE(first->expect(1));
    first->sock.disconnect(); // the link is lost with the command in flight

    ASSERT_TRUE(run_until([&] { return failures == 1; }));
    ASSERT_TRUE(second) << "the connect() made in the failure callback opened no connection";
    ASSERT_TRUE(run_until([&] { return connect_called; })) << "state " << static_cast<int>(client.state());
    EXPECT_FALSE(called_under_the_teardown) << "the new link came up inside the teardown of the link it replaces";
    EXPECT_TRUE(connected_again);
    EXPECT_EQ(failures, 1);
    EXPECT_EQ(told.downs, 1) << "the lost link's end is told once";
    EXPECT_EQ(client.state(), qb::io::connection_state::ready);

    std::string answer;
    client.command<std::string>(
        [&](qb::redis::Reply<std::string> &&r) {
            if (r.ok())
                answer = r.result();
        },
        "GET", "c");
    ASSERT_TRUE(second->expect(1)) << "the new link carries nothing: it was ended with the old one";
    second->send(bulk("vc"));
    ASSERT_TRUE(run_until([&] { return !answer.empty(); }));
    EXPECT_EQ(answer, "vc") << "the new link answers";
}

TEST_F(LifecycleInReplyHandler, SetupConnectionOutsideAnyDispatchInstallsItsLinkBeforeItReturns) {
    // The ordinary caller: nothing of a previous link is owed, and the adopted socket is the client's transport when
    // the call returns, as it always was -- what the caller reads of the client then is the new link's.
    FakeRedis           server;
    Client              client{server.uri()};
    qb::io::tcp::socket fresh;
    ASSERT_EQ(fresh.connect_v4("127.0.0.1", server.port), 0);
    ASSERT_TRUE(client.setup_connection(server.uri(), std::move(fresh)));
    EXPECT_EQ(client.state(), qb::io::connection_state::handshaking) << "the link is not installed when setup_connection() returns";
    EXPECT_TRUE(client.transport().is_open()) << "the adopted socket is not the client's transport when setup_connection() returns";

    auto peer = server.accept();
    ASSERT_TRUE(peer);
    ASSERT_TRUE(run_until([&] { return client.state() == qb::io::connection_state::ready; }));
    std::string answer;
    client.command<std::string>(
        [&](qb::redis::Reply<std::string> &&r) {
            if (r.ok())
                answer = r.result();
        },
        "GET", "k");
    ASSERT_TRUE(peer->expect(1));
    peer->send(bulk("v"));
    ASSERT_TRUE(run_until([&] { return !answer.empty(); }));
    EXPECT_EQ(answer, "v");
}

TEST_F(LifecycleInReplyHandler, ADisconnectMadeWhileTheNewLinkWaitsSupersedesIt) {
    // The handler ends its link, begins another lifecycle, runs the loop -- the new transport connects and waits for
    // the old link's teardown -- and then changes its mind: the waiting attempt installs nothing and gives its
    // socket up.
    FakeRedis server;
    Client    client{server.uri()};
    Told      told;
    told.watch(client);
    auto first = connect(client, server);
    ASSERT_TRUE(first);

    std::unique_ptr<Peer> second;
    bool                  connect_called = false, connected_again = true, waited_under_the_handler = false;
    client.command<std::string>(
        [&](qb::redis::Reply<std::string> &&) {
            client.disconnect();
            client.connect(
                [&](bool ok) {
                    connected_again = ok;
                    connect_called  = true;
                },
                client.uri());
            // The new transport reached the listener, then turns of the loop: its installation waits.
            EXPECT_TRUE(run_until([&] { return second || (second = server.accept(0ms)); }));
            run_until([&] { return connect_called; }, 300ms);
            waited_under_the_handler = !connect_called;
            client.disconnect(); // and the caller changes its mind before the handler returns
        },
        "GET", "a");
    ASSERT_TRUE(first->expect(1));
    first->send(bulk("va"));

    ASSERT_TRUE(run_until([&] { return connect_called; })) << "the superseded connect() never completed";
    ASSERT_TRUE(second) << "the connect() made in the handler opened no connection";
    EXPECT_TRUE(waited_under_the_handler);
    EXPECT_FALSE(connected_again) << "a connect() superseded while its link waited reported success";
    EXPECT_EQ(client.state(), qb::io::connection_state::down);
    EXPECT_EQ(told.downs, 1) << "the old link's end is told once";
    EXPECT_TRUE(run_until([&] {
        char octet = 0; // the accepted end is non-blocking: 0 is the end of the stream, an error is "nothing yet"
        return ::recv(second->sock.native_handle(), &octet, 1, 0) == 0;
    })) << "the socket of the superseded attempt was not closed";
}

TEST_F(LifecycleInReplyHandler, AConsumersMessageCallbackThatDisconnectsIsNotHandedTheRestOfItsRead) {
    // Two messages in one read: the callback of the first ends the link. The second is the dead link's.
    FakeRedis                                    server;
    int                                          seen = 0;
    std::string                                  after_disconnect;
    std::unique_ptr<qb::redis::tcp::cb_consumer> consumer;
    consumer  = std::make_unique<qb::redis::tcp::cb_consumer>(server.uri(), [&](qb::redis::message &&m) {
        if (++seen == 1) {
            consumer->disconnect();
            return;
        }
        after_disconnect += m.payload;
    });
    auto done = std::make_shared<bool>(false);
    consumer->connect([done](bool) { *done = true; }, consumer->uri());
    auto peer = server.accept();
    ASSERT_TRUE(peer);
    ASSERT_TRUE(run_until([&] { return *done; }));

    peer->send(push_message("news", "first") + push_message("news", "second"));
    ASSERT_TRUE(run_until([&] { return seen >= 1 && consumer->state() == qb::io::connection_state::down; }));
    run_until([] { return false; }, 100ms); // anything still due is dispatched
    EXPECT_EQ(seen, 1) << "a message of the link the callback had just ended was delivered after its disconnect(): '" << after_disconnect
                       << "'";
    consumer.reset();
}

TEST_F(LifecycleInReplyHandler, AConsumersMessageCallbackThatDisconnectsThenConnectsIsNotHandedTheOldLinksMessages) {
    FakeRedis                                    server;
    int                                          seen            = 0;
    bool                                         connected_again = false;
    std::string                                  after_reconnect;
    std::unique_ptr<qb::redis::tcp::cb_consumer> consumer;
    consumer  = std::make_unique<qb::redis::tcp::cb_consumer>(server.uri(), [&](qb::redis::message &&m) {
        if (m.is_gap())
            return; // the marker of the gap between the two links: not a message of either
        if (++seen == 1) {
            consumer->disconnect();
            consumer->connect([&](bool ok) { connected_again = ok; }, consumer->uri());
            return;
        }
        after_reconnect += m.payload;
    });
    auto done = std::make_shared<bool>(false);
    consumer->connect([done](bool) { *done = true; }, consumer->uri());
    auto first = server.accept();
    ASSERT_TRUE(first);
    ASSERT_TRUE(run_until([&] { return *done; }));

    first->send(push_message("news", "first") + push_message("news", "second"));
    auto second = server.accept();
    ASSERT_TRUE(second) << "the connect() made in the callback opened no connection";
    ASSERT_TRUE(run_until([&] { return connected_again; }));
    EXPECT_EQ(seen, 1) << "the ended link's next message reached the consumer of the new lifecycle: '" << after_reconnect << "'";

    second->send(push_message("news", "third"));
    ASSERT_TRUE(run_until([&] { return seen >= 2; }));
    EXPECT_EQ(after_reconnect, "third") << "the new link's messages are delivered";
    consumer.reset();
}

// One message read behind a pending gap has two or three callbacks: on_gap, the marker, then the message or its drop. The one
// that ends the link is the last told of that read, whether it only disconnects or also begins the next link -- and, from a
// read, waits for it (at ready the callback runs in the handshake's coroutine, where no wait is made: await()'s own note).
enum class Ends { on_gap, marker };
enum class Then { nothing, connects, waits };

struct GapScene {
    FakeRedis                server;
    std::unique_ptr<Peer>    peer;
    std::vector<std::string> told;
    Ends                     ends     = Ends::on_gap;
    Then                     then     = Then::nothing; ///< what the callback does once it has disconnected
    bool                     finished = false;         ///< it has run
    bool                     armed    = false;         ///< from the second link on
    std::unique_ptr<Peer>    next;                     ///< the server end of the link the callback asks for
    std::shared_ptr<bool>    alive{std::make_shared<bool>(true)};

    ~GapScene() {
        *alive = false;
    }

    template <typename Consumer>
    void
    callback(Consumer &consumer, Ends here, std::string const &what) {
        told.push_back(what);
        if (!armed || finished || here != ends)
            return;
        finished = true;
        consumer.disconnect();
        if (then == Then::nothing)
            return;
        consumer.connect([this](bool ok) { told.push_back(ok ? "next:up" : "next:no"); }, consumer.uri());
        consumer.ping([this](auto &&) { told.push_back("held"); }, "held");
        qb::io::async::defer([this, alive = alive] {
            if (*alive)
                answer_next();
        });
        if (then == Then::waits)
            consumer.await();
        told.push_back("back");
    }

    /// The next link's server: it answers the handshake's SELECT, then the PING.
    void
    answer_next() {
        if (!next) {
            auto fresh = std::make_unique<Peer>();
            if (server.listener.accept(fresh->sock) == qb::io::SocketStatus::Done) {
                fresh->sock.set_nonblocking(true);
                next = std::move(fresh);
            }
        }
        if (next) {
            char buf[4096];
            for (int r; (r = next->sock.read(buf, sizeof(buf))) > 0;)
                next->buffer.append(buf, static_cast<std::size_t>(r));
            const auto before = next->verbs.size();
            next->parse();
            for (auto i = before; i < next->verbs.size(); ++i)
                next->send(next->verbs[i] == "SELECT" ? std::string{"+OK\r\n"} : bulk("held"));
            if (next->verbs.size() >= 2)
                return;
        }
        qb::io::async::defer([this, alive = alive] {
            if (*alive)
                answer_next();
        });
    }

    template <typename Consumer>
    void
    watch(Consumer &consumer) {
        consumer.with_select(1); // the handshake has a step: a message may be read before the consumer is ready
        consumer.on_gap([this, &consumer](qb::io::gap_info const &) { callback(consumer, Ends::on_gap, "on_gap"); });
        consumer.on_connected([this] { told.push_back("up"); });
    }

    /// A first link, lost; then a second one whose handshake is answered by `answers`.
    template <typename Consumer>
    void
    play(Consumer &consumer, std::string const &answers) {
        for (const bool second : {false, true}) {
            consumer.connect([](bool) {}, consumer.uri());
            peer = server.accept();
            ASSERT_TRUE(peer);
            ASSERT_TRUE(peer->expect(1));
            armed = second;
            peer->send(second ? answers : std::string{"+OK\r\n"});
            if (second)
                break;
            ASSERT_TRUE(run_until([&] { return consumer.is_connected(); }));
            peer.reset();
            ASSERT_TRUE(run_until([&] { return consumer.state() == qb::io::connection_state::down; }));
            told.clear();
        }
        ASSERT_TRUE(run_until([&] {
            const auto last = then == Then::waits ? "back" : "held";
            return finished && (then == Then::nothing || std::find(told.begin(), told.end(), last) != told.end());
        }));
        run_until([] { return false; }, 20ms); // anything still due is told, and must not be
    }

    [[nodiscard]] static std::string
    name(Ends ends, bool at_ready, Then then) {
        return std::string{ends == Ends::on_gap ? "ended by on_gap" : "ended by the marker"} + (at_ready ? ", at ready" : ", in a read")
               + (then == Then::nothing    ? ""
                  : then == Then::connects ? ", connects again"
                                           : ", connects again and waits");
    }
};

TEST_F(LifecycleInReplyHandler, AConsumersGapCallbackThatDisconnectsIsTheLastToldOfItsRead) {
    for (const Ends ends : {Ends::on_gap, Ends::marker})
        for (const bool at_ready : {false, true})
            for (const Then then : {Then::nothing, at_ready ? Then::connects : Then::waits}) {
                SCOPED_TRACE(GapScene::name(ends, at_ready, then));
                GapScene                    scene;
                qb::redis::tcp::cb_consumer consumer{scene.server.uri()};
                scene.ends = ends;
                scene.then = then;
                scene.watch(consumer);
                consumer.on_message([&](qb::redis::message &&m) {
                    scene.callback(consumer, Ends::marker, m.is_gap() ? std::string{"marker"} : "message:" + m.payload);
                });
                scene.play(consumer, at_ready ? std::string{"+OK\r\n"} : push_message("news", "early") + "+OK\r\n");
                std::vector<std::string> expected{"on_gap"};
                if (ends == Ends::marker)
                    expected.push_back("marker");
                if (then == Then::connects)
                    expected.push_back("back");
                if (then != Then::nothing) // the next link's own gap, then its ready
                    expected.insert(expected.end(), {"on_gap", "marker", "up", "next:up", "held"});
                if (then == Then::waits)
                    expected.push_back("back");
                EXPECT_EQ(scene.told, expected);
            }
}

TEST_F(LifecycleInReplyHandler, ACoroutineConsumersGapCallbackThatDisconnectsIsTheLastToldOfItsRead) {
    // A queue of one: the marker takes the place, and the message behind it is a drop, told by on_message_dropped.
    for (const std::size_t capacity : {std::size_t{1}, std::size_t{8}})
        for (const Then then : {Then::nothing, Then::waits}) {
            const bool again = then == Then::waits;
            SCOPED_TRACE(GapScene::name(Ends::on_gap, false, then) + ", a queue of " + std::to_string(capacity));
            GapScene                    scene;
            qb::redis::tcp::co_consumer consumer{scene.server.uri(), capacity};
            std::vector<std::string>    received;
            scene.then = then;
            scene.watch(consumer);
            consumer.on_message_dropped([&](qb::redis::message &&m) { scene.told.push_back("dropped:" + m.payload); });
            scene.play(consumer, push_message("news", "early") + "+OK\r\n");
            std::vector<std::string> expected{"on_gap"};
            if (again) {
                // The unread marker leaves no room for another in a queue of one: that gap waits for the end of the stream.
                if (capacity > 1)
                    expected.push_back("on_gap");
                expected.insert(expected.end(), {"up", "next:up", "held", "back"});
            }
            EXPECT_EQ(scene.told, expected);
            consumer.disconnect();
            bool over = false;
            qb::io::async::coro_scheduler().spawn(
                [](qb::redis::tcp::co_consumer &consumer, std::vector<std::string> &received, bool &over) -> qb::io::async::task<void> {
                    while (auto m = co_await consumer.receive())
                        received.push_back(m->is_gap() ? std::string{"marker"} : m->payload);
                    over = true;
                }(consumer, received, over));
            ASSERT_TRUE(run_until([&] { return over; }));
            // The gap a queue of one had no room for is given in front of the stream's end: no marker had told it (Huly QB-1284).
            EXPECT_EQ(received, std::vector<std::string>(again ? 2 : 1, "marker")) << "the ended link's message was queued";
        }
}

TEST_F(LifecycleInReplyHandler, AConsumerDestroyedByItsGapHookAtReadyIsNotHandedTheMarker) {
    // At ready no read of the consumer is on the stack: the hook may destroy it, and nothing of it is read after (ASan).
    FakeRedis server;
    int       markers = 0, ups = 0;
    bool      destroyed = false;
    auto      consumer  = std::make_unique<qb::redis::tcp::cb_consumer>(server.uri(), [&](qb::redis::message &&) { ++markers; });
    consumer->on_gap([&](qb::io::gap_info const &) {
        destroyed = true;
        consumer.reset();
    });
    for (const bool second : {false, true}) {
        consumer->connect([](bool) {}, consumer->uri());
        auto peer = server.accept();
        ASSERT_TRUE(peer);
        if (second)
            break;
        ASSERT_TRUE(run_until([&] { return consumer->is_connected(); }));
        consumer->disconnect();
        consumer->on_connected([&] { ++ups; });
    }
    ASSERT_TRUE(run_until([&] { return destroyed; }));
    run_until([] { return false; }, 20ms);
    EXPECT_EQ(markers, 0);
    EXPECT_EQ(ups, 0);
}

TEST_F(LifecycleInReplyHandler, AConsumersCommandFailedByAnUnreadableReplyIsTheLastToldOfItIfItDisconnects) {
    // A reply no command can take fails the one in flight, then is told to on_error.
    for (const bool disconnects : {false, true}) {
        SCOPED_TRACE(disconnects);
        FakeRedis                   server;
        std::vector<std::string>    told;
        qb::redis::tcp::cb_consumer consumer{server.uri()};
        consumer.on_error([&](qb::redis::error &&) { told.push_back("on_error"); });
        consumer.connect([](bool) {}, consumer.uri());
        auto peer = server.accept();
        ASSERT_TRUE(peer);
        ASSERT_TRUE(run_until([&] { return consumer.is_connected(); }));
        consumer.ping(
            [&](auto &&reply) {
                told.push_back(reply.ok() ? "ok" : "failed");
                if (disconnects)
                    consumer.disconnect();
            },
            "x");
        ASSERT_TRUE(peer->expect(1));
        peer->send("*0\r\n");
        ASSERT_TRUE(run_until([&] { return !told.empty(); }));
        run_until([] { return false; }, 20ms);
        EXPECT_EQ(told, disconnects ? std::vector<std::string>{"failed"} : (std::vector<std::string>{"failed", "on_error"}));
    }
}

TEST_F(LifecycleInReplyHandler, ADisconnectMadeByTheHookOfALostLinkStartsNoRunWhateverPolicyThatHookArms) {
    // disconnect() is terminal: it starts no reconnection run, whatever the policy. On a client the loss had already
    // left down -- no policy armed when the link was lost -- it did nothing at all: a policy the same hook armed then
    // started a run, and the client came back by itself.
    FakeRedis server;
    Client    client{server.uri()};
    auto      first = connect(client, server);
    ASSERT_TRUE(first);

    int                              hooks = 0;
    std::vector<qb::io::down_reason> downs;
    client.on_down([&](qb::io::down_reason reason) { downs.push_back(reason); });
    client.on_disconnected([&](qb::io::down_reason) {
        ++hooks;
        client.enable_auto_reconnect(
            qb::redis::RetryPolicy{}.with_max_attempts(-1).with_initial_delay(10ms).with_max_delay(20ms).with_jitter(false));
        client.disconnect();
    });
    first->sock.disconnect(); // the peer closes: the link is lost with no policy armed

    ASSERT_TRUE(run_until([&] { return hooks == 1; }));
    EXPECT_FALSE(server.accept(300ms)) << "a reconnection run dialed after an explicit disconnect()";
    EXPECT_EQ(client.state(), qb::io::connection_state::down);
    EXPECT_FALSE(client.is_reconnecting());
    ASSERT_EQ(downs.size(), 1u) << "down is told once";
    EXPECT_EQ(downs.front(), qb::io::down_reason::peer) << "down as the loss left it";

    // The next connect() is a new lifecycle: the mark does not outlive it.
    auto second = connect(client, server);
    ASSERT_TRUE(second);
    EXPECT_EQ(client.state(), qb::io::connection_state::ready);
    hooks = 0;
    client.on_disconnected([&](qb::io::down_reason) { ++hooks; });
    second->sock.disconnect();
    ASSERT_TRUE(run_until([&] { return hooks == 1; }));
    EXPECT_TRUE(server.accept()) << "the policy armed earlier recovers the next loss: nothing was left of the disconnect()";
}

TEST_F(LifecycleInReplyHandler, APolicyArmedByTheHookOfALostLinkStartsARun) {
    // The other half: a hook that arms a policy, and does not disconnect, has its run.
    FakeRedis server;
    Client    client{server.uri()};
    auto      first = connect(client, server);
    ASSERT_TRUE(first);

    int hooks = 0;
    client.on_disconnected([&](qb::io::down_reason) {
        ++hooks;
        client.enable_auto_reconnect(
            qb::redis::RetryPolicy{}.with_max_attempts(-1).with_initial_delay(10ms).with_max_delay(20ms).with_jitter(false));
    });
    first->sock.disconnect();

    ASSERT_TRUE(run_until([&] { return hooks == 1; }));
    auto second = server.accept();
    ASSERT_TRUE(second) << "the policy the hook armed started no run";
    ASSERT_TRUE(run_until([&] { return client.state() == qb::io::connection_state::ready; }));
}

TEST_F(LifecycleInReplyHandler, ADisconnectMadeByAFailureCallbackOfALostLinkStartsNoRunWhateverPolicyTheHookArms) {
    // The same from the failure callback of a command the lost link carried, the hook arming the policy after it:
    // the loss is still deciding when the callback disconnects.
    FakeRedis server;
    Client    client{server.uri()};
    auto      first = connect(client, server);
    ASSERT_TRUE(first);

    int                              failures = 0, hooks = 0;
    std::vector<qb::io::down_reason> downs;
    client.on_down([&](qb::io::down_reason reason) { downs.push_back(reason); });
    client.on_disconnected([&](qb::io::down_reason) {
        ++hooks;
        client.enable_auto_reconnect(
            qb::redis::RetryPolicy{}.with_max_attempts(-1).with_initial_delay(10ms).with_max_delay(20ms).with_jitter(false));
    });
    client.command<std::string>(
        [&](qb::redis::Reply<std::string> &&r) {
            if (r.ok())
                return;
            ++failures;
            client.disconnect();
        },
        "GET", "a");
    ASSERT_TRUE(first->expect(1));
    first->sock.disconnect(); // the link is lost with the command in flight, no policy armed

    ASSERT_TRUE(run_until([&] { return hooks == 1; }));
    EXPECT_EQ(failures, 1);
    EXPECT_FALSE(server.accept(300ms)) << "a policy the hook armed started a run after the failure callback's disconnect()";
    EXPECT_EQ(client.state(), qb::io::connection_state::down);
    ASSERT_EQ(downs.size(), 1u) << "down is told once";
    EXPECT_EQ(downs.front(), qb::io::down_reason::peer) << "down as the loss left it";
}

/// The loop destroys `client` after `passes` more of its passes.
void
destroy_after(std::shared_ptr<Client> client, int passes) {
    qb::io::async::defer([client = std::move(client), passes]() mutable {
        if (passes > 0)
            destroy_after(std::move(client), passes - 1);
    });
}

TEST_F(LifecycleInReplyHandler, AClientGivenUpByItsHandlerAfterTheNextConnectLeavesNothingThatReadsIt) {
    // A client is not destroyed inside its own reply handler: the read pass below that handler is the client's own, and
    // reads it afterwards. A handler done with its client gives it to the loop, which destroys it once that pass is over
    // -- here with the old link just torn down and the attempt the handler began anywhere on its way, or up.
    enum class Way { disconnects, connects, waits, submits, submits_and_waits };
    for (const Way way : {Way::disconnects, Way::connects, Way::waits, Way::submits, Way::submits_and_waits})
        for (int passes = 0; passes < 8; ++passes) {
            SCOPED_TRACE(::testing::Message() << "way " << static_cast<int>(way) << ", " << passes << " passes later");
            FakeRedis server;
            bool      gone   = false;
            auto      client = std::shared_ptr<Client>{new Client{server.uri()}, [&gone](Client *last) {
                                                      delete last;
                                                      gone = true;
                                                       }};
            auto      first  = connect(*client, server);
            ASSERT_TRUE(first);

            int replies = 0, failed = 0;
            client->set_command_timeout(50ms);
            client->command<std::string>(
                [&](qb::redis::Reply<std::string> &&) {
                    ++replies;
                    client->disconnect();
                    if (way != Way::disconnects)
                        client->connect([](bool) {}, server.uri(), 200ms);
                    if (way == Way::submits || way == Way::submits_and_waits)
                        client->command<std::string>([](qb::redis::Reply<std::string> &&) {}, "GET", "held");
                    if (way == Way::waits || way == Way::submits_and_waits)
                        client->await(); // the server answers nothing on the new link: the command timeout ends the wait
                    destroy_after(std::move(client), passes);
                },
                "GET", "a");
            client->command<std::string>([&](qb::redis::Reply<std::string> &&reply) { failed += !reply.ok(); }, "GET", "b");
            ASSERT_TRUE(first->expect(2));
            first->send(bulk("a") + bulk("b"));

            ASSERT_TRUE(run_until([&] { return gone; })) << "the client was never destroyed";
            run_until([] { return false; }, 5ms); // what it left on the loop finds it gone
            EXPECT_EQ(replies, 1);
            EXPECT_EQ(failed, 1) << "the command behind the handler's own fails once, with the old link";
        }
}

/// How the client of the case below comes to tell what it tells.
enum class End { peer_closes, disconnects, times_out, refused, run_spent, abandoned, held_too_long, handshake_refused, comes_up };

/// What it tells, of which one destroys it.
enum class Told_by { in_flight, on_disconnected, on_down, verdict, held, on_retry, on_connected };

template <typename C>
class DestroyedByWhatItTells : public LifecycleInReplyHandler {
protected:
    std::unique_ptr<C> _client;
    Told_by            _by{};
    int                _told = 0;

    static constexpr bool has_command_timeout = std::is_same_v<C, Client>; // a consumer has none

    /// A callback of the client: the one the case is about destroys it, inside itself, then reads what it carries: the
    /// client's own callbacks go with it, and the one that runs must not.
    auto
    tells(Told_by who) {
        return [this, who, carried = std::string(64, 'c')](auto &&...) {
            if (who != _by)
                return;
            ++_told;
            _client.reset();
            EXPECT_EQ(carried, std::string(64, 'c'));
        };
    }

    void
    submit(Told_by who) {
        if constexpr (std::is_same_v<C, Client>)
            _client->template command<std::string>(tells(who), "GET", "a");
        else
            _client->subscribe(tells(who), "a");
    }

    void
    run(End end, Told_by by) {
        SCOPED_TRACE(::testing::Message() << "end " << static_cast<int>(end) << ", told by " << static_cast<int>(by));
        _by   = by;
        _told = 0;
        FakeRedis     server;
        std::uint16_t nobody = 0;
        {
            FakeRedis closed; // its port, once nobody listens there
            nobody = closed.port;
        }
        const qb::io::uri refusing{"tcp://127.0.0.1:" + std::to_string(nobody)};
        _client = std::make_unique<C>(server.uri());
        _client->on_disconnected(tells(Told_by::on_disconnected));
        _client->on_down(tells(Told_by::on_down));
        _client->on_connected(tells(Told_by::on_connected));

        std::unique_ptr<Peer> peer;
        const auto            up = [&] {
            _client->connect([](bool) {}, server.uri());
            peer = server.accept();
            return peer && run_until([&] { return !_client || _client->state() == qb::io::connection_state::ready; });
        };
        bool                      over = false; ///< of the ends a closed port decides: the last attempt was refused
        qb::io::async::task<bool> spent;
        switch (end) {
            case End::peer_closes:
            case End::disconnects:
            case End::times_out:
                ASSERT_TRUE(up());
                if constexpr (has_command_timeout)
                    if (end == End::times_out)
                        _client->set_command_timeout(20ms);
                submit(Told_by::in_flight);
                submit(Told_by::in_flight); // never told once the first has destroyed the client
                ASSERT_TRUE(peer->expect(2));
                if (end == End::peer_closes)
                    peer->sock.disconnect();
                else if (end == End::disconnects)
                    _client->disconnect();
                break;
            case End::refused:
            case End::abandoned:
                _client->connect(
                    [&over, verdict = tells(Told_by::verdict)](bool ok) {
                        over = true;
                        verdict(ok);
                    },
                    refusing);
                submit(Told_by::held);
                submit(Told_by::held);
                if (end == End::abandoned)
                    _client->disconnect();
                run_until_told([&] { return over || !_client; });
                break;
            case End::run_spent:
                _client->set_uri(refusing);
                spent = _client->connect_with_retry(
                    qb::redis::RetryPolicy{}.with_max_attempts(2).with_initial_delay(1ms).with_jitter(false).with_on_retry(
                        tells(Told_by::on_retry)));
                qb::io::async::coro_scheduler().spawn([](auto run, bool &over) -> qb::io::async::task<void> {
                    co_await std::move(run);
                    over = true;
                }(std::move(spent), over));
                ASSERT_TRUE(run_until([&] { return !_client || _client->state() == qb::io::connection_state::connecting; }));
                if (_client) {
                    submit(Told_by::held);
                    submit(Told_by::held);
                }
                run_until_told([&] { return over; });
                break;
            case End::held_too_long:
                if constexpr (has_command_timeout)
                    _client->set_command_timeout(20ms);
                _client->set_handshake([](auto &) -> qb::io::async::task<bool> {
                    co_await qb::io::async::sleep(200ms);
                    co_return true;
                });
                _client->connect([](bool) {}, server.uri());
                submit(Told_by::held);
                submit(Told_by::held);
                break;
            case End::handshake_refused:
                _client->set_handshake([this](auto &link) -> qb::io::async::task<bool> {
                    link.template command<std::string>(tells(Told_by::in_flight), "PING");
                    co_return false;
                });
                _client->connect(tells(Told_by::verdict), server.uri());
                submit(Told_by::held);
                break;
            case End::comes_up:
                _client->connect(tells(Told_by::verdict), server.uri());
                break;
        }
        EXPECT_TRUE(run_until([&] { return _client == nullptr; })) << "what was to destroy it was never told";
        run_until([] { return false; }, 5ms); // what the client left on the loop finds it gone
        EXPECT_EQ(_told, 1) << "told again by a client that is gone";
        _client.reset();
    }
};

using Tellers = ::testing::Types<Client, qb::redis::tcp::cb_consumer>;
TYPED_TEST_SUITE(DestroyedByWhatItTells, Tellers);

TYPED_TEST(DestroyedByWhatItTells, NothingReadsTheClientAfterwards) {
    // Whatever the client tells outside a read of its own link may destroy it: what it had left to tell is discarded with
    // it. (Read under AddressSanitizer: the assertions here only say that the callback ran, once.)
    struct Row {
        End                  end;
        std::vector<Told_by> tellers;
    };
    using enum Told_by;
    for (const Row &row : {
             Row{End::peer_closes, {in_flight, on_disconnected, on_down}},
             Row{End::disconnects, {in_flight, on_disconnected, on_down}},
             Row{End::times_out, {in_flight, on_disconnected, on_down}},
             Row{End::refused, {held, on_down, verdict}},
             Row{End::run_spent, {on_retry, held, on_down}},
             Row{End::abandoned, {held, on_down, verdict}},
             Row{End::held_too_long, {held}},
             Row{End::handshake_refused, {in_flight, held, on_down, verdict}},
             Row{End::comes_up, {on_connected, verdict}},
         })
        for (const Told_by by : row.tellers)
            if (this->has_command_timeout || (row.end != End::times_out && row.end != End::held_too_long))
                this->run(row.end, by);
}

// ---------------------------------------------------------------------------------------- QB-1284

// The connect timeout is the attempt's, and the wait for the old link's end is a part of the attempt. A handler that ends
// its link, connects and runs the loop past that deadline is told that its connect failed. With no bound on that wait it
// was never told: the handler waited for a link that waited for the handler.
TEST_F(LifecycleInReplyHandler, AConnectMadeInAReplyHandlerThatRunsTheLoopPastItsDeadlineIsToldSoUnderIt) {
    FakeRedis server;
    Client    client{server.uri()};
    auto      first = connect(client, server);
    ASSERT_TRUE(first);

    bool        connect_called = false, connected_again = true, called_under_the_handler = false;
    int         held_told = 0;
    std::string held_error;
    client.command<std::string>(
        [&](qb::redis::Reply<std::string> &&) {
            client.disconnect();
            client.connect(
                [&](bool ok) {
                    connected_again = ok;
                    connect_called  = true;
                },
                client.uri(), 200ms);
            client.command<std::string>(
                [&](qb::redis::Reply<std::string> &&r) {
                    ++held_told;
                    held_error = r.error();
                },
                "GET", "held");                                // connecting: held by the attempt
            run_until([&] { return connect_called; }, 2000ms); // the handler waits for its connect, the loop turns under it
            called_under_the_handler = connect_called;
        },
        "GET", "a");
    ASSERT_TRUE(first->expect(1));
    first->send(bulk("va"));

    ASSERT_TRUE(run_until([&] { return connect_called; }));
    EXPECT_TRUE(called_under_the_handler) << "the attempt's deadline did not end its wait for the old link's end";
    EXPECT_FALSE(connected_again);
    EXPECT_EQ(client.state(), qb::io::connection_state::down);
    EXPECT_EQ(client.down_reason(), qb::io::down_reason::peer);
    EXPECT_EQ(held_told, 1);
    EXPECT_EQ(held_error, "connect failed -- the attempt: connect timed out: the last link's teardown was not over at the attempt's deadline");
}

// The handshake has what the steps before it left of the attempt, not the whole again. The handler holds the old link for
// 300 ms of a connect of 400 ms, and the server never answers the AUTH of the new link: the connect is told before a mark
// set 600 ms after it was made. With a clock of its own the handshake ran to 700 ms.
TEST_F(LifecycleInReplyHandler, TheHandshakeHasWhatTheWaitForTheOldLinksEndLeftOfTheAttempt) {
    FakeRedis server;
    Client    client{server.uri()};
    auto      first = connect(client, server);
    ASSERT_TRUE(first);

    bool connect_called = false, connected_again = true, marked = false, marked_when_told = true;
    client.command<std::string>(
        [&](qb::redis::Reply<std::string> &&) {
            client.disconnect();
            client.with_auth("s3cret"); // the next link's handshake waits for an answer
            qb::io::async::coro_scheduler().spawn(mark_after(600ms, &marked));
            client.connect(
                [&](bool ok) {
                    connected_again  = ok;
                    marked_when_told = marked;
                    connect_called   = true;
                },
                client.uri(), 400ms);
            run_until([] { return false; }, 300ms); // the old link's end waits for this handler
        },
        "GET", "a");
    ASSERT_TRUE(first->expect(1));
    first->send(bulk("va"));

    ASSERT_TRUE(run_until([&] { return connect_called; }));
    EXPECT_FALSE(connected_again);
    EXPECT_FALSE(marked_when_told) << "the handshake was given the whole connect timeout again";
    ASSERT_TRUE(run_until([&] { return marked; })); // it writes to this frame
}

// An adoption has the client's own 3 s the same way, from setup_connection(): the wait for the old link's end is in them.
TEST_F(LifecycleInReplyHandler, ASetupConnectionMadeInAReplyHandlerThatRunsTheLoopPastItsDeadlineFailsUnderIt) {
    FakeRedis server;
    Client    client{server.uri()};
    auto      first = connect(client, server);
    ASSERT_TRUE(first);

    bool        adopted = false, down_under_the_handler = false;
    int         held_told = 0;
    std::string held_error;
    client.command<std::string>(
        [&](qb::redis::Reply<std::string> &&) {
            client.disconnect();
            qb::io::tcp::socket fresh;
            ASSERT_EQ(fresh.connect_v4("127.0.0.1", server.port), 0);
            adopted = client.setup_connection(server.uri(), std::move(fresh));
            client.command<std::string>(
                [&](qb::redis::Reply<std::string> &&r) {
                    ++held_told;
                    held_error = r.error();
                },
                "GET", "held");
            run_until([&] { return held_told != 0; }, 5000ms);
            down_under_the_handler = client.state() == qb::io::connection_state::down;
        },
        "GET", "a");
    ASSERT_TRUE(first->expect(1));
    first->send(bulk("va"));

    ASSERT_TRUE(run_until([&] { return held_told != 0; }));
    EXPECT_TRUE(adopted);
    EXPECT_TRUE(down_under_the_handler) << "the adoption's deadline did not end its wait for the old link's end";
    EXPECT_EQ(held_told, 1);
    EXPECT_EQ(held_error, "connect failed -- the attempt: connect timed out: the last link's teardown was not over at the attempt's deadline");
    EXPECT_EQ(client.state(), qb::io::connection_state::down);
}
