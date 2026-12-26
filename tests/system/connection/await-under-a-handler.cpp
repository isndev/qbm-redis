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
 * @file await-under-a-handler.cpp
 * @brief A call the client makes ends the link, asks for the next one, submits a command and waits for it: `await()`.
 *
 * System tier: loopback sockets and NO external redis daemon. The server is a thread of the test, since the wait under
 * test does not give the thread back.
 *
 * The old link's end is owed to a frame below that wait -- the read pass whose reply handler is running, or the teardown
 * whose failure callback or hook is -- and the next link waits for that end (lifecycle-in-reply-handler.cpp says why).
 * `await()` therefore ends the old link itself, then serves the next one from where it stands. Held here, for the client
 * and both consumers, for every way to ask for a link and for an endpoint that answers, refuses or stays silent:
 *   - the wait returns, the new link's verdict and the held command's outcome both told;
 *   - the old link's end is told once and first: what was in flight on it, then the hook, then the new link;
 *   - the new link lives on once the handler has returned, and answers;
 *   - a handler of the new link may do the same again;
 *   - in a deferred callback, a client that is down fails what it is asked, and the wait hears it (Huly QB-1326);
 *   - a client destroyed while a wait runs, or on any later pass, leaves nothing that reads it (run under ASan).
 */

#include <gtest/gtest.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include <qb/io/async.h>
#include <qb/io/async/coroutine.h>
#include <qb/io/tcp/listener.h>
#include <qb/io/tcp/socket.h>
#include <qbm/redis/redis.h>

using namespace std::chrono_literals;

namespace await_under_a_handler_test {

using Events = std::vector<std::string>;

/// A wait that never returns cannot fail by an assertion: past the bound the process says so, and ends.
class Watchdog {
    std::mutex              _lock;
    std::condition_variable _done;
    bool                    _over = false;
    std::thread             _thread;

public:
    explicit Watchdog(char const *what)
        : _thread([this, what] {
            std::unique_lock lock{_lock};
            if (_done.wait_for(lock, 60s, [this] { return _over; }))
                return;
            std::fprintf(stderr, "%s: await() has not returned after 60 s\n", what);
            std::_Exit(1);
        }) {}
    ~Watchdog() {
        {
            std::scoped_lock lock{_lock};
            _over = true;
        }
        _done.notify_one();
        _thread.join();
    }
};

/// How the server treats a connection.
enum class Manner {
    answers,  ///< every command, in order
    silent,   ///< none, the handshake's included
    hangs_up, ///< closes at the first command
    babbles,  ///< answers with octets that are no RESP
};

/// A Redis of a few verbs on a thread of its own.
class Server {
    qb::io::tcp::listener _listener;
    std::uint16_t         _port = 0;
    Manner                _manner;
    std::atomic<bool>     _stop{false};
    std::atomic<int>      _accepted{0};
    std::atomic<int>      _heard{0};
    std::thread           _thread;

    static std::string
    bulk(std::string const &s) {
        return "$" + std::to_string(s.size()) + "\r\n" + s + "\r\n";
    }

    /// The next whole command of `in`, removed; empty when there is none.
    static std::vector<std::string>
    next(std::string &in) {
        auto line = in.find("\r\n");
        if (line == std::string::npos)
            return {};
        const int                argc = std::stoi(in.substr(1, line - 1));
        std::size_t              at   = line + 2;
        std::vector<std::string> command;
        for (int i = 0; i < argc; ++i) {
            line = in.find("\r\n", at);
            if (line == std::string::npos)
                return {};
            const auto size = static_cast<std::size_t>(std::stoul(in.substr(at + 1, line - at - 1)));
            at              = line + 2;
            if (in.size() < at + size + 2)
                return {};
            command.push_back(in.substr(at, size));
            at += size + 2;
        }
        in.erase(0, at);
        return command;
    }

    static std::string
    answer(std::vector<std::string> const &command) {
        if (command[0] == "PING" && command.size() > 1)
            return bulk(command[1]);
        if (command[0] == "GET" || command[0] == "ECHO")
            return bulk(command[1]);
        return "+OK\r\n";
    }

    void
    run() {
        struct Peer {
            qb::io::tcp::socket sock;
            std::string         in;
            std::string         out;
            bool                over = false;
        };
        std::vector<std::unique_ptr<Peer>> peers;
        while (!_stop) {
            auto fresh = std::make_unique<Peer>();
            if (_listener.accept(fresh->sock) == qb::io::SocketStatus::Done) {
                fresh->sock.set_nonblocking(true);
                peers.push_back(std::move(fresh));
                ++_accepted;
            }
            for (auto &peer : peers) {
                char buffer[4096];
                for (int n; (n = peer->sock.read(buffer, sizeof buffer)) > 0;)
                    peer->in.append(buffer, static_cast<std::size_t>(n));
                for (auto command = next(peer->in); !command.empty(); command = next(peer->in)) {
                    ++_heard;
                    if (_manner == Manner::answers)
                        peer->out += answer(command);
                    else if (_manner == Manner::babbles)
                        peer->out += "@@@\r\n";
                    else if (_manner == Manner::hangs_up)
                        peer->over = true;
                }
                // The answers to one read leave in one write: the client reads them in one pass.
                if (const int n = peer->out.empty() ? 0 : peer->sock.write(peer->out.data(), peer->out.size()); n > 0)
                    peer->out.erase(0, static_cast<std::size_t>(n));
            }
            std::erase_if(peers, [](auto const &peer) { return peer->over; });
            std::this_thread::sleep_for(200us);
        }
    }

public:
    explicit Server(Manner manner)
        : _manner(manner) {
        EXPECT_EQ(_listener.listen_v4(0, "127.0.0.1"), qb::io::SocketStatus::Done);
        _listener.set_nonblocking(true);
        _port   = _listener.local_endpoint().port();
        _thread = std::thread([this] { run(); });
    }
    ~Server() {
        _stop = true;
        _thread.join();
    }
    [[nodiscard]] std::uint16_t
    port() const noexcept {
        return _port;
    }
    [[nodiscard]] int
    accepted() const noexcept {
        return _accepted;
    }
    /// The commands read, on every connection.
    [[nodiscard]] int
    heard() const noexcept {
        return _heard;
    }
};

qb::io::uri
uri_of(std::uint16_t port) {
    return qb::io::uri{"tcp://127.0.0.1:" + std::to_string(port)};
}

/// A port nothing listens on: bound, then released.
std::uint16_t
dead_port() {
    qb::io::tcp::listener probe;
    EXPECT_EQ(probe.listen_v4(0, "127.0.0.1"), qb::io::SocketStatus::Done);
    return probe.local_endpoint().port();
}

template <typename Pred>
bool
run_until(Pred &&pred, std::chrono::milliseconds timeout = 20000ms) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (!pred() && std::chrono::steady_clock::now() < deadline)
        qb::io::async::run(EVRUN_NOWAIT);
    return pred();
}

/// The next link's endpoint: a server of that manner, or none at all.
enum class Endpoint { answers, silent, hangs_up, babbles, refuses };
/// How the next link is asked for.
enum class Ask { connect, retry, setup };
/// The call the wait is made from.
enum class From {
    handler,    ///< the reply handler that disconnects
    handler_of, ///< the same, with two more replies in the same read
    failure,    ///< the failure callback of a command in flight on a link a handler ended
    hook,       ///< on_disconnected
};

template <typename Client>
struct Scene {
    Client        client;
    Events        told;
    Ask           ask      = Ask::connect;
    From          from     = From::handler;
    std::uint16_t next     = 0;
    int           depth    = 1;
    int           level    = 0;
    bool          returned = false;

    /// PING with a payload: the one command a client and a consumer both send, answered with its own text.
    template <typename Then>
    void
    send(std::string const &text, Then then) {
        client.ping(
            [this, text = text, then](auto &&reply) {
                told.push_back(text + (reply.ok() ? ":ok" : ":failed"));
                then();
            },
            text);
    }
    void
    send(std::string const &text) {
        send(text, [] {});
    }

    void
    watch() {
        client.on_connected([this] { told.push_back("up"); });
        client.on_disconnected([this](qb::io::down_reason cause) {
            told.push_back("lost:" + std::string{qb::io::down_reason_name(cause)});
            if (from == From::hook && level == 0)
                again();
        });
        client.on_down([this](qb::io::down_reason cause) { told.push_back("down:" + std::string{qb::io::down_reason_name(cause)}); });
    }

    void
    link(std::string const &n) {
        client.set_uri(uri_of(next));
        switch (ask) {
            case Ask::connect:
                client.connect([this, n = n](bool ok) { told.push_back("link" + n + (ok ? ":up" : ":no")); }, 500ms);
                break;
            case Ask::retry:
                qb::io::async::coro_scheduler().spawn([](Scene &self, std::string id) -> qb::io::async::task<void> {
                    const bool ok = co_await self.client.connect_with_retry(
                        qb::redis::RetryPolicy{}.with_max_attempts(2).with_initial_delay(1ms).with_connect_timeout(500ms).with_jitter(false));
                    self.told.push_back("link" + id + (ok ? ":up" : ":no"));
                }(*this, n));
                qb::io::async::run(EVRUN_NOWAIT); // the run begins at the scheduler's next drain: the command below is held by it
                break;
            case Ask::setup: {
                qb::io::tcp::socket socket;
                ASSERT_EQ(socket.connect_v4("127.0.0.1", next), 0);
                ASSERT_TRUE(client.setup_connection(uri_of(next), std::move(socket)));
                break;
            }
        }
    }

    /// What every case is about.
    void
    again() {
        const std::string n     = std::to_string(++level);
        const bool        first = level == 1;
        client.disconnect();
        link(n);
        send("held" + n, [this] {
            if (level < depth)
                again();
        });
        client.await();
        told.push_back("back" + n);
        if (first)
            returned = true;
    }
};

struct Row {
    Ask      ask;
    Endpoint endpoint;
    From     from  = From::handler;
    int      depth = 1;
};

std::string
name_of(Row const &row) {
    static constexpr char const *asks[]      = {"Connect", "Retry", "Setup"};
    static constexpr char const *endpoints[] = {"Answers", "Silent", "HangsUp", "Babbles", "Refuses"};
    static constexpr char const *froms[]     = {"Handler", "HandlerOfThree", "FailureCallback", "Hook"};
    return std::string{asks[static_cast<int>(row.ask)]} + endpoints[static_cast<int>(row.endpoint)] + froms[static_cast<int>(row.from)]
           + (row.depth > 1 ? "Depth" + std::to_string(row.depth) : "");
}

std::vector<Row>
rows() {
    std::vector<Row> all;
    for (const Ask ask : {Ask::connect, Ask::retry, Ask::setup}) {
        for (const Endpoint endpoint : {Endpoint::answers, Endpoint::silent, Endpoint::refuses})
            for (const From from : {From::handler, From::handler_of, From::failure, From::hook})
                if (ask != Ask::setup || endpoint != Endpoint::refuses) // an adopted socket is an opened one
                    all.push_back({ask, endpoint, from});
        all.push_back({ask, Endpoint::hangs_up});
        all.push_back({ask, Endpoint::babbles});
        all.push_back({ask, Endpoint::answers, From::handler, 2});
        all.push_back({ask, Endpoint::answers, From::handler, 3});
    }
    return all;
}

/// What the application is told, in order, from the first reply to the return of the first wait.
Events
expected(Row const &row) {
    Events told{"one:ok"};
    if (row.from != From::handler)
        told.insert(told.end(), {"two:failed", "three:failed"});
    const auto level = [&](std::string const &n, auto const &below) -> void {
        told.push_back("lost:user"); // the old link's end, before anything of the next one
        const auto link = [&](char const *verdict) {
            if (row.ask != Ask::setup)
                told.push_back("link" + n + verdict);
        };
        switch (row.endpoint) {
            case Endpoint::answers:
                told.push_back("up");
                link(":up");
                told.push_back("held" + n + ":ok");
                if (std::stoi(n) < row.depth)
                    below(std::to_string(std::stoi(n) + 1), below);
                break;
            case Endpoint::hangs_up:
            case Endpoint::babbles: {
                const std::string cause = row.endpoint == Endpoint::babbles ? "protocol" : "peer";
                told.push_back("up");
                link(":up");
                told.insert(told.end(), {"held" + n + ":failed", "lost:" + cause, "down:" + cause});
                break;
            }
            case Endpoint::silent: // the handshake never completes
            case Endpoint::refuses:
                told.insert(told.end(), {"held" + n + ":failed", row.ask == Ask::retry ? "down:retries_exhausted" : "down:peer"});
                link(":no");
                break;
        }
        told.push_back("back" + n);
    };
    level("1", level);
    return told;
}

class AwaitEndsTheOldLink : public ::testing::Test {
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

    /// Connect the scene's client to `port`; what that told is forgotten.
    template <typename Client>
    static void
    open(Scene<Client> &scene, std::uint16_t port) {
        bool up = false;
        scene.client.set_uri(uri_of(port));
        scene.client.connect([&up](bool ok) { up = ok; }, 5s);
        ASSERT_TRUE(run_until([&] { return up; }));
        scene.told.clear();
    }
};

class AwaitUnderAHandler
    : public AwaitEndsTheOldLink
    , public ::testing::WithParamInterface<Row> {
protected:
    template <typename Client>
    static void
    play(Row const &row) {
        const Watchdog bound{"AwaitUnderAHandler"};
        Server         first{Manner::answers};
        Server         second{row.endpoint == Endpoint::refuses ? Manner::silent : static_cast<Manner>(row.endpoint)};
        Scene<Client>  scene;
        scene.ask   = row.ask;
        scene.from  = row.from;
        scene.depth = row.depth;
        scene.next  = row.endpoint == Endpoint::refuses ? dead_port() : second.port();
        scene.watch();
        if (row.endpoint == Endpoint::silent)
            scene.client.with_select(1); // the handshake then has a step to wait for
        open(scene, first.port());

        // A command, and two more whose replies come in the same read: sent together, answered together.
        const auto end_then = [&](bool again) {
            if (again)
                scene.again();
            else
                scene.client.disconnect();
        };
        scene.send("one", [&] { end_then(row.from == From::handler || row.from == From::handler_of); });
        if (row.from != From::handler) {
            scene.send("two", [&] {
                if (row.from == From::failure)
                    scene.again();
            });
            scene.send("three");
        }
        ASSERT_TRUE(run_until([&] { return scene.returned; }));
        run_until([] { return false; }, 20ms); // anything still due is told, and must not be
        EXPECT_EQ(scene.told, expected(row));

        // The new link outlives the handler it came up under; a client left down fails what it is given.
        scene.told.clear();
        scene.send("late");
        ASSERT_TRUE(run_until([&] { return !scene.told.empty(); }));
        const bool ready = row.endpoint == Endpoint::answers;
        EXPECT_EQ(scene.told, Events{ready ? "late:ok" : "late:failed"});
        EXPECT_EQ(scene.client.state(), ready ? qb::io::connection_state::ready : qb::io::connection_state::down);
    }
};

} // namespace await_under_a_handler_test

using namespace await_under_a_handler_test;

INSTANTIATE_TEST_SUITE_P(Rows, AwaitUnderAHandler, ::testing::ValuesIn(rows()), [](auto const &info) { return name_of(info.param); });

TEST_P(AwaitUnderAHandler, OfAClientEndsTheOldLinkAndServesTheNext) {
    play<qb::redis::tcp::client>(GetParam());
}

TEST_P(AwaitUnderAHandler, OfACallbackConsumerEndsTheOldLinkAndServesTheNext) {
    play<qb::redis::tcp::cb_consumer>(GetParam());
}

TEST_P(AwaitUnderAHandler, OfACoroutineConsumerEndsTheOldLinkAndServesTheNext) {
    play<qb::redis::tcp::co_consumer>(GetParam());
}

TEST_F(AwaitEndsTheOldLink, AWaitForWhatWasInFlightOnTheEndedLinkReturnsOnceItHasFailed) {
    // No new link is asked for: what the wait waits for is what the handler's own disconnect() has yet to fail.
    const Watchdog                bound{"AWaitForWhatWasInFlight"};
    Server                        server{Manner::answers};
    Scene<qb::redis::tcp::client> scene;
    scene.watch();
    open(scene, server.port());
    scene.send("one", [&] {
        scene.client.disconnect();
        scene.client.await();
        scene.returned = true;
        scene.told.push_back("back");
    });
    scene.send("two");
    scene.send("three");
    ASSERT_TRUE(run_until([&] { return scene.returned; }));
    run_until([] { return false; }, 20ms);
    EXPECT_EQ(scene.told, (Events{"one:ok", "two:failed", "three:failed", "lost:user", "down:user", "back"}));
}

TEST_F(AwaitEndsTheOldLink, TheWaitIsBoundedByTheCommandTimeoutOnTheNextLinkToo) {
    // The next link comes up and never answers: the command's deadline drops it, under the handler, and the wait ends.
    const Watchdog                bound{"TheWaitIsBoundedByTheCommandTimeout"};
    Server                        first{Manner::answers}, mute{Manner::silent};
    Scene<qb::redis::tcp::client> scene;
    scene.next = mute.port();
    scene.watch();
    open(scene, first.port());
    scene.send("one", [&] {
        scene.client.set_command_timeout(100ms);
        scene.again();
    });
    ASSERT_TRUE(run_until([&] { return scene.returned; }));
    run_until([] { return false; }, 20ms);
    EXPECT_EQ(scene.told, (Events{"one:ok", "lost:user", "up", "link1:up", "held1:failed", "lost:peer", "down:peer", "back1"}));
}

TEST_F(AwaitEndsTheOldLink, AHandlerOfTheNextLinkThatWaitsIsNotHandedTheSameReplyAgain) {
    // The io never enters a link one of whose handlers is on the stack, and the wait that serves the next link does not
    // either: the reply being handed out is still at the front of what was read, and would answer the command behind it.
    // What a handler waits for on its own link, first or next, the command's deadline ends.
    const Watchdog                bound{"AHandlerOfTheNextLinkThatWaits"};
    Server                        first{Manner::answers}, second{Manner::answers};
    Scene<qb::redis::tcp::client> scene;
    scene.watch();
    open(scene, first.port());
    scene.send("one", [&] {
        scene.client.disconnect();
        scene.client.connect([](bool) {}, uri_of(second.port()), 5s);
        scene.send("held", [&] {
            scene.client.set_command_timeout(100ms);
            scene.send("inner");
            scene.client.await();
            scene.told.push_back("back from the inner wait");
        });
        scene.send("behind");
        scene.client.await();
        scene.told.push_back("back");
        scene.returned = true;
    });
    ASSERT_TRUE(run_until([&] { return scene.returned; }));
    run_until([] { return false; }, 20ms);
    EXPECT_EQ(scene.told, (Events{
                              "one:ok", "lost:user", "up", "held:ok", "behind:failed", "inner:failed", "lost:peer", "down:peer",
                              "back from the inner wait", "back"
                          }));
}

TEST_F(AwaitEndsTheOldLink, WhatTheHandlerQueuedBeforeItsDisconnectLeavesAsWithoutTheWait) {
    const Watchdog bound{"WhatTheHandlerQueued"};
    for (const bool waits : {false, true}) {
        Server                        first{Manner::answers}, second{Manner::answers};
        Scene<qb::redis::tcp::client> scene;
        scene.next = second.port();
        open(scene, first.port());
        scene.send("one", [&] {
            scene.send("last");
            scene.client.disconnect();
            scene.link("1");
            scene.send("held");
            if (waits)
                scene.client.await();
        });
        ASSERT_TRUE(run_until([&] { return scene.told.size() == 4; }));
        EXPECT_EQ(scene.told, (Events{"one:ok", "last:failed", "link1:up", "held:ok"})) << waits;
        EXPECT_TRUE(run_until([&] { return first.heard() == 2; })) << "the first server never heard the last command, waits: " << waits;
    }
}

TEST_F(AwaitEndsTheOldLink, AReconnectionRunBringsTheNextLinkUpUnderTheHookThatWaitsForIt) {
    // The peer closes and a policy is armed: the hook submits a command, held for the run its own return would start.
    const Watchdog                bound{"AReconnectionRunBringsTheNextLinkUp"};
    Server                        closes{Manner::hangs_up}, answers{Manner::answers};
    Scene<qb::redis::tcp::client> scene;
    scene.client.on_connected([&] { scene.told.push_back("up"); });
    scene.client.on_disconnected([&](qb::io::down_reason cause) {
        scene.told.push_back("lost:" + std::string{qb::io::down_reason_name(cause)});
        scene.client.set_uri(uri_of(answers.port()));
        scene.send("held");
        scene.client.await();
        scene.told.push_back("back");
        scene.returned = true;
    });
    scene.client.enable_auto_reconnect(qb::redis::RetryPolicy{}.with_initial_delay(1ms).with_jitter(false));
    open(scene, closes.port());
    scene.send("one");
    ASSERT_TRUE(run_until([&] { return scene.returned; }));
    run_until([] { return false; }, 20ms);
    EXPECT_EQ(scene.told, (Events{"one:failed", "lost:peer", "up", "held:ok", "back"}));
    EXPECT_EQ(scene.client.state(), qb::io::connection_state::ready);
}

TEST_F(AwaitEndsTheOldLink, WhatOneReadOrOneWriteCannotTakeCrossesTheNextLinkWhole) {
    // 3 MiB each way, past what a socket takes at once and past one read: the pass reads and writes until it is done, and
    // the bytes still queued when the handler returns are the io's to write.
    const Watchdog                bound{"WhatOneReadOrOneWriteCannotTake"};
    Server                        first{Manner::answers}, second{Manner::answers};
    Scene<qb::redis::tcp::client> scene;
    const std::string             large(3u << 20, 'x');
    std::size_t                   under = 0, after = 0;
    open(scene, first.port());
    scene.send("one", [&] {
        scene.client.disconnect();
        scene.client.connect([](bool) {}, uri_of(second.port()), 5s);
        scene.client.ping([&](auto &&reply) { under = reply.ok() ? reply.result().size() : 0; }, large);
        scene.client.await();
        scene.client.ping([&](auto &&reply) { after = reply.ok() ? reply.result().size() : 0; }, large); // sent by the io
        scene.returned = true;
    });
    ASSERT_TRUE(run_until([&] { return scene.returned; }));
    EXPECT_EQ(under, large.size());
    ASSERT_TRUE(run_until([&] { return after != 0; }));
    EXPECT_EQ(after, large.size());
}

TEST_F(AwaitEndsTheOldLink, WhatAWaitReadsAndWritesItselfIsCountedAsWhatTheLoopDoes) {
    // One exchange, its second link served by the loop, then by the wait: the counters are the client's, whoever reads.
    const Watchdog bound{"WhatAWaitReadsAndWrites"};
    struct Counts {
        std::size_t read = 0, written = 0, messages = 0;
    } counts[2];
    for (const bool waits : {false, true}) {
        Server                        first{Manner::answers}, second{Manner::answers};
        Scene<qb::redis::tcp::client> scene;
        scene.next = second.port();
        open(scene, first.port());
        scene.send("one", [&] {
            scene.client.disconnect();
            scene.link("1");
            scene.send("held");
            if (waits)
                scene.client.await();
        });
        ASSERT_TRUE(run_until([&] { return scene.told.size() == 3; }));
        run_until([] { return false; }, 5ms); // the io counts a message once its handler has returned
        EXPECT_EQ(scene.told, (Events{"one:ok", "link1:up", "held:ok"})) << waits;
        counts[waits] = {scene.client.bytes_read(), scene.client.bytes_written(), scene.client.messages_processed()};
    }
    EXPECT_EQ(counts[0].read, std::string("$3\r\none\r\n$4\r\nheld\r\n").size());
    EXPECT_EQ(counts[1].read, counts[0].read);
    EXPECT_EQ(counts[1].written, counts[0].written);
    EXPECT_EQ(counts[1].messages, counts[0].messages);
}

TEST_F(AwaitEndsTheOldLink, AWaitMadeByTheMessageCallbackOfAConsumerIsServedToo) {
    // A published message's callback is a handler of the link as a reply's is: the rest of its read is dropped.
    const Watchdog                     bound{"AWaitMadeByTheMessageCallback"};
    Server                             second{Manner::answers};
    qb::io::tcp::listener              listener;
    qb::io::tcp::socket                peer;
    Scene<qb::redis::tcp::cb_consumer> scene;
    scene.next = second.port();
    scene.watch();
    scene.client.on_message([&](qb::redis::message &&m) {
        scene.told.push_back(m.is_gap() ? "gap" : "message:" + m.payload);
        if (scene.level == 0 && !m.is_gap())
            scene.again();
    });
    ASSERT_EQ(listener.listen_v4(0, "127.0.0.1"), qb::io::SocketStatus::Done);
    listener.set_nonblocking(true);
    bool up = false, accepted = false;
    scene.client.connect([&](bool ok) { up = ok; }, uri_of(listener.local_endpoint().port()), 5s);
    ASSERT_TRUE(run_until([&] { return accepted || (accepted = listener.accept(peer) == qb::io::SocketStatus::Done); }));
    ASSERT_TRUE(run_until([&] { return up; }));
    scene.told.clear();
    const std::string two = ">3\r\n$7\r\nmessage\r\n$1\r\nc\r\n$1\r\na\r\n>3\r\n$7\r\nmessage\r\n$1\r\nc\r\n$1\r\nb\r\n";
    ASSERT_EQ(peer.write(two.data(), two.size()), static_cast<int>(two.size()));
    ASSERT_TRUE(run_until([&] { return scene.returned; }));
    run_until([] { return false; }, 20ms);
    EXPECT_EQ(scene.told, (Events{"message:a", "lost:user", "gap", "up", "link1:up", "held1:ok", "back1"}));
}

TEST_F(AwaitEndsTheOldLink, AClientDestroyedOnAnyPassOfAWaitLeavesNothingThatReadsIt) {
    // Destroyed by a deferred callback of the pass, with the wait on the stack: at every pass from the first until the wait
    // returns by itself. A wait made under one of the client's own handlers is another matter: that handler's own frames are
    // the io's, and a client is not destroyed there. A pass lasts 100 us here, so that few of them wait for the server, and
    // past 64 of them the count doubles: how long the server's thread takes to answer is the machine's to say.
    const Watchdog bound{"AClientDestroyedOnAnyPass"};
    Server         first{Manner::answers}, second{Manner::answers};
    bool           outlived = false;
    for (int pass = 0; !outlived; pass = pass < 64 ? pass + 1 : pass * 2) {
        auto scene = std::make_unique<Scene<qb::redis::tcp::client>>();
        open(*scene, first.port());
        auto alive = std::make_shared<bool>(true);
        auto after = std::make_shared<std::function<void(int)>>();
        *after     = [&scene, alive, after = std::weak_ptr{after}](int left) {
            if (!*alive)
                return;
            if (left == 0) {
                scene.reset();
                return;
            }
            std::this_thread::sleep_for(100us);
            if (auto self = after.lock())
                qb::io::async::defer([self, left] { (*self)(left - 1); });
        };
        qb::io::async::defer([after, pass] { (*after)(pass); });
        auto &client = scene->client;
        client.ping([](auto &&) {}, "in flight");
        client.disconnect();
        client.connect([](bool) {}, uri_of(second.port()), 5s);
        client.ping([](auto &&) {}, "held");
        client.await();
        outlived = scene != nullptr;
        *alive   = false;
        run_until([] { return false; }, 1ms); // what the client left on the loop finds it gone
    }
}

TEST_F(AwaitEndsTheOldLink, AClientDestroyedOnAnyPassAfterTheHandlerThatWaitedLeavesNothingThatReadsIt) {
    const Watchdog bound{"AClientDestroyedAfterTheHandler"};
    Server         first{Manner::answers}, second{Manner::answers};
    for (const From from : {From::handler, From::failure, From::hook})
        for (int pass = 0; pass < 12; ++pass) {
            SCOPED_TRACE(pass);
            auto scene  = std::make_unique<Scene<qb::redis::tcp::client>>();
            scene->from = from;
            scene->next = second.port();
            scene->watch();
            open(*scene, first.port());
            scene->send("one", [&] {
                if (from == From::handler)
                    scene->again();
                else
                    scene->client.disconnect();
            });
            scene->send("two", [&] {
                if (from == From::failure)
                    scene->again();
            });
            ASSERT_TRUE(run_until([&] { return scene->returned; }));
            scene->client.ping([](auto &&) {}, "in flight when the client goes");
            for (int i = 0; i < pass; ++i)
                qb::io::async::run(EVRUN_NOWAIT);
            scene.reset();
            run_until([] { return false; }, 2ms);
        }
}

TEST_F(AwaitEndsTheOldLink, AWaitInADeferredCallbackHearsAFailureThatIsDeferredToo) {
    // A client with no link fails a command through defer(): the loop turned by await() runs it, inside a deferred callback.
    const Watchdog         bound{"AWaitInADeferredCallback"};
    qb::redis::tcp::client client;
    int                    failures = 0;
    bool                   returned = false;
    qb::io::async::defer([&] {
        client.ping([&failures](auto &&reply) { failures += !reply.ok(); });
        client.await();
        returned = true;
    });
    ASSERT_TRUE(run_until([&] { return returned; }));
    EXPECT_EQ(failures, 1);
}

/// The callbacks told while a wait runs, each of which may destroy the client. (A reply handler may not: the read pass
/// below it is the client's own.)
enum class Place { failure, hook, connected, verdict, held, down };

TEST_F(AwaitEndsTheOldLink, AClientDestroyedByACallbackOfAWaitLeavesNothingThatReadsIt) {
    const Watchdog bound{"AClientDestroyedByACallback"};
    Server         first{Manner::answers}, second{Manner::answers};
    const auto     nowhere = dead_port();
    for (const Place place : {Place::failure, Place::hook, Place::connected, Place::verdict, Place::held, Place::down}) {
        SCOPED_TRACE(static_cast<int>(place));
        const bool refused = place == Place::held || place == Place::down;
        const auto port    = refused ? nowhere : second.port();
        auto       client  = std::make_unique<qb::redis::tcp::client>();
        bool       up = false, waited = false;
        client->connect([&](bool ok) { up = ok; }, uri_of(first.port()), 5s);
        ASSERT_TRUE(run_until([&] { return up; }));

        const auto told = [&client, place](Place here) {
            if (here == place)
                client.reset();
        };
        client->on_disconnected([&](qb::io::down_reason) { told(Place::hook); });
        client->on_connected([&] { told(Place::connected); });
        client->on_down([&](qb::io::down_reason) { told(Place::down); });
        client->ping(
            [&](auto &&) {
                client->connect([&](bool) { told(Place::verdict); }, uri_of(port), 5s);
                client->ping([&](auto &&) { told(Place::held); }, "held");
                client->await();
                waited = true;
            },
            "waits");
        client->ping([&](auto &&) { told(Place::failure); }, "fails under the wait");
        client->disconnect(); // tells the loss from here: no dispatch of the client is on the stack
        EXPECT_TRUE(waited);
        EXPECT_EQ(client, nullptr) << "that callback never ran, or not while the wait did";
        run_until([] { return false; }, 5ms); // what the client left on the loop finds it gone
    }
}
