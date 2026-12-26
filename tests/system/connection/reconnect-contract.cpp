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
 * @file reconnect-contract.cpp
 * @brief The client's side of the reconnect contract (`qb/io/reconnect.h`, Huly QB-126a): R1-R4 and R8.
 *
 * System tier: in-process plumbing over a loopback socket, NO external redis daemon. The test IS the
 * server: it accepts the client's connections, reads every command off the wire and answers what each case
 * scripts -- so ORDER is observed on the wire, not inferred from a reply, and a refusal is whatever the case
 * writes back.
 *
 * What is proved, each case failing on the code before 126a (or, for the API the contract adds, written
 * against it):
 *   - R1: an explicit disconnect() is terminal even with a reconnection policy armed; a peer drop with one
 *     armed reconnects; the command watchdog's own drop stays recoverable;
 *   - R2: connect() resolves only once the handshake ran (AUTH / HELLO 3 / SELECT / the hook), on the first
 *     connection too; work submitted meanwhile is HELD and leaves after the handshake, never ahead of AUTH;
 *     the hook writes through a handle no other coroutine can use, and a leaked handle fails with
 *     "handshake over";
 *   - R3: a handshake the server refuses (WRONGPASS) is terminal, down with handshake_refused; a transient
 *     refusal (LOADING), a link lost during the handshake and a handshake past its deadline are one more
 *     attempt;
 *   - R4: nothing waits for ever -- held work fails at the terminal state with its reason (a spent run's naming how
 *     its last attempt ended, a failed connect()'s or setup_connection()'s how its one attempt ended -- nothing
 *     answering, a transient refusal, the link gone under the handshake, the deadline --, a ready session's loss
 *     "disconnected" whatever an earlier attempt said, Huly QB-1283), or at the command
 *     timeout; work submitted when no run is armed fails at once;
 *   - R8: state() walks idle -> connecting -> handshaking -> ready -> reconnecting -> ... -> down, and
 *     on_connected / on_disconnected strictly alternate, on_down closing the sequence;
 *   - QB-1000 (the redis part): connect_awaiter is neither copyable nor movable;
 *   - QB-1284: the connect timeout is one clock an attempt -- each attempt of a run has the whole of it, and a policy
 *     that gives zero or less takes the client's own 3 s;
 *   - QB-1284: every connect form answers `true` on a client that is already ready, and starts nothing; one given an
 *     address answers `true` only when it is the session's own, and changes nothing of the client before its attempt
 *     begins;
 *   - QB-1308: each await of a connect answers of the client as it is then, and dials the address it was given; one made
 *     while an attempt is in progress stays refused until an await finds the client ready. `true` is told of a session
 *     that is there when it is told, and whose link has not been dropped;
 *   - QB-1284: a named connect awaiter says why it answered `false` -- `error()`, the transport's own when the transport
 *     failed, and `message()`, the words the work it held fails with, or why the call was refused at once;
 *   - QB-1284: `enable_auto_reconnect()` has the type it has in 3.3.0: it throws nothing.
 */

#include <gtest/gtest.h>
#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <type_traits>
#include <vector>
#include <qb/io/async.h>
#include <qb/io/async/coroutine.h>
#include <qb/io/tcp/listener.h>
#include <qb/io/tcp/socket.h>
#include <qbm/redis/redis.h>

using namespace std::chrono_literals;

namespace reconnect_contract_test {

using Client  = qb::redis::tcp::client;
using Command = std::vector<std::string>;
using Events  = std::vector<std::string>;

static_assert(!std::is_copy_constructible_v<Client::connect_awaiter> && !std::is_move_constructible_v<Client::connect_awaiter>,
              "a connect awaiter's completion is its own: a copy would settle the original's (QB-1000)");
static_assert(!std::is_copy_assignable_v<Client::connect_awaiter> && !std::is_move_assignable_v<Client::connect_awaiter>);

/// The type `enable_auto_reconnect()` has in 3.3.0: a program that keeps a pointer to it as a function that throws nothing.
template <typename C>
concept arms_as_in_330 = requires { static_cast<void (C::*)(qb::redis::RetryPolicy) noexcept>(&C::enable_auto_reconnect); };

/// Pump the loop -- watchers and ready coroutines -- until `pred()` holds or `timeout` elapses.
template <typename Pred>
bool
run_until(Pred &&pred, std::chrono::milliseconds timeout = 3000ms) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (!pred() && std::chrono::steady_clock::now() < deadline)
        qb::io::async::run(EVRUN_NOWAIT);
    return pred();
}

/// Pump the loop for `d` (a settle: the bytes written so far cross, ready coroutines run).
void
settle(std::chrono::milliseconds d) {
    run_until([] { return false; }, d);
}

/// The server end of one of the client's connections: reads whole RESP commands, writes raw replies.
struct Peer {
    qb::io::tcp::socket sock;
    std::string         buffer;

    /// Parse every complete `*N` command buffered so far.
    std::vector<Command>
    parse() {
        std::vector<Command> out;
        for (;;) {
            std::size_t pos = 0;
            if (buffer.empty() || buffer[0] != '*')
                return out;
            auto line_end = buffer.find("\r\n", pos);
            if (line_end == std::string::npos)
                return out;
            const int argc = std::stoi(buffer.substr(1, line_end - 1));
            pos            = line_end + 2;
            Command cmd;
            bool    complete = true;
            for (int i = 0; i < argc; ++i) {
                line_end = buffer.find("\r\n", pos);
                if (line_end == std::string::npos) {
                    complete = false;
                    break;
                }
                const auto len = static_cast<std::size_t>(std::stoul(buffer.substr(pos + 1, line_end - pos - 1)));
                pos            = line_end + 2;
                if (buffer.size() < pos + len + 2) {
                    complete = false;
                    break;
                }
                cmd.push_back(buffer.substr(pos, len));
                pos += len + 2;
            }
            if (!complete)
                return out;
            buffer.erase(0, pos);
            out.push_back(std::move(cmd));
        }
    }

    /// Read what arrived, without blocking.
    void
    pull() {
        char buf[4096];
        for (int r; (r = sock.read(buf, sizeof(buf))) > 0;)
            buffer.append(buf, static_cast<std::size_t>(r));
    }

    /// Pump the client's loop until `n` commands arrived (or the deadline); returns those read.
    std::vector<Command>
    expect(std::size_t n, std::chrono::milliseconds timeout = 3000ms) {
        std::vector<Command> got;
        run_until(
            [&] {
                pull();
                for (auto &c : parse())
                    got.push_back(std::move(c));
                return got.size() >= n;
            },
            timeout);
        return got;
    }

    void
    send(std::string const &raw) {
        ASSERT_EQ(sock.write(raw.data(), raw.size()), static_cast<int>(raw.size()));
    }
};

/// The server: a non-blocking loopback listener; each accepted socket is one of the client's connections.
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
    /// The next connection the client opens, pumping the loop while it comes (nullptr past the deadline).
    std::unique_ptr<Peer>
    accept(std::chrono::milliseconds timeout = 3000ms) {
        auto peer     = std::make_unique<Peer>();
        bool accepted = false; // run_until re-evaluates its predicate: accept once, then remember it
        if (!run_until([&] { return accepted || (accepted = listener.accept(peer->sock) == qb::io::SocketStatus::Done); }, timeout))
            return nullptr;
        peer->sock.set_nonblocking(true);
        return peer;
    }
    /// Whether a connection is waiting in the backlog right now (after `settle_for` of loop passes).
    bool
    has_pending_connection(std::chrono::milliseconds settle_for) {
        settle(settle_for);
        qb::io::tcp::socket probe;
        return listener.accept(probe) == qb::io::SocketStatus::Done;
    }
};

/// An endpoint nothing listens on: a port bound, then released (its listener destroyed).
qb::io::uri
dead_uri() {
    std::uint16_t port = 0;
    {
        qb::io::tcp::listener probe;
        EXPECT_EQ(probe.listen_v4(0, "127.0.0.1"), qb::io::SocketStatus::Done);
        port = probe.local_endpoint().port();
    }
    return qb::io::uri{"tcp://127.0.0.1:" + std::to_string(port)};
}

std::string
bulk(std::string const &s) {
    return "$" + std::to_string(s.size()) + "\r\n" + s + "\r\n";
}

const std::string kOk = "+OK\r\n";

/// Records the R8 notifications in order.
struct Journal {
    std::vector<std::string> events;
    void
    watch(Client &client) {
        client.on_connected([this] { events.push_back("connected"); });
        client.on_disconnected(
            [this](qb::io::down_reason r) { events.push_back(std::string{"disconnected:"} + std::string{qb::io::down_reason_name(r)}); });
        client.on_down([this](qb::io::down_reason r) { events.push_back(std::string{"down:"} + std::string{qb::io::down_reason_name(r)}); });
    }
};

/// connect(to) made on a client that is idle or down, and awaited in a later statement: what the client's address read in
/// between, and the answer.
qb::io::async::task<void>
connect_later(Client *client, qb::io::uri to, std::string *address_meanwhile, std::optional<bool> *answer) {
    auto connecting    = client->connect(std::move(to));
    *address_meanwhile = std::string{client->uri().source()};
    *answer            = co_await connecting;
}

/// connect(to) made while the client connects, and awaited once that attempt has failed.
qb::io::async::task<void>
connect_once_down(Client *client, qb::io::uri to, std::optional<bool> *answer) {
    auto connecting = client->connect(std::move(to));
    while (client->state() != qb::io::connection_state::down)
        co_await qb::io::async::sleep(5ms);
    *answer = co_await connecting;
}

/// What a connect() awaited by its name answered, and why.
struct Why {
    std::optional<bool> ok;
    std::error_code     error;
    std::string         message;
};

/// `auto connecting = client.connect(...); if (!co_await connecting) log(connecting.message());`
template <typename... Args>
qb::io::async::task<void>
connect_and_ask(Client *client, Why *why, Args... args) {
    auto       connecting = client->connect(std::move(args)...);
    const bool ok         = co_await connecting;
    why->error            = connecting.error();
    why->message          = connecting.message();
    why->ok               = ok;
}

/// The clients of the module that connect, each made for `uri`.
template <typename C>
std::unique_ptr<C>
make_client(qb::io::uri uri) {
    if constexpr (std::is_same_v<C, qb::redis::tcp::cb_consumer>)
        return std::make_unique<C>(std::move(uri), [](auto &&) {});
    else
        return std::make_unique<C>(std::move(uri));
}

/// What the awaits of one connect(), awaited by its name, answered in turn, and why.
struct Answers {
    std::vector<bool>        ok;
    std::vector<std::string> why;

    template <typename Awaiter>
    void
    add(Awaiter const &connecting, bool const answer) {
        ok.push_back(answer);
        why.push_back(connecting.message());
    }
};

/// `auto connecting = client.connect(to); while (!co_await connecting) ...;`, twice at most.
template <typename C>
qb::io::async::task<void>
connect_twice_at_most(C *client, qb::io::uri to, Answers *answers) {
    auto connecting = client->connect(std::move(to));
    while (answers->ok.size() < 2 && (answers->ok.empty() || !answers->ok.back())) {
        const bool ok = co_await connecting;
        answers->add(connecting, ok);
    }
}

/// connect(to) made on an idle client, awaited while another attempt is in progress, and again once that one has failed.
template <typename C>
qb::io::async::task<void>
connect_behind_another(C *client, qb::io::uri to, Answers *answers) {
    auto connecting = client->connect(std::move(to));
    client->connect([](bool) {}, 200ms);
    bool ok = co_await connecting;
    answers->add(connecting, ok);
    while (client->state() != qb::io::connection_state::down)
        co_await qb::io::async::sleep(5ms);
    ok = co_await connecting;
    answers->add(connecting, ok);
}

/// Three connects given an address, made on an idle client and awaited in turn: two to `to`, one to `elsewhere`.
template <typename C>
qb::io::async::task<void>
connect_three_at_once(C *client, qb::io::uri to, qb::io::uri elsewhere, Answers *answers) {
    auto first = client->connect(to), second = client->connect(to), other = client->connect(std::move(elsewhere));
    bool ok = co_await first;
    answers->add(first, ok);
    ok = co_await second;
    answers->add(second, ok);
    ok = co_await other;
    answers->add(other, ok);
}

/// connect(to) made while the client connects, and awaited once it is ready.
template <typename C>
qb::io::async::task<void>
connect_once_ready(C *client, qb::io::uri to, Answers *answers) {
    auto connecting = client->connect(std::move(to));
    while (client->state() != qb::io::connection_state::ready)
        co_await qb::io::async::sleep(5ms);
    const bool ok = co_await connecting;
    answers->add(connecting, ok);
}

/// connect(), awaited until it has failed, then again once another connect has made the client ready.
template <typename C>
qb::io::async::task<void>
connect_again_once_ready(C *client, Answers *answers) {
    auto connecting = client->connect();
    bool ok         = co_await connecting;
    answers->add(connecting, ok);
    while (client->state() != qb::io::connection_state::ready)
        co_await qb::io::async::sleep(5ms);
    ok = co_await connecting;
    answers->add(connecting, ok);
}

/// connect(to) made on a ready client, and awaited once `ended()` holds.
template <typename C>
qb::io::async::task<void>
connect_after(C *client, qb::io::uri to, std::function<bool()> ended, Answers *answers) {
    auto connecting = client->connect(std::move(to));
    while (!ended())
        co_await qb::io::async::sleep(1ms);
    const bool ok = co_await connecting;
    answers->add(connecting, ok);
}

/// A callback command whose outcome the case reads back.
struct Outcome {
    int         calls = 0;
    bool        ok    = false;
    std::string value;
    std::string error;
    auto
    sink() {
        return [this](qb::redis::Reply<std::string> &&r) {
            ++calls;
            ok = r.ok();
            if (r.ok())
                value = r.result();
            else
                error = r.error();
        };
    }
};

class ReconnectContract : public ::testing::Test {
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

    /// connect() through the callback form; returns where the verdict lands.
    static std::shared_ptr<std::optional<bool>>
    start_connect(Client &client, qb::duration timeout = 3s) {
        auto verdict = std::make_shared<std::optional<bool>>();
        client.connect([verdict](bool ok) { *verdict = ok; }, client.uri(), timeout);
        return verdict;
    }
};

/// What a connect() answers is one contract for the client and the two consumers.
template <typename C>
class ConnectOfEachClient : public ReconnectContract {
protected:
    /// The client connected to `server`; null when it is not.
    static std::unique_ptr<Peer>
    connected(C &client, FakeRedis &server) {
        client.connect([](bool) {});
        auto peer = server.accept();
        return peer && run_until([&] { return client.is_connected(); }) ? std::move(peer) : nullptr;
    }
};
using EachClient = ::testing::Types<Client, qb::redis::tcp::cb_consumer, qb::redis::tcp::co_consumer>;
TYPED_TEST_SUITE(ConnectOfEachClient, EachClient);

} // namespace reconnect_contract_test

using namespace reconnect_contract_test;

// ---------------------------------------------------------------------------------------------- R2

TEST_F(ReconnectContract, ConnectResolvesOnlyOnceTheHandshakeRan) {
    FakeRedis server;
    Client    client{server.uri()};
    Journal   journal;
    journal.watch(client);
    client.with_auth("app", "s3cret").with_select(2);
    EXPECT_EQ(client.state(), qb::io::connection_state::idle);

    auto verdict = start_connect(client);
    EXPECT_EQ(client.state(), qb::io::connection_state::connecting);
    auto peer = server.accept();
    ASSERT_TRUE(peer);
    auto first = peer->expect(1);
    ASSERT_EQ(first.size(), 1u);
    EXPECT_EQ(first[0], (Command{"AUTH", "app", "s3cret"})) << "the handshake writes first, on the first connection too";
    EXPECT_EQ(client.state(), qb::io::connection_state::handshaking);
    EXPECT_FALSE(client.is_connected()) << "is_connected() means ready, and the handshake has not answered";
    EXPECT_FALSE(verdict->has_value()) << "connect() must not resolve before the handshake";

    peer->send(kOk);
    auto second = peer->expect(1);
    ASSERT_EQ(second.size(), 1u);
    EXPECT_EQ(second[0], (Command{"SELECT", "2"}));
    EXPECT_FALSE(verdict->has_value());
    peer->send(kOk);
    ASSERT_TRUE(run_until([&] { return verdict->has_value(); }));
    EXPECT_TRUE(**verdict);
    EXPECT_EQ(client.state(), qb::io::connection_state::ready);
    EXPECT_TRUE(client.is_connected());
    EXPECT_EQ(journal.events, (std::vector<std::string>{"connected"}));
}

TEST_F(ReconnectContract, Resp3CarriesTheCredentialsInHello) {
    FakeRedis server;
    Client    client{server.uri()};
    client.with_resp3().with_auth("s3cret");
    auto verdict = start_connect(client);
    auto peer    = server.accept();
    ASSERT_TRUE(peer);
    auto hello = peer->expect(1);
    ASSERT_EQ(hello.size(), 1u);
    EXPECT_EQ(hello[0], (Command{"HELLO", "3", "AUTH", "default", "s3cret"}));
    peer->send("%1\r\n" + bulk("server") + bulk("redis"));
    ASSERT_TRUE(run_until([&] { return verdict->has_value(); }));
    EXPECT_TRUE(**verdict);
}

TEST_F(ReconnectContract, WorkSubmittedBeforeReadyIsHeldBehindTheHandshake) {
    FakeRedis server;
    Client    client{server.uri()};
    client.with_auth("s3cret");
    auto    verdict = start_connect(client);
    Outcome held;
    client.command<std::string>(held.sink(), "ECHO", "held"); // connecting: held
    EXPECT_EQ(client.pending_reply_count(), 1u) << "a held command awaits its reply too";

    auto peer = server.accept();
    ASSERT_TRUE(peer);
    auto first = peer->expect(1);
    ASSERT_EQ(first.size(), 1u);
    EXPECT_EQ(first[0], (Command{"AUTH", "s3cret"}));
    // Nothing else may cross before AUTH is answered: the held ECHO waits behind the handshake.
    EXPECT_TRUE(peer->expect(1, 150ms).empty()) << "a held command left ahead of the handshake's answer";

    peer->send(kOk);
    auto after = peer->expect(1);
    ASSERT_EQ(after.size(), 1u);
    EXPECT_EQ(after[0], (Command{"ECHO", "held"}));
    peer->send(bulk("held"));
    ASSERT_TRUE(run_until([&] { return held.calls == 1; }));
    EXPECT_TRUE(held.ok);
    EXPECT_EQ(held.value, "held");
    EXPECT_TRUE(verdict->value_or(false));
}

TEST_F(ReconnectContract, TheHookWritesThroughItsOwnHandleAndALeakedHandleFails) {
    FakeRedis server;
    Client    client{server.uri()};

    std::optional<Client::handshake_client> leaked;
    bool                                    hook_ran = false;
    client.set_handshake([&](Client::handshake_client &hs) -> qb::io::async::task<bool> {
        hook_ran = true;
        leaked.emplace(hs); // a copy kept past the hook: it must not write once the hook is over
        auto r = co_await hs.command<std::string>("CLIENT", "SETNAME", "lot-r");
        co_return r.ok();
    });

    auto verdict = start_connect(client);
    auto peer    = server.accept();
    ASSERT_TRUE(peer);
    auto setname = peer->expect(1);
    ASSERT_EQ(setname.size(), 1u);
    EXPECT_EQ(setname[0], (Command{"CLIENT", "SETNAME", "lot-r"})) << "the hook runs on the first connection too";

    // While the hook is suspended, another coroutine's command is held: it does not slip past the gate.
    Outcome other;
    client.command<std::string>(other.sink(), "PING");
    EXPECT_TRUE(peer->expect(1, 150ms).empty()) << "a command slipped past the gate while the hook was suspended";

    peer->send(kOk);
    auto ping = peer->expect(1);
    ASSERT_EQ(ping.size(), 1u);
    EXPECT_EQ(ping[0], (Command{"PING"}));
    peer->send("+PONG\r\n");
    ASSERT_TRUE(run_until([&] { return other.calls == 1 && verdict->has_value(); }));
    EXPECT_TRUE(hook_ran);
    EXPECT_TRUE(**verdict);

    ASSERT_TRUE(leaked.has_value());
    EXPECT_FALSE(leaked->live());
    Outcome late;
    leaked->command<std::string>(late.sink(), "PING");
    EXPECT_EQ(late.calls, 1);
    EXPECT_FALSE(late.ok);
    EXPECT_EQ(late.error, "handshake over");
    EXPECT_TRUE(peer->expect(1, 100ms).empty()) << "a leaked handshake handle wrote on the ready connection";
}

// ---------------------------------------------------------------------------------------------- R3

TEST_F(ReconnectContract, ARefusedHandshakeIsTerminal) {
    FakeRedis server;
    Client    client{server.uri()};
    Journal   journal;
    journal.watch(client);
    client.with_auth("app", "wrong");
    client.enable_auto_reconnect(qb::redis::RetryPolicy{}.with_initial_delay(1ms).with_jitter(false));

    bool done = false, ok = true;
    qb::io::async::coro_scheduler().spawn([&]() -> qb::io::async::task<void> {
        ok   = co_await client.connect_with_retry(qb::redis::RetryPolicy{}.with_max_attempts(5).with_initial_delay(1ms).with_jitter(false));
        done = true;
    });
    // The spawned task starts the connection on the scheduler's next drain: wait for it, then submit.
    ASSERT_TRUE(run_until([&] { return client.state() != qb::io::connection_state::idle; }));
    Outcome held;
    client.command<std::string>(held.sink(), "PING");
    auto peer = server.accept();
    ASSERT_TRUE(peer);
    ASSERT_EQ(peer->expect(1).size(), 1u);
    peer->send("-WRONGPASS invalid username-password pair or user is disabled.\r\n");

    ASSERT_TRUE(run_until([&] { return done && held.calls == 1; }));
    EXPECT_FALSE(ok);
    EXPECT_EQ(client.state(), qb::io::connection_state::down);
    EXPECT_EQ(client.down_reason(), qb::io::down_reason::handshake_refused);
    EXPECT_FALSE(client.is_reconnecting());
    EXPECT_FALSE(held.ok);
    EXPECT_EQ(held.error.rfind("handshake refused: WRONGPASS", 0), 0u) << held.error;
    EXPECT_FALSE(server.has_pending_connection(100ms)) << "a refused handshake is not retried";
    EXPECT_EQ(journal.events, (std::vector<std::string>{"down:handshake_refused"}));
}

TEST_F(ReconnectContract, ATransientRefusalIsOneMoreAttempt) {
    FakeRedis server;
    Client    client{server.uri()};
    client.with_auth("s3cret");
    bool done = false, ok = false;
    qb::io::async::coro_scheduler().spawn([&]() -> qb::io::async::task<void> {
        ok   = co_await client.connect_with_retry(qb::redis::RetryPolicy{}.with_max_attempts(3).with_initial_delay(1ms).with_jitter(false));
        done = true;
    });
    auto first = server.accept();
    ASSERT_TRUE(first);
    ASSERT_EQ(first->expect(1).size(), 1u);
    first->send("-LOADING Redis is loading the dataset in memory\r\n");

    auto second = server.accept();
    ASSERT_TRUE(second) << "a transient refusal must be one more attempt, on a new connection";
    auto auth = second->expect(1);
    ASSERT_EQ(auth.size(), 1u);
    EXPECT_EQ(auth[0], (Command{"AUTH", "s3cret"}));
    second->send(kOk);
    ASSERT_TRUE(run_until([&] { return done; }));
    EXPECT_TRUE(ok);
    EXPECT_EQ(client.state(), qb::io::connection_state::ready);
}

TEST_F(ReconnectContract, ALinkLostDuringTheHandshakeIsOneMoreAttempt) {
    FakeRedis server;
    Client    client{server.uri()};
    client.with_auth("s3cret");
    bool done = false, ok = false;
    qb::io::async::coro_scheduler().spawn([&]() -> qb::io::async::task<void> {
        ok   = co_await client.connect_with_retry(qb::redis::RetryPolicy{}.with_max_attempts(3).with_initial_delay(1ms).with_jitter(false));
        done = true;
    });
    auto first = server.accept();
    ASSERT_TRUE(first);
    ASSERT_EQ(first->expect(1).size(), 1u);
    first->sock.disconnect(); // the server goes away mid-handshake

    auto second = server.accept();
    ASSERT_TRUE(second);
    ASSERT_EQ(second->expect(1).size(), 1u);
    second->send(kOk);
    ASSERT_TRUE(run_until([&] { return done; }));
    EXPECT_TRUE(ok);
}

TEST_F(ReconnectContract, AHandshakePastItsDeadlineFailsTheConnect) {
    FakeRedis server;
    Client    client{server.uri()};
    client.with_auth("s3cret");
    auto    verdict = start_connect(client, 200ms);
    Outcome held;
    client.command<std::string>(held.sink(), "PING"); // connecting: held
    auto peer = server.accept();
    ASSERT_TRUE(peer);
    ASSERT_EQ(peer->expect(1).size(), 1u); // AUTH, never answered
    ASSERT_TRUE(run_until([&] { return verdict->has_value() && held.calls == 1; }, 3000ms))
        << "a handshake that never answers must not hang connect()";
    EXPECT_FALSE(**verdict);
    EXPECT_EQ(client.state(), qb::io::connection_state::down);
    EXPECT_EQ(client.down_reason(), qb::io::down_reason::peer);
    // Huly QB-1283: the work it held says how the attempt ended, as a spent run's does.
    EXPECT_EQ(held.error, "connect failed -- the attempt: handshake timed out");
}

// Huly QB-1284: one clock an attempt. The second attempt of a run starts its own when it begins, after the back-off: it
// does not find the first one's spent.
TEST_F(ReconnectContract, EachAttemptOfARunHasTheWholeConnectTimeout) {
    FakeRedis server;
    Client    client{server.uri()};
    client.with_auth("s3cret");
    bool       done = false, ok = true;
    const auto start = std::chrono::steady_clock::now();
    qb::io::async::coro_scheduler().spawn([&]() -> qb::io::async::task<void> {
        ok = co_await client.connect_with_retry(
            qb::redis::RetryPolicy{}.with_max_attempts(2).with_initial_delay(1ms).with_connect_timeout(200ms).with_jitter(false));
        done = true;
    });
    auto first = server.accept();
    ASSERT_TRUE(first);
    ASSERT_EQ(first->expect(1).size(), 1u); // AUTH, never answered
    auto second = server.accept();
    ASSERT_TRUE(second) << "the second attempt was not made";
    ASSERT_EQ(second->expect(1).size(), 1u) << "the second attempt had no time left for its AUTH";
    ASSERT_TRUE(run_until([&] { return done; }));
    EXPECT_FALSE(ok);
    EXPECT_GE(std::chrono::steady_clock::now() - start, 400ms) << "two attempts of 200 ms each";
    EXPECT_EQ(client.down_reason(), qb::io::down_reason::retries_exhausted);
}

// A policy whose connect_timeout is zero or less gives no bound of its own: the attempt has the client's 3 s.
TEST_F(ReconnectContract, APolicyWhoseConnectTimeoutIsZeroOrLessTakesTheClientsOwn) {
    for (const qb::duration given : {qb::duration::zero(), qb::duration{-1s}}) {
        FakeRedis server;
        Client    client{server.uri()};
        client.with_auth("s3cret");
        bool done = false;
        qb::io::async::coro_scheduler().spawn([&]() -> qb::io::async::task<void> {
            (void) co_await client.connect_with_retry(qb::redis::RetryPolicy{}.with_max_attempts(1).with_connect_timeout(given));
            done = true;
        });
        auto peer = server.accept();
        ASSERT_TRUE(peer);
        ASSERT_EQ(peer->expect(1).size(), 1u); // AUTH, never answered
        settle(400ms);
        EXPECT_FALSE(done) << "the attempt ended on a deadline the policy did not give";
        EXPECT_EQ(client.state(), qb::io::connection_state::handshaking);
        client.disconnect();
        ASSERT_TRUE(run_until([&] { return done; }));
    }
}

// The clock of a connect starts when the client accepts it, not when the loop first runs it: one accepted with 50 ms on a
// thread that does not run its loop for longer has spent them, and dials nothing. It had the 50 ms from its first turn.
TEST_F(ReconnectContract, TheClockOfAConnectStartsWhenTheClientAcceptsIt) {
    FakeRedis           server;
    Client              client{server.uri()};
    std::optional<bool> answer;
    client.connect([&](bool ok) { answer = ok; }, 50ms);
    std::this_thread::sleep_for(150ms); // the loop does not run: the attempt has not begun
    ASSERT_TRUE(run_until([&] { return answer.has_value(); }));
    EXPECT_FALSE(*answer) << "a connect accepted with 50 ms was made 150 ms later";
    EXPECT_EQ(client.state(), qb::io::connection_state::down);
    EXPECT_FALSE(server.has_pending_connection(100ms)) << "it dialled past its deadline";
}

// ---------------------------------------------------------------------------------------------- R1

TEST_F(ReconnectContract, DisconnectIsTerminalEvenWithAPolicyArmed) {
    FakeRedis server;
    Client    client{server.uri()};
    Journal   journal;
    journal.watch(client);
    client.enable_auto_reconnect(qb::redis::RetryPolicy{}.with_initial_delay(1ms).with_jitter(false));
    auto verdict = start_connect(client);
    auto peer    = server.accept();
    ASSERT_TRUE(peer);
    ASSERT_TRUE(run_until([&] { return verdict->has_value(); }));

    client.disconnect();
    EXPECT_EQ(client.state(), qb::io::connection_state::down);
    EXPECT_EQ(client.down_reason(), qb::io::down_reason::user);
    EXPECT_FALSE(client.is_reconnecting()) << "an explicit disconnect() starts no run";
    EXPECT_FALSE(server.has_pending_connection(150ms)) << "an explicit disconnect() must not reconnect";
    EXPECT_EQ(journal.events, (std::vector<std::string>{"connected", "disconnected:user", "down:user"}));

    // Work submitted now fails, on the next loop pass -- it never waits for a connection nobody will open.
    Outcome after;
    client.command<std::string>(after.sink(), "PING");
    EXPECT_EQ(after.calls, 0) << "failed from the loop, never inside the call";
    ASSERT_TRUE(run_until([&] { return after.calls == 1; }));
    EXPECT_EQ(after.error, "disconnected");
}

TEST_F(ReconnectContract, APeerDropWithAPolicyReconnectsAndReleasesHeldWorkAfterTheHandshake) {
    FakeRedis server;
    Client    client{server.uri()};
    Journal   journal;
    journal.watch(client);
    client.with_auth("s3cret");
    client.enable_auto_reconnect(qb::redis::RetryPolicy{}.with_initial_delay(50ms).with_jitter(false));
    auto verdict = start_connect(client);
    auto first   = server.accept();
    ASSERT_TRUE(first);
    ASSERT_EQ(first->expect(1).size(), 1u);
    first->send(kOk);
    ASSERT_TRUE(run_until([&] { return verdict->has_value(); }));

    Outcome inflight;
    client.command<std::string>(inflight.sink(), "ECHO", "inflight");
    ASSERT_EQ(first->expect(1).size(), 1u);
    first->sock.disconnect(); // the peer drops
    ASSERT_TRUE(run_until([&] { return inflight.calls == 1; }));
    EXPECT_EQ(inflight.error, "disconnected") << "in-flight work fails once, with the reason of the loss";
    EXPECT_TRUE(client.is_reconnecting());

    Outcome held;
    client.command<std::string>(held.sink(), "ECHO", "held"); // reconnecting: held
    auto second = server.accept();
    ASSERT_TRUE(second);
    auto auth = second->expect(1);
    ASSERT_EQ(auth.size(), 1u);
    EXPECT_EQ(auth[0], (Command{"AUTH", "s3cret"})) << "the handshake leads the new connection, ahead of held work";
    EXPECT_TRUE(second->expect(1, 150ms).empty());
    second->send(kOk);
    auto echo = second->expect(1);
    ASSERT_EQ(echo.size(), 1u);
    EXPECT_EQ(echo[0], (Command{"ECHO", "held"}));
    second->send(bulk("held"));
    ASSERT_TRUE(run_until([&] { return held.calls == 1; }));
    EXPECT_TRUE(held.ok);
    EXPECT_EQ(inflight.calls, 1) << "a failed command is never replayed";
    EXPECT_EQ(journal.events, (std::vector<std::string>{"connected", "disconnected:peer", "connected"}));
}

// A failure callback runs inside the loss, and what it decides there stands: a disconnect() is terminal even
// with a policy armed (no run follows it), and a connect() owns the client (the loss does not take it down
// behind it). on_disconnected still reports the lost link, after the in-flight work failed -- so after the
// down the callback caused.
TEST_F(ReconnectContract, ADisconnectFromAFailureCallbackIsTerminal) {
    FakeRedis server;
    Client    client{server.uri()};
    Journal   journal;
    journal.watch(client);
    client.enable_auto_reconnect(qb::redis::RetryPolicy{}.with_initial_delay(1ms).with_jitter(false));
    auto verdict = start_connect(client);
    auto peer    = server.accept();
    ASSERT_TRUE(peer);
    ASSERT_TRUE(run_until([&] { return verdict->has_value(); }));

    int                      failed = 0;
    qb::io::connection_state seen   = qb::io::connection_state::idle;
    client.command<std::string>(
        [&](qb::redis::Reply<std::string> &&r) {
            ++failed;
            seen = client.state();
            if (!r.ok())
                client.disconnect();
        },
        "PING");
    ASSERT_EQ(peer->expect(1).size(), 1u);
    peer->sock.disconnect();
    ASSERT_TRUE(run_until([&] { return failed == 1; }));
    EXPECT_EQ(seen, qb::io::connection_state::reconnecting) << "a failure callback sees where the client is heading";
    EXPECT_EQ(client.state(), qb::io::connection_state::down);
    EXPECT_EQ(client.down_reason(), qb::io::down_reason::user);
    EXPECT_FALSE(client.is_reconnecting());
    EXPECT_FALSE(server.has_pending_connection(150ms)) << "a disconnect() from a failure callback must not reconnect";
    EXPECT_EQ(journal.events, (std::vector<std::string>{"connected", "down:user", "disconnected:peer"}));
}

TEST_F(ReconnectContract, AConnectFromAFailureCallbackOwnsTheClient) {
    FakeRedis server;
    Client    client{server.uri()};
    Journal   journal;
    journal.watch(client);
    auto verdict = start_connect(client);
    auto first   = server.accept();
    ASSERT_TRUE(first);
    ASSERT_TRUE(run_until([&] { return verdict->has_value(); }));

    std::shared_ptr<std::optional<bool>> again;
    client.command<std::string>(
        [&](qb::redis::Reply<std::string> &&r) {
            if (!r.ok())
                again = start_connect(client); // no policy: the client is down here, so a connect() may start
        },
        "PING");
    ASSERT_EQ(first->expect(1).size(), 1u);
    first->sock.disconnect();
    auto second = server.accept();
    ASSERT_TRUE(second) << "the connect() the failure callback started must run";
    ASSERT_TRUE(again);
    ASSERT_TRUE(run_until([&] { return again->has_value(); }));
    EXPECT_TRUE(**again) << "the loss must not take the client down behind the connect() that followed it";
    EXPECT_EQ(client.state(), qb::io::connection_state::ready);
    EXPECT_EQ(journal.events, (std::vector<std::string>{"connected", "disconnected:peer", "connected"}));
}

TEST_F(ReconnectContract, TheWatchdogDropIsRecoverable) {
    FakeRedis server;
    Client    client{server.uri()};
    client.set_command_timeout(50ms);
    client.enable_auto_reconnect(qb::redis::RetryPolicy{}.with_initial_delay(1ms).with_jitter(false));
    auto verdict = start_connect(client);
    auto first   = server.accept();
    ASSERT_TRUE(first);
    ASSERT_TRUE(run_until([&] { return verdict->has_value(); }));

    Outcome stalled;
    client.command<std::string>(stalled.sink(), "PING"); // never answered
    ASSERT_TRUE(run_until([&] { return stalled.calls == 1; }));
    EXPECT_EQ(stalled.error, "command timed out");
    auto second = server.accept();
    ASSERT_TRUE(second) << "the watchdog's drop is the client's own decision: a run follows";
    ASSERT_TRUE(run_until([&] { return client.is_connected(); }));
}

// ---------------------------------------------------------------------------------------------- R4

TEST_F(ReconnectContract, WithoutAPolicyALostPeerIsDownAndNothingWaits) {
    FakeRedis server;
    Client    client{server.uri()};
    auto      verdict = start_connect(client);
    auto      peer    = server.accept();
    ASSERT_TRUE(peer);
    ASSERT_TRUE(run_until([&] { return verdict->has_value(); }));

    peer->sock.disconnect();
    ASSERT_TRUE(run_until([&] { return client.state() == qb::io::connection_state::down; }));
    EXPECT_EQ(client.down_reason(), qb::io::down_reason::peer);
    Outcome after;
    client.command<std::string>(after.sink(), "PING");
    ASSERT_TRUE(run_until([&] { return after.calls == 1; })) << "a command on a down client must fail, never wait for ever";
    EXPECT_EQ(after.error, "disconnected");
}

TEST_F(ReconnectContract, HeldWorkFailsAtTheCommandTimeout) {
    FakeRedis server;
    Client    client{server.uri()};
    client.enable_auto_reconnect(qb::redis::RetryPolicy{}.with_initial_delay(10s).with_jitter(false));
    auto verdict = start_connect(client);
    auto peer    = server.accept();
    ASSERT_TRUE(peer);
    ASSERT_TRUE(run_until([&] { return verdict->has_value(); }));
    client.set_uri(dead_uri()); // nothing will accept the next attempt
    peer->sock.disconnect();
    ASSERT_TRUE(run_until([&] { return client.is_reconnecting(); }));

    client.set_command_timeout(100ms);
    Outcome held;
    client.command<std::string>(held.sink(), "PING");
    ASSERT_TRUE(run_until([&] { return held.calls == 1; })) << "held work must fail at the command timeout";
    EXPECT_EQ(held.error, "command timed out");
    EXPECT_TRUE(client.is_reconnecting()) << "the timeout fails the command, not the run";
    client.disconnect();
}

TEST_F(ReconnectContract, HeldWorkFailsWhenTheRunIsSpent) {
    FakeRedis server;
    Client    client{server.uri()};
    Journal   journal;
    journal.watch(client);
    client.enable_auto_reconnect(
        qb::redis::RetryPolicy{}.with_max_attempts(2).with_initial_delay(1ms).with_connect_timeout(300ms).with_jitter(false));
    auto verdict = start_connect(client);
    auto peer    = server.accept();
    ASSERT_TRUE(peer);
    ASSERT_TRUE(run_until([&] { return verdict->has_value(); }));
    client.set_uri(dead_uri()); // nothing will accept the next attempts
    peer->sock.disconnect();
    ASSERT_TRUE(run_until([&] { return client.is_reconnecting(); }));

    Outcome held;
    client.command<std::string>(held.sink(), "PING");
    ASSERT_TRUE(run_until([&] { return held.calls == 1; }, 5000ms));
    EXPECT_EQ(held.error, "reconnection attempts exhausted -- the last attempt: connection / TLS handshake failed");
    EXPECT_EQ(client.state(), qb::io::connection_state::down);
    EXPECT_EQ(client.down_reason(), qb::io::down_reason::retries_exhausted);
    EXPECT_EQ(journal.events, (std::vector<std::string>{"connected", "disconnected:peer", "down:retries_exhausted"}));
}

// Huly QB-1283: a spent run says how its last attempt ended -- here the server's transient refusal (-LOADING) of each
// attempt's AUTH: work held during the run and work submitted after it fail with the run's words and that refusal,
// never the words alone.
TEST_F(ReconnectContract, ASpentRunCarriesTheLastAttemptsWords) {
    FakeRedis server;
    Client    client{server.uri()};
    client.with_auth("s3cret");
    bool done = false, ok = true;
    qb::io::async::coro_scheduler().spawn([&]() -> qb::io::async::task<void> {
        ok   = co_await client.connect_with_retry(qb::redis::RetryPolicy{}.with_max_attempts(2).with_initial_delay(1ms).with_jitter(false));
        done = true;
    });
    Outcome                            held;
    std::vector<std::unique_ptr<Peer>> peers; // kept open: the client ends each link itself, on the refusal
    for (int attempt = 1; attempt <= 2; ++attempt) {
        peers.push_back(server.accept());
        ASSERT_TRUE(peers.back()) << "attempt " << attempt << " never came";
        ASSERT_EQ(peers.back()->expect(1).size(), 1u) << "attempt " << attempt << " sent no AUTH";
        if (attempt == 1)
            client.command<std::string>(held.sink(), "PING"); // held: the run is in progress
        peers.back()->send("-LOADING Redis is loading the dataset in memory\r\n");
    }
    ASSERT_TRUE(run_until([&] { return done; }));
    EXPECT_FALSE(ok);
    EXPECT_EQ(client.down_reason(), qb::io::down_reason::retries_exhausted);
    const std::string spent = "reconnection attempts exhausted -- the last attempt: LOADING Redis is loading the dataset in memory";
    ASSERT_TRUE(run_until([&] { return held.calls == 1; }));
    EXPECT_EQ(held.error, spent);
    Outcome after;
    client.command<std::string>(after.sink(), "PING");
    ASSERT_TRUE(run_until([&] { return after.calls == 1; }));
    EXPECT_EQ(after.error, spent) << "work submitted to the spent client";
}

// Huly QB-1283: a plain connect() is one attempt, and when it fails the work it held -- and the work
// submitted after it -- says how that attempt ended, as a spent run's does: "connect failed -- the attempt: <words>",
// never "disconnected", which named a loss for a link that was never there. down_reason() stays the link's cause.
TEST_F(ReconnectContract, AFailedConnectSaysHowItsAttemptEndedWhenNothingAnswers) {
    Client  client{dead_uri()};
    Journal journal;
    journal.watch(client);
    auto    verdict = start_connect(client, 300ms);
    Outcome held;
    client.command<std::string>(held.sink(), "PING"); // connecting: held
    ASSERT_TRUE(run_until([&] { return verdict->has_value() && held.calls == 1; }, 5000ms));
    EXPECT_FALSE(**verdict);
    EXPECT_EQ(client.down_reason(), qb::io::down_reason::peer);
    const std::string failed = "connect failed -- the attempt: connection / TLS handshake failed";
    EXPECT_EQ(held.error, failed);
    Outcome after;
    client.command<std::string>(after.sink(), "PING");
    ASSERT_TRUE(run_until([&] { return after.calls == 1; }));
    EXPECT_EQ(after.error, failed) << "work submitted to the client the failed connect left down";
    EXPECT_EQ(journal.events, (std::vector<std::string>{"down:peer"}));
}

// The same for the server's transient refusal (-LOADING) of the connect's AUTH: one attempt, no run to try again.
TEST_F(ReconnectContract, AFailedConnectSaysHowItsAttemptEndedOnATransientRefusal) {
    FakeRedis server;
    Client    client{server.uri()};
    client.with_auth("s3cret");
    auto    verdict = start_connect(client);
    Outcome held;
    client.command<std::string>(held.sink(), "PING");
    auto peer = server.accept(); // kept open: the client ends the link itself, on the refusal
    ASSERT_TRUE(peer);
    ASSERT_EQ(peer->expect(1).size(), 1u);
    peer->send("-LOADING Redis is loading the dataset in memory\r\n");
    ASSERT_TRUE(run_until([&] { return verdict->has_value() && held.calls == 1; }));
    EXPECT_FALSE(**verdict);
    EXPECT_EQ(client.down_reason(), qb::io::down_reason::peer);
    EXPECT_EQ(held.error, "connect failed -- the attempt: LOADING Redis is loading the dataset in memory");
    EXPECT_FALSE(server.has_pending_connection(100ms)) << "a plain connect() makes one attempt";
}

// The same for a link the server closes under the handshake (the attempt's words: "disconnected"), and for bytes the
// parser refuses there: this side ended that link, and says for what.
TEST_F(ReconnectContract, AFailedConnectSaysHowItsAttemptEndedWhenTheLinkGoesUnderTheHandshake) {
    for (const bool garbage : {false, true}) {
        SCOPED_TRACE(garbage ? "bytes the parser refuses" : "the server closes the link");
        FakeRedis server;
        Client    client{server.uri()};
        client.with_auth("s3cret");
        auto    verdict = start_connect(client);
        Outcome held;
        client.command<std::string>(held.sink(), "PING");
        auto peer = server.accept();
        ASSERT_TRUE(peer);
        ASSERT_EQ(peer->expect(1).size(), 1u);
        if (garbage)
            peer->send("%-7\r\n");
        else
            peer->sock.disconnect();
        ASSERT_TRUE(run_until([&] { return verdict->has_value() && held.calls == 1; }));
        EXPECT_FALSE(**verdict);
        EXPECT_EQ(client.down_reason(), garbage ? qb::io::down_reason::protocol : qb::io::down_reason::peer);
        const std::string words = garbage ? "connect failed -- the attempt: protocol error in the server's answer" //
                                          : "connect failed -- the attempt: disconnected";
        EXPECT_EQ(held.error, words);
        Outcome after;
        client.command<std::string>(after.sink(), "PING");
        ASSERT_TRUE(run_until([&] { return after.calls == 1; }));
        EXPECT_EQ(after.error, words);
    }
}

// A run spent on a server that speaks something else says so: its down_reason() is retries_exhausted, and tells nothing.
TEST_F(ReconnectContract, ASpentRunSaysThatTheServersAnswerIsNoRedis) {
    FakeRedis server;
    Client    client{server.uri()};
    client.with_auth("s3cret");
    bool done = false;
    qb::io::async::coro_scheduler().spawn([&]() -> qb::io::async::task<void> {
        (void) co_await client.connect_with_retry(qb::redis::RetryPolicy{}.with_max_attempts(1));
        done = true;
    });
    auto peer = server.accept();
    ASSERT_TRUE(peer);
    ASSERT_EQ(peer->expect(1).size(), 1u);
    peer->send("HTTP/1.1 400 Bad Request\r\n\r\n");
    ASSERT_TRUE(run_until([&] { return done; }));
    EXPECT_EQ(client.down_reason(), qb::io::down_reason::retries_exhausted);
    Outcome after;
    client.command<std::string>(after.sink(), "PING");
    ASSERT_TRUE(run_until([&] { return after.calls == 1; }));
    EXPECT_EQ(after.error, "reconnection attempts exhausted -- the last attempt: protocol error in the server's answer");
}

// set_command_timeout() met by the handshake's own command: the work that waited and the work submitted afterwards name
// one cause, that timeout.
TEST_F(ReconnectContract, ACommandTimeoutMetInTheHandshakeIsTheOneCauseGiven) {
    FakeRedis server;
    Client    client{server.uri()};
    client.with_auth("s3cret");
    client.set_command_timeout(100ms);
    auto    verdict = start_connect(client);
    Outcome held;
    client.command<std::string>(held.sink(), "PING");
    auto peer = server.accept(); // takes the AUTH, answers nothing
    ASSERT_TRUE(peer);
    ASSERT_TRUE(run_until([&] { return verdict->has_value() && held.calls == 1; }));
    EXPECT_FALSE(**verdict);
    EXPECT_EQ(client.down_reason(), qb::io::down_reason::peer);
    EXPECT_NE(held.error.find("command timed out"), std::string::npos) << held.error; // its own wait, or the attempt's end
    Outcome after;
    client.command<std::string>(after.sink(), "PING");
    ASSERT_TRUE(run_until([&] { return after.calls == 1; }));
    EXPECT_EQ(after.error, "connect failed -- the attempt: command timed out");
}

// setup_connection() is one attempt on an adopted socket: its failed handshake says how it ended too.
TEST_F(ReconnectContract, AFailedAdoptionSaysHowItsHandshakeEnded) {
    FakeRedis server;
    Client    client{server.uri()};
    client.with_auth("s3cret");
    qb::io::tcp::socket fresh;
    ASSERT_EQ(fresh.connect_v4("127.0.0.1", server.port), 0);
    ASSERT_TRUE(client.setup_connection(server.uri(), std::move(fresh)));
    Outcome held;
    client.command<std::string>(held.sink(), "PING"); // handshaking: held
    auto peer = server.accept();
    ASSERT_TRUE(peer);
    ASSERT_EQ(peer->expect(1).size(), 1u);
    peer->send("-LOADING Redis is loading the dataset in memory\r\n");
    ASSERT_TRUE(run_until([&] { return held.calls == 1; }));
    EXPECT_EQ(client.state(), qb::io::connection_state::down);
    EXPECT_EQ(held.error, "connect failed -- the attempt: LOADING Redis is loading the dataset in memory");
}

// An adopted socket may be no link at all: its connect was refused, its peer has hung up -- before the adoption, or between
// it and the loop's next pass --, it was never opened, or never connected. Nothing else happens on it, so what the client
// was given is answered then: once, from the loop, in the words of a failed attempt -- by callback and by co_await, whether
// the handshake has a step to wait for or none.
TEST_F(ReconnectContract, AnAdoptedSocketThatIsNoLinkAnswersEveryWaiterOnce) {
    enum class Socket { refused, hung_up, hangs_up, unopened, unconnected };
    for (const Socket kind : {Socket::refused, Socket::hung_up, Socket::hangs_up, Socket::unopened, Socket::unconnected})
        for (const bool steps : {false, true})
            for (const bool under_a_handler : {false, true}) {
#if defined(_WIN32)
                if (kind == Socket::unconnected)
                    continue; // nothing there tells it from a connect in progress: the command timeout bounds it
#endif
                SCOPED_TRACE("socket " + std::to_string(static_cast<int>(kind)) + (steps ? ", a handshake step" : ", no step")
                             + (under_a_handler ? ", from a reply handler" : ""));
                FakeRedis  server;
                Client     client{server.uri()};
                Events     told;
                bool       adopting = false;
                const auto adopt    = [&] {
                    const auto          dead = dead_uri();
                    qb::io::tcp::socket socket, peer;
                    if (kind == Socket::refused) {
                        ASSERT_NE(socket.connect(dead), 0);
                    } else if (kind == Socket::hung_up || kind == Socket::hangs_up) {
                        ASSERT_EQ(socket.connect_v4("127.0.0.1", server.port), 0);
                        while (server.listener.accept(peer) != qb::io::SocketStatus::Done)
                            continue;
                        if (kind == Socket::hung_up) {
                            peer.close();
                            ASSERT_GT(qb::io::socket::handle_read_ready(socket.native_handle(), 20s), 0) << "the end of the peer never came";
                        }
                    } else if (kind == Socket::unconnected) {
                        ASSERT_EQ(socket.init(), 0);
                    }
                    const auto handle = socket.native_handle();
                    adopting          = true;
                    ASSERT_TRUE(client.setup_connection(dead, std::move(socket)));
                    const auto told_by = [&](char const *who, qb::redis::Reply<std::string> const &reply) {
                        told.push_back((adopting ? std::string{"inside the call, "} : std::string{}) + who
                                       + (reply.ok() ? std::string{"ok"} : reply.error()));
                    };
                    client.command<std::string>([told_by](qb::redis::Reply<std::string> &&reply) { told_by("callback: ", reply); }, "PING");
                    qb::io::async::coro_scheduler().spawn([](Client &client, auto told_by) -> qb::io::async::task<void> {
                        const auto reply = co_await client.ping("x");
                        told_by("co_await: ", reply);
                    }(client, told_by));
                    adopting = false;
                    if (kind == Socket::hangs_up) {
                        peer.close();
                        ASSERT_GT(qb::io::socket::handle_read_ready(handle, 20s), 0) << "the end of the peer never came";
                    }
                };
                std::unique_ptr<Peer> first;
                if (under_a_handler) {
                    auto up = start_connect(client);
                    first   = server.accept();
                    ASSERT_TRUE(first);
                    ASSERT_TRUE(run_until([&] { return up->has_value(); }));
                    client.command<std::string>(
                        [&](qb::redis::Reply<std::string> &&) {
                            client.disconnect();
                            adopt();
                        },
                        "PING");
                    ASSERT_EQ(first->expect(1).size(), 1u);
                }
                if (steps)
                    client.with_select(1);
                if (under_a_handler)
                    first->send("+PONG\r\n");
                else
                    adopt();
                // The bound is the case's own: nothing in the client takes this long to say so.
                ASSERT_TRUE(run_until([&] { return told.size() >= 2; }, 20000ms)) << "a waiter was left without an answer";
                settle(5ms);
                ASSERT_EQ(told.size(), 2u) << "a waiter was told twice";
                // A socket that was a link says it was lost; one that never was, that there was none. Refused, it is the
                // system that says which of the two it looks like.
                bool never = kind == Socket::unopened || kind == Socket::unconnected;
#if defined(__linux__) || defined(_WIN32)
                never = never || kind == Socket::refused;
#endif
                const std::string ended =
                    std::string{"connect failed -- the attempt: "} + (never ? "connection / TLS handshake failed" : "disconnected");
                for (auto const &answer : told)
                    EXPECT_TRUE(answer == "callback: " + ended || answer == "co_await: " + ended) << answer;
                EXPECT_NE(told[0].substr(0, 9), told[1].substr(0, 9));
                EXPECT_EQ(client.state(), qb::io::connection_state::down);
                EXPECT_EQ(client.down_reason(), qb::io::down_reason::peer);
            }
}

// The control: a READY session's loss says "disconnected", whatever an earlier attempt of its lifecycle said -- here a
// run whose first attempt the server refused (-LOADING), whose second came up; no policy is armed, so the loss is down.
TEST_F(ReconnectContract, AReadySessionsLossSaysDisconnectedWhateverAnEarlierAttemptSaid) {
    FakeRedis server;
    Client    client{server.uri()};
    client.with_auth("s3cret");
    bool done = false, ok = false;
    qb::io::async::coro_scheduler().spawn([&]() -> qb::io::async::task<void> {
        ok   = co_await client.connect_with_retry(qb::redis::RetryPolicy{}.with_max_attempts(2).with_initial_delay(1ms).with_jitter(false));
        done = true;
    });
    auto first = server.accept();
    ASSERT_TRUE(first);
    ASSERT_EQ(first->expect(1).size(), 1u);
    first->send("-LOADING Redis is loading the dataset in memory\r\n");
    auto second = server.accept();
    ASSERT_TRUE(second);
    ASSERT_EQ(second->expect(1).size(), 1u);
    second->send(kOk);
    ASSERT_TRUE(run_until([&] { return done; }));
    ASSERT_TRUE(ok);
    second->sock.disconnect();
    ASSERT_TRUE(run_until([&] { return client.state() == qb::io::connection_state::down; }));
    EXPECT_EQ(client.down_reason(), qb::io::down_reason::peer);
    Outcome after;
    client.command<std::string>(after.sink(), "PING");
    ASSERT_TRUE(run_until([&] { return after.calls == 1; }));
    EXPECT_EQ(after.error, "disconnected") << "the ready session's loss read as the earlier attempt's failure";
}

TEST_F(ReconnectContract, WorkSubmittedBeforeAnyConnectFails) {
    Client  client{qb::io::uri{"tcp://127.0.0.1:1"}};
    Outcome early;
    client.command<std::string>(early.sink(), "PING");
    ASSERT_TRUE(run_until([&] { return early.calls == 1; }));
    EXPECT_EQ(early.error, "not connected");
    EXPECT_EQ(client.pending_reply_count(), 0u);
}

// ---------------------------------------------------------------------------------------------- R8

TEST_F(ReconnectContract, StateWalksTheContract) {
    FakeRedis server;
    Client    client{server.uri()};
    client.with_auth("s3cret");
    client.enable_auto_reconnect(qb::redis::RetryPolicy{}.with_initial_delay(50ms).with_jitter(false));
    EXPECT_EQ(client.state(), qb::io::connection_state::idle);
    auto verdict = start_connect(client);
    EXPECT_EQ(client.state(), qb::io::connection_state::connecting);
    auto first = server.accept();
    ASSERT_TRUE(first);
    ASSERT_EQ(first->expect(1).size(), 1u);
    EXPECT_EQ(client.state(), qb::io::connection_state::handshaking);
    first->send(kOk);
    ASSERT_TRUE(run_until([&] { return client.state() == qb::io::connection_state::ready; }));

    first->sock.disconnect();
    ASSERT_TRUE(run_until([&] { return client.state() == qb::io::connection_state::reconnecting; }));
    auto second = server.accept();
    ASSERT_TRUE(second);
    ASSERT_EQ(second->expect(1).size(), 1u);
    EXPECT_EQ(client.state(), qb::io::connection_state::handshaking);
    EXPECT_TRUE(client.is_reconnecting()) << "the run is in progress until the new connection is ready";
    second->send(kOk);
    ASSERT_TRUE(run_until([&] { return client.state() == qb::io::connection_state::ready; }));
    EXPECT_FALSE(client.is_reconnecting());

    client.disconnect();
    EXPECT_EQ(client.state(), qb::io::connection_state::down);
    EXPECT_EQ(client.down_reason(), qb::io::down_reason::user);
}

TEST_F(ReconnectContract, AConnectAfterDownStartsANewLifecycle) {
    FakeRedis server;
    Client    client{server.uri()};
    Journal   journal;
    journal.watch(client);
    auto first_verdict = start_connect(client);
    auto first         = server.accept();
    ASSERT_TRUE(first);
    ASSERT_TRUE(run_until([&] { return first_verdict->has_value(); }));
    client.disconnect();

    auto second_verdict = start_connect(client);
    auto second         = server.accept();
    ASSERT_TRUE(second);
    ASSERT_TRUE(run_until([&] { return second_verdict->has_value(); }));
    EXPECT_TRUE(**second_verdict);
    EXPECT_TRUE(client.is_connected());
    EXPECT_EQ(journal.events, (std::vector<std::string>{"connected", "disconnected:user", "down:user", "connected"}));
}

// ---------------------------------------------------------------------------------------- QB-1284: connect() twice

// `if (!co_await client.connect()) client.disconnect();` on a client that is already connected dropped a healthy session:
// it answered false, as of a connection that failed. Every form answers true there, and starts nothing.
TEST_F(ReconnectContract, AConnectOnAClientThatIsReadyAnswersTrueAndStartsNothing) {
    FakeRedis server;
    Client    client{server.uri()};
    Journal   journal;
    journal.watch(client);
    auto verdict = start_connect(client);
    auto peer    = server.accept();
    ASSERT_TRUE(peer);
    ASSERT_TRUE(run_until([&] { return verdict->has_value(); }));
    ASSERT_TRUE(**verdict);

    EXPECT_TRUE(qb::io::async::run_sync(client.connect()));
    EXPECT_TRUE(qb::io::async::run_sync(client.connect(50ms)));
    EXPECT_TRUE(qb::io::async::run_sync(client.connect_with_retry(qb::redis::RetryPolicy{}.with_max_attempts(1))));
    std::optional<bool> told;
    client.connect([&](bool ok) { told = ok; });
    EXPECT_FALSE(told.has_value()) << "told from the loop, never inside the call";
    ASSERT_TRUE(run_until([&] { return told.has_value(); }));
    EXPECT_TRUE(*told);

    EXPECT_EQ(client.state(), qb::io::connection_state::ready);
    EXPECT_FALSE(server.has_pending_connection(100ms)) << "a connect on a ready client opened a connection";
    EXPECT_EQ(journal.events, (std::vector<std::string>{"connected"})) << "the session is the one it was";
    Outcome answered;
    client.command<std::string>(answered.sink(), "PING");
    ASSERT_EQ(peer->expect(1).size(), 1u);
    peer->send("+PONG\r\n");
    ASSERT_TRUE(run_until([&] { return answered.calls == 1; }));
    EXPECT_TRUE(answered.ok);
}

// With an address: true when it is the one the session was made for, whatever its scheme; else false, the session left as
// it is.
TEST_F(ReconnectContract, AConnectGivenAnAddressOnAClientThatIsReadyAnswersWhetherItIsTheSessionsOwn) {
    FakeRedis server, other;
    Client    client{server.uri()};
    auto      verdict = start_connect(client);
    auto      peer    = server.accept();
    ASSERT_TRUE(peer);
    ASSERT_TRUE(run_until([&] { return verdict->has_value(); }));
    ASSERT_TRUE(**verdict);
    const std::string own = client.uri().source();

    EXPECT_TRUE(qb::io::async::run_sync(client.connect(server.uri())));
    EXPECT_TRUE(qb::io::async::run_sync(client.connect(qb::io::uri{"redis://127.0.0.1:" + std::to_string(server.port)}, 50ms)))
        << "the scheme is no part of the address a connection is made from";
    EXPECT_TRUE(qb::io::async::run_sync(client.connect_with_retry(server.uri(), qb::redis::RetryPolicy{}.with_max_attempts(1))));

    EXPECT_FALSE(qb::io::async::run_sync(client.connect(other.uri()))) << "another port";
    EXPECT_FALSE(qb::io::async::run_sync(client.connect(qb::io::uri{"tcp://127.0.0.2:" + std::to_string(server.port)}))) << "another host";
    EXPECT_FALSE(qb::io::async::run_sync(client.connect_with_retry(other.uri(), qb::redis::RetryPolicy{}.with_max_attempts(1))));
    std::optional<bool> same, another;
    client.connect([&](bool ok) { same = ok; }, server.uri());
    client.connect([&](bool ok) { another = ok; }, other.uri());
    EXPECT_FALSE(same.has_value() || another.has_value()) << "told from the loop, never inside the call";
    ASSERT_TRUE(run_until([&] { return same.has_value() && another.has_value(); }));
    EXPECT_TRUE(*same);
    EXPECT_FALSE(*another);

    EXPECT_EQ(client.state(), qb::io::connection_state::ready) << "a refused address ended the session";
    EXPECT_EQ(client.uri().source(), own) << "a refused address became the client's";
    EXPECT_FALSE(other.has_pending_connection(100ms)) << "a refused address was dialled";
    EXPECT_FALSE(server.has_pending_connection(0ms));
    Outcome answered;
    client.command<std::string>(answered.sink(), "PING");
    ASSERT_EQ(peer->expect(1).size(), 1u);
    peer->send("+PONG\r\n");
    ASSERT_TRUE(run_until([&] { return answered.calls == 1; }));
    EXPECT_TRUE(answered.ok);
}

// The host of an address is a name, and its case makes no other session. The client is given its link here, so that the
// name is never resolved.
TEST_F(ReconnectContract, TheHostOfAnAddressIsTheSessionsOwnWhateverItsCase) {
    FakeRedis           server;
    const std::string   port = std::to_string(server.port);
    Client              client{server.uri()};
    qb::io::tcp::socket fresh;
    ASSERT_EQ(fresh.connect_v4("127.0.0.1", server.port), 0);
    ASSERT_TRUE(client.setup_connection(qb::io::uri{"tcp://Redis.Example:" + port}, std::move(fresh)));
    auto peer = server.accept();
    ASSERT_TRUE(peer);
    ASSERT_TRUE(run_until([&] { return client.state() == qb::io::connection_state::ready; }));

    EXPECT_TRUE(qb::io::async::run_sync(client.connect(qb::io::uri{"tcp://redis.example:" + port})));
    EXPECT_TRUE(qb::io::async::run_sync(client.connect(qb::io::uri{"tcp://REDIS.EXAMPLE:" + port})));
    EXPECT_FALSE(qb::io::async::run_sync(client.connect(qb::io::uri{"tcp://redis.example.org:" + port}))) << "another name";
    EXPECT_EQ(client.state(), qb::io::connection_state::ready);
}

// A form given an address, made while an attempt is in progress, is refused there and then: awaited once that attempt had
// failed, it began one more to the address the client had, its own dropped.
TEST_F(ReconnectContract, AConnectGivenAnAddressWhileAnAttemptIsInProgressIsRefusedWheneverItIsAwaited) {
    FakeRedis server, other;
    Client    client{server.uri()};
    client.with_auth("s3cret");
    auto verdict = start_connect(client, 200ms);
    auto peer    = server.accept();
    ASSERT_TRUE(peer);
    ASSERT_EQ(peer->expect(1).size(), 1u); // AUTH, never answered: the attempt ends at its deadline
    ASSERT_EQ(client.state(), qb::io::connection_state::handshaking);

    std::optional<bool> answer;
    qb::io::async::coro_scheduler().spawn(connect_once_down(&client, other.uri(), &answer));
    ASSERT_TRUE(run_until([&] { return answer.has_value(); }));
    EXPECT_FALSE(*answer);
    EXPECT_EQ(client.state(), qb::io::connection_state::down) << "it began an attempt of its own";
    EXPECT_FALSE(server.has_pending_connection(100ms)) << "it dialled the address the client had";
    EXPECT_FALSE(other.has_pending_connection(0ms));
    EXPECT_EQ(client.uri().source(), server.uri().source());
}

// Made on a client that is idle, it keeps its address until its attempt begins: nothing of the client changes before.
TEST_F(ReconnectContract, AConnectGivenAnAddressChangesNothingOfTheClientBeforeItIsAwaited) {
    FakeRedis server, other;
    Client    client{server.uri()};

    {
        [[maybe_unused]] const auto unawaited = client.connect(other.uri());
        EXPECT_EQ(client.uri().source(), server.uri().source()) << "a connect that was never awaited moved the client's address";
        EXPECT_EQ(client.state(), qb::io::connection_state::idle);
    }
    std::string         meanwhile;
    std::optional<bool> answer;
    qb::io::async::coro_scheduler().spawn(connect_later(&client, other.uri(), &meanwhile, &answer));
    auto peer = other.accept();
    ASSERT_TRUE(peer) << "the attempt did not go to the address it was given";
    ASSERT_TRUE(run_until([&] { return answer.has_value(); }));
    EXPECT_TRUE(*answer);
    EXPECT_EQ(meanwhile, server.uri().source());
    EXPECT_EQ(client.uri().source(), other.uri().source()) << "the address is the client's once its attempt has begun";
    EXPECT_FALSE(server.has_pending_connection(0ms));
}

// ---------------------------------------------------------------------------------------- QB-1308: a connect awaited later, or again

// The address given to a connect is the one each of its awaits dials. The first await moved it out: the second dialled an
// empty address, which became the client's.
TYPED_TEST(ConnectOfEachClient, AnAddressIsDialledByEveryAwaitOfTheConnectItWasGivenTo) {
    FakeRedis server, other;
    auto      client = make_client<TypeParam>(server.uri());
    client->with_auth("s3cret");
    Answers answers;
    qb::io::async::coro_scheduler().spawn(connect_twice_at_most(client.get(), other.uri(), &answers));
    for (auto const &reply : {std::string{"-WRONGPASS not yet\r\n"}, kOk}) {
        auto peer = other.accept();
        ASSERT_TRUE(peer) << "an await did not dial the address of its connect, answers so far: " << answers.ok.size();
        ASSERT_EQ(peer->expect(1).size(), 1u);
        peer->send(reply);
        const auto told = answers.ok.size() + 1;
        ASSERT_TRUE(run_until([&] { return answers.ok.size() == told; }));
        EXPECT_EQ(client->uri().source(), other.uri().source());
    }
    EXPECT_EQ(answers.ok, (std::vector<bool>{false, true}));
    EXPECT_FALSE(server.has_pending_connection(0ms));
}

// Refused because another attempt was in progress, it has its address still.
TYPED_TEST(ConnectOfEachClient, AConnectRefusedWhileAnotherIsInProgressKeepsItsAddress) {
    FakeRedis server, other;
    auto      client = make_client<TypeParam>(server.uri());
    client->with_auth("s3cret");
    Answers answers;
    qb::io::async::coro_scheduler().spawn(connect_behind_another(client.get(), other.uri(), &answers));
    auto first = server.accept();
    ASSERT_TRUE(first);
    ASSERT_EQ(first->expect(1).size(), 1u); // AUTH, never answered: that attempt ends at its deadline
    auto second = other.accept();
    ASSERT_TRUE(second) << "the second await did not dial the address of its connect";
    ASSERT_EQ(second->expect(1).size(), 1u);
    second->send(kOk);
    ASSERT_TRUE(run_until([&] { return answers.ok.size() == 2; }));
    EXPECT_EQ(answers.ok, (std::vector<bool>{false, true}));
    EXPECT_EQ(answers.why[0], "a connection, a handshake or a run is already in progress");
    EXPECT_EQ(client->uri().source(), other.uri().source());
}

// `auto a = redis.connect(uri), b = redis.connect(uri); co_await a; if (!co_await b) redis.disconnect();`: the client is ready at
// that address when `b` is awaited, and `b` was told that an attempt was in progress.
TYPED_TEST(ConnectOfEachClient, AConnectGivenAnAddressIsAnsweredByTheSessionThereIsWhenItIsAwaited) {
    FakeRedis server, other;
    auto      client = make_client<TypeParam>(server.uri());
    Answers   answers;
    qb::io::async::coro_scheduler().spawn(connect_three_at_once(client.get(), server.uri(), other.uri(), &answers));
    auto peer = server.accept();
    ASSERT_TRUE(peer);
    ASSERT_TRUE(run_until([&] { return answers.ok.size() == 3; }));
    EXPECT_EQ(answers.ok, (std::vector<bool>{true, true, false}));
    EXPECT_EQ(answers.why,
              (std::vector<std::string>{"", "", "the client is ready for another address (port differs): the session is left as it is"}));
    EXPECT_TRUE(client->is_connected());
    EXPECT_EQ(client->uri().source(), server.uri().source());
    EXPECT_FALSE(server.has_pending_connection(50ms) || other.has_pending_connection(0ms)) << "it opened another connection";
}

// The same of one made while the attempt was in progress: refused then, it is answered by the session that attempt made.
TYPED_TEST(ConnectOfEachClient, AConnectMadeUnderAnAttemptIsAnsweredByTheSessionThatAttemptMade) {
    FakeRedis server, other;
    auto      client = make_client<TypeParam>(server.uri());
    client->with_auth("s3cret");
    client->connect([](bool) {});
    auto peer = server.accept();
    ASSERT_TRUE(peer);
    ASSERT_EQ(peer->expect(1).size(), 1u);
    Answers own, elsewhere;
    qb::io::async::coro_scheduler().spawn(connect_once_ready(client.get(), server.uri(), &own));
    qb::io::async::coro_scheduler().spawn(connect_once_ready(client.get(), other.uri(), &elsewhere));
    settle(20ms); // both are made
    ASSERT_EQ(client->state(), qb::io::connection_state::handshaking);
    peer->send(kOk);
    ASSERT_TRUE(run_until([&] { return own.ok.size() == 1 && elsewhere.ok.size() == 1; }));
    EXPECT_TRUE(own.ok[0]) << own.why[0];
    EXPECT_FALSE(elsewhere.ok[0]);
    EXPECT_EQ(elsewhere.why[0], "the client is ready for another address (port differs): the session is left as it is");
    EXPECT_TRUE(client->is_connected());
}

// A connect without an address that has failed once is not told that failure again of a client that is ready.
TYPED_TEST(ConnectOfEachClient, AConnectAwaitedAgainOnAClientThatIsReadyIsNotToldItsOwnEarlierFailure) {
    FakeRedis server;
    auto      client = make_client<TypeParam>(server.uri());
    client->with_auth("s3cret");
    Answers answers;
    qb::io::async::coro_scheduler().spawn(connect_again_once_ready(client.get(), &answers));
    auto first = server.accept();
    ASSERT_TRUE(first);
    ASSERT_EQ(first->expect(1).size(), 1u);
    first->send("-WRONGPASS not yet\r\n");
    ASSERT_TRUE(run_until([&] { return answers.ok.size() == 1; }));
    client->connect([](bool) {});
    auto second = server.accept();
    ASSERT_TRUE(second);
    ASSERT_EQ(second->expect(1).size(), 1u);
    second->send(kOk);
    ASSERT_TRUE(run_until([&] { return answers.ok.size() == 2; }));
    EXPECT_EQ(answers.ok, (std::vector<bool>{false, true}));
    EXPECT_EQ(answers.why[1], "");
    EXPECT_TRUE(client->is_connected());
}

// `true` is said of a session, never of a client that is down: a connect made on a ready client and awaited once it is down
// connects, as any connect awaited there. It answered `true`, and dialled nothing. Given another address, it dials that one.
TYPED_TEST(ConnectOfEachClient, AConnectMadeOnAReadyClientAndAwaitedOnceItIsDownConnects) {
    FakeRedis server, other;
    for (FakeRedis *const to : {&server, &other}) {
        auto client = make_client<TypeParam>(server.uri());
        auto first  = this->connected(*client, server);
        ASSERT_TRUE(first);
        bool    ended = false;
        Answers answers;
        qb::io::async::coro_scheduler().spawn(connect_after(client.get(), to->uri(), [&] { return ended; }, &answers));
        settle(20ms); // it is made
        client->disconnect();
        ASSERT_EQ(client->state(), qb::io::connection_state::down);
        ended       = true;
        auto second = to->accept();
        EXPECT_TRUE(second) << "it was answered with no session, and dialled nothing";
        ASSERT_TRUE(run_until([&] { return answers.ok.size() == 1; }));
        EXPECT_TRUE(answers.ok[0]) << answers.why[0];
        EXPECT_EQ(client->state(), second ? qb::io::connection_state::ready : qb::io::connection_state::down);
        EXPECT_EQ(client->uri().source(), to->uri().source());
    }
}

// Awaited while the client reconnects, it is refused as any connect made there.
TYPED_TEST(ConnectOfEachClient, AConnectMadeOnAReadyClientAndAwaitedWhileItReconnectsIsRefused) {
    FakeRedis server;
    auto      client = make_client<TypeParam>(server.uri());
    auto      first  = this->connected(*client, server);
    ASSERT_TRUE(first);
    client->with_auth("s3cret"); // the next link's handshake waits for an answer
    client->enable_auto_reconnect(qb::redis::RetryPolicy{}.with_max_attempts(1));
    Answers answers;
    qb::io::async::coro_scheduler().spawn(
        connect_after(client.get(), server.uri(), [&] { return client->state() == qb::io::connection_state::handshaking; }, &answers));
    settle(20ms); // it is made
    first->sock.disconnect();
    auto second = server.accept();
    ASSERT_TRUE(second);
    ASSERT_TRUE(run_until([&] { return answers.ok.size() == 1; }));
    EXPECT_FALSE(answers.ok[0]) << "the client is not ready";
    EXPECT_EQ(answers.why[0], "a connection, a handshake or a run is already in progress");
    client->disconnect();
}

// The callback form answers from the loop, and the session it found at the call may be gone by then: `true` is told of a
// client that is still ready with that session.
TYPED_TEST(ConnectOfEachClient, ACallbackIsNotToldTrueOfASessionEndedBeforeItIsCalled) {
    FakeRedis server;
    auto      client = make_client<TypeParam>(server.uri());
    auto      first  = this->connected(*client, server);
    ASSERT_TRUE(first);

    std::optional<bool> plain, own, next;
    client->connect([&](bool ok) { plain = ok; });
    client->connect([&](bool ok) { own = ok; }, server.uri());
    client->disconnect();
    client->connect([&](bool ok) { next = ok; }); // the next lifecycle's: it is told of its own session
    auto second = server.accept();
    ASSERT_TRUE(second);
    ASSERT_TRUE(run_until([&] { return plain && own && next; }));
    EXPECT_FALSE(*plain) << "connect(callback), then disconnect()";
    EXPECT_FALSE(*own) << "connect(callback, uri), then disconnect()";
    EXPECT_TRUE(*next);

    plain.reset();
    client->connect([&](bool ok) { plain = ok; });
    client.reset(); // the callback is the client's: it is never called
    settle(20ms);
    EXPECT_FALSE(plain.has_value());
}

// The command timeout falls under a handler that runs the loop: the link is dropped, and its end waits for that handler. The
// client is ready no more, and no form answers `true` there.
TEST_F(ReconnectContract, NoConnectIsToldTrueOnceTheCommandTimeoutHasDroppedTheLink) {
    FakeRedis server;
    Client    client{server.uri()};
    auto      verdict = start_connect(client);
    auto      peer    = server.accept();
    ASSERT_TRUE(peer);
    ASSERT_TRUE(run_until([&] { return verdict->has_value(); }));
    client.set_command_timeout(50ms);

    std::optional<bool> told, awaited, awaited_own, retried;
    Outcome             unanswered;
    client.command<std::string>(
        [&](qb::redis::Reply<std::string> &&) {
            settle(300ms); // the timeout of the second command falls
            client.connect([&](bool ok) { told = ok; });
            awaited     = qb::io::async::run_sync(client.connect());
            awaited_own = qb::io::async::run_sync(client.connect(client.uri()));
            retried     = qb::io::async::run_sync(client.connect_with_retry(qb::redis::RetryPolicy{}.with_max_attempts(1)));
        },
        "GET", "a");
    client.command<std::string>(unanswered.sink(), "GET", "b");
    ASSERT_EQ(peer->expect(2).size(), 2u);
    peer->send(bulk("va"));
    ASSERT_TRUE(run_until([&] { return told && unanswered.calls == 1; }));
    EXPECT_EQ(unanswered.error, "command timed out");
    EXPECT_FALSE(*told);
    EXPECT_FALSE(*awaited);
    EXPECT_FALSE(*awaited_own);
    EXPECT_FALSE(*retried);
    EXPECT_EQ(client.state(), qb::io::connection_state::down);
}

// ---------------------------------------------------------------------------------------- QB-1284: why a connect failed

TEST_F(ReconnectContract, AConnectThatReachedNothingSaysTheTransportsError) {
    Client client{dead_uri()};
    {
        const auto unawaited = client.connect();
        EXPECT_FALSE(unawaited.error()) << "nothing was asked yet";
        EXPECT_TRUE(unawaited.message().empty());
    }
    Why why;
    qb::io::async::coro_scheduler().spawn(connect_and_ask(&client, &why));
    // The client bounds its attempt itself, at 3 s: how soon a closed port refuses is the platform's.
    ASSERT_TRUE(run_until([&] { return why.ok.has_value(); }, 10000ms));
    EXPECT_FALSE(*why.ok);
    EXPECT_TRUE(static_cast<bool>(why.error)) << "the transport failed: its error is the connect's";
    EXPECT_EQ(why.message.rfind("connect failed -- the attempt: connection / TLS handshake failed", 0), 0u) << why.message;
    EXPECT_EQ(client.down_reason(), qb::io::down_reason::peer);
}

TEST_F(ReconnectContract, AConnectWhoseHandshakeIsRefusedSaysTheServersAnswer) {
    FakeRedis server;
    Client    client{server.uri()};
    client.with_auth("wrong");
    Why why;
    qb::io::async::coro_scheduler().spawn(connect_and_ask(&client, &why));
    auto peer = server.accept();
    ASSERT_TRUE(peer);
    ASSERT_EQ(peer->expect(1).size(), 1u);
    peer->send("-WRONGPASS invalid username-password pair\r\n");
    ASSERT_TRUE(run_until([&] { return why.ok.has_value(); }));
    EXPECT_FALSE(*why.ok);
    EXPECT_FALSE(why.error) << "the transport connected: the refusal is the server's";
    EXPECT_EQ(why.message, "handshake refused: WRONGPASS invalid username-password pair");
    EXPECT_EQ(client.down_reason(), qb::io::down_reason::handshake_refused);
}

TEST_F(ReconnectContract, AConnectWhoseHandshakeDoesNotEndSaysItTimedOut) {
    FakeRedis server;
    Client    client{server.uri()};
    client.with_auth("s3cret");
    Why why;
    qb::io::async::coro_scheduler().spawn(connect_and_ask(&client, &why, qb::duration{200ms}));
    auto peer = server.accept();
    ASSERT_TRUE(peer);
    ASSERT_EQ(peer->expect(1).size(), 1u); // AUTH, never answered
    ASSERT_TRUE(run_until([&] { return why.ok.has_value(); }));
    EXPECT_FALSE(*why.ok);
    EXPECT_FALSE(why.error);
    EXPECT_EQ(why.message, "connect failed -- the attempt: handshake timed out");
}

TEST_F(ReconnectContract, AConnectSupersededByADisconnectSaysSo) {
    FakeRedis server;
    Client    client{server.uri()};
    client.with_auth("s3cret");
    Why why;
    qb::io::async::coro_scheduler().spawn(connect_and_ask(&client, &why));
    auto peer = server.accept();
    ASSERT_TRUE(peer);
    ASSERT_EQ(peer->expect(1).size(), 1u);
    client.disconnect();
    ASSERT_TRUE(run_until([&] { return why.ok.has_value(); }));
    EXPECT_FALSE(*why.ok);
    EXPECT_FALSE(why.error);
    EXPECT_EQ(why.message, "disconnected");
}

// A refusal of the call itself has no error of a transport: an attempt in progress, another address on a ready client.
TEST_F(ReconnectContract, AConnectRefusedAtOnceSaysWhyAndNoTransportError) {
    FakeRedis server, other;
    Client    client{server.uri()};
    client.with_auth("s3cret");
    auto verdict = start_connect(client);
    auto peer    = server.accept();
    ASSERT_TRUE(peer);
    ASSERT_EQ(peer->expect(1).size(), 1u);

    Why busy, busy_elsewhere;
    qb::io::async::coro_scheduler().spawn(connect_and_ask(&client, &busy));
    qb::io::async::coro_scheduler().spawn(connect_and_ask(&client, &busy_elsewhere, other.uri()));
    ASSERT_TRUE(run_until([&] { return busy.ok.has_value() && busy_elsewhere.ok.has_value(); }));
    EXPECT_FALSE(*busy.ok);
    EXPECT_FALSE(busy.error);
    EXPECT_EQ(busy.message, "a connection, a handshake or a run is already in progress");
    EXPECT_FALSE(*busy_elsewhere.ok);
    EXPECT_EQ(busy_elsewhere.message, busy.message);

    peer->send(kOk);
    ASSERT_TRUE(run_until([&] { return verdict->has_value(); }));
    ASSERT_TRUE(**verdict);
    Why ready, elsewhere;
    qb::io::async::coro_scheduler().spawn(connect_and_ask(&client, &ready));
    qb::io::async::coro_scheduler().spawn(connect_and_ask(&client, &elsewhere, other.uri()));
    ASSERT_TRUE(run_until([&] { return ready.ok.has_value() && elsewhere.ok.has_value(); }));
    EXPECT_TRUE(*ready.ok);
    EXPECT_FALSE(ready.error);
    EXPECT_TRUE(ready.message.empty()) << ready.message;
    EXPECT_FALSE(*elsewhere.ok);
    EXPECT_FALSE(elsewhere.error);
    EXPECT_EQ(elsewhere.message, "the client is ready for another address (port differs): the session is left as it is");
    EXPECT_EQ(client.state(), qb::io::connection_state::ready);
}

// What ends the client down after a connect was answered is no word on that connect.
TEST_F(ReconnectContract, AConnectThatAnsweredTrueSaysNothingOfALaterLoss) {
    FakeRedis server;
    Client    client{server.uri()};
    bool      answered = false, read = false;
    Why       why;
    qb::io::async::coro_scheduler().spawn([&]() -> qb::io::async::task<void> {
        auto connecting = client.connect();
        why.ok          = co_await connecting;
        answered        = true;
        while (client.state() != qb::io::connection_state::down)
            co_await qb::io::async::sleep(5ms);
        why.error   = connecting.error();
        why.message = connecting.message();
        read        = true;
    });
    auto peer = server.accept();
    ASSERT_TRUE(peer);
    ASSERT_TRUE(run_until([&] { return answered; }));
    ASSERT_TRUE(*why.ok);
    peer->sock.disconnect(); // no run armed: the client goes down
    ASSERT_TRUE(run_until([&] { return read; }));
    EXPECT_FALSE(why.error);
    EXPECT_TRUE(why.message.empty()) << why.message;
}

// ---------------------------------------------------------------------------------------- QB-1284: enable_auto_reconnect()

TEST_F(ReconnectContract, EnableAutoReconnectHasTheTypeItHasIn330) {
    EXPECT_TRUE(arms_as_in_330<Client>) << "a pointer to it as a function that throws nothing is no longer made";
    EXPECT_TRUE(arms_as_in_330<qb::redis::tcp::cb_consumer>);
    EXPECT_TRUE(arms_as_in_330<qb::redis::tcp::co_consumer>);
    EXPECT_TRUE(noexcept(std::declval<Client &>().enable_auto_reconnect(std::declval<qb::redis::RetryPolicy>())));
    EXPECT_TRUE(noexcept(std::declval<Client &>().disable_auto_reconnect()));
}
