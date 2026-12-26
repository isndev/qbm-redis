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
 * @file tests/system/connection/callback-ends-in-the-loop.cpp
 * @brief A callback that owns the last reference to its client, and is called and ended by the loop.
 *
 * `client->get([keep = std::move(client)](auto &&) {}, "k")` is an ordinary program: the client lives as long as its last
 * command. The callback destroys nothing; its end does. The reply is told from inside the client's read, whose frames go on
 * with the client once the callback has returned, so a callable of the client that ends there ends when the read is over.
 *
 * Each case is one way for a callable to end: its answer, a failure, a setter that replaces it. The client is made with `new`
 * and really freed. Under ASan a read of it stops the case; elsewhere its storage is filled, and must stay as it was filled.
 */

#include <gtest/gtest.h>
#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <list>
#include <memory>
#include <new>
#include <optional>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>
#include <qb/io/async.h>
#include <qb/io/async/coroutine.h>
#include <qb/io/tcp/listener.h>
#include <qb/io/tcp/socket.h>
#include <qbm/redis/redis.h>

#if defined(__SANITIZE_ADDRESS__)
#define QBM_ENDS_ASAN 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define QBM_ENDS_ASAN 1
#endif
#endif
#ifndef QBM_ENDS_ASAN
#define QBM_ENDS_ASAN 0
#endif

using namespace std::chrono_literals;

namespace callback_ends_in_the_loop_test {

using Client     = qb::redis::tcp::client;
using CbConsumer = qb::redis::tcp::cb_consumer;
using CoConsumer = qb::redis::tcp::co_consumer;
using Hook       = qb::io::async::task<bool>;

template <typename T>
using Told = void(qb::redis::Reply<T> &&);

/// Reads whole commands and answers each by its name, from the loop the client runs on: a handler that waits is served too.
class Server {
    struct Peer {
        qb::io::tcp::socket socket;
        std::string         in;
        bool                mute = false; ///< between CLIENT REPLY OFF and ON
        bool                met  = false; ///< "loading" and "moved" are refused once on a link
    };
    qb::io::tcp::listener _listener;
    std::list<Peer>       _peers;
    std::shared_ptr<bool> _open = std::make_shared<bool>(true);
    std::string           _refused; ///< the verb a SET of "refuse" names

    void
    turn() {
        qb::io::async::callback(
            [this, open = std::weak_ptr{_open}] {
                if (open.expired())
                    return;
                serve();
                turn();
            },
            1ms);
    }

    /// The next whole command of `in`, taken out of it.
    [[nodiscard]] static std::optional<std::vector<std::string>>
    command(std::string &in) {
        std::size_t at     = 0;
        const auto  number = [&]() -> std::optional<std::size_t> {
            const auto end = in.find("\r\n", at);
            if (end == std::string::npos)
                return std::nullopt;
            const auto value = std::stoul(in.substr(at + 1, end - at - 1));
            at               = end + 2;
            return value;
        };
        const auto count = number();
        if (!count)
            return std::nullopt;
        std::vector<std::string> words;
        while (words.size() < *count) {
            const auto size = number();
            if (!size || in.size() < at + *size + 2)
                return std::nullopt;
            words.push_back(in.substr(at, *size));
            at += *size + 2;
        }
        in.erase(0, at);
        return words;
    }

    /// False: the server ends the link instead of answering.
    [[nodiscard]] bool
    answer(Peer &peer, std::vector<std::string> const &words) {
        const auto say = [&](std::string const &reply) { // to a client that may be gone
            return peer.mute || peer.socket.write(reply.data(), reply.size()) == static_cast<int>(reply.size());
        };
        const auto       &verb = words[0];
        const std::string word = words.size() > 1 ? words[1] : "";
        if (word == "lost")
            return false;
        if (word == "silent")
            return true;
        if (word == "error")
            return say("-ERR no\r\n");
        if (word == "unreadable")
            return say("*0\r\n");
        if (word == "refuse")
            _refused = words[2];
        if (verb == _refused)
            return say("-ERR refused\r\n");
        if (word == "loading" && !std::exchange(peer.met, true))
            return say("-LOADING wait\r\n");
        if (word == "moved" && !std::exchange(peer.met, true))
            return say("-MOVED 1 127.0.0.1:1\r\n");
        if (verb == "CLIENT") {
            peer.mute = words.back() == "OFF";
            return say("+OK\r\n");
        }
        if (verb == "GET")
            return say("$1\r\nv\r\n");
        if (verb == "APPEND")
            return say(":3\r\n");
        if (verb == "PING")
            return say("+PONG\r\n");
        if (verb == "RESET")
            return say("+RESET\r\n");
        if (verb == "BLPOP")
            return say("*-1\r\n");
        if (verb == "EXEC")
            return say("*1\r\n$1\r\nv\r\n");
        if (verb == "SCAN" || verb == "SSCAN")
            return say("*2\r\n$1\r\n0\r\n*1\r\n$1\r\nk\r\n");
        if (verb == "HSCAN" || verb == "ZSCAN")
            return say("*2\r\n$1\r\n0\r\n*2\r\n$1\r\nf\r\n$1\r\n1\r\n");
        if (verb == "HVALS")
            return say("*1\r\n$1\r\nv\r\n");
        if (verb == "CONFIG")
            return say("*2\r\n$9\r\nmaxmemory\r\n$1\r\n0\r\n");
        if (verb == "ROLE")
            return say("*3\r\n$6\r\nmaster\r\n:0\r\n*0\r\n");
        if (verb == "SUBSCRIBE")
            return say("*3\r\n$9\r\nsubscribe\r\n$2\r\nch\r\n:1\r\n") && say("*3\r\n$7\r\nmessage\r\n$2\r\nch\r\n$1\r\nm\r\n");
        if (verb == "UNSUBSCRIBE")
            return say("*3\r\n$11\r\nunsubscribe\r\n$2\r\nch\r\n:0\r\n");
        if (verb == "MONITOR")
            return say("+OK\r\n") && say("+1.0 [0 a] \"PING\"\r\n");
        if (verb == "QUIT")
            return say("+OK\r\n") && false;
        return say("+OK\r\n"); // MULTI, DISCARD, WATCH, SET
    }

public:
    Server() {
        EXPECT_EQ(_listener.listen_v4(0, "127.0.0.1"), qb::io::SocketStatus::Done);
        _listener.set_nonblocking(true);
    }
    [[nodiscard]] qb::io::uri
    uri() const {
        return qb::io::uri{"tcp://127.0.0.1:" + std::to_string(_listener.local_endpoint().port())};
    }
    void
    start() {
        turn();
    }
    void
    serve() {
        while (_listener.accept(_peers.emplace_back().socket) == qb::io::SocketStatus::Done)
            _peers.back().socket.set_nonblocking(true);
        _peers.pop_back();
        for (auto peer = _peers.begin(); peer != _peers.end();) {
            char buffer[1024];
            for (int size; (size = peer->socket.read(buffer, sizeof buffer)) > 0;)
                peer->in.append(buffer, static_cast<std::size_t>(size));
            bool up = true;
            while (up) {
                const auto next = command(peer->in);
                if (!next)
                    break;
                up = answer(*peer, *next);
            }
            peer = up ? std::next(peer) : _peers.erase(peer);
        }
    }
};

/// Where nobody listens.
[[nodiscard]] inline qb::io::uri
nobody() {
    return Server{}.uri();
}

/// The storage of one client, which goes with it under ASan; elsewhere it is filled, and kept to be looked at.
template <typename C>
class Place {
    std::byte *_storage = static_cast<std::byte *>(::operator new(sizeof(C), std::align_val_t{alignof(C)}));
    bool       _gone    = false;

    void
    free() {
        if (_storage)
            ::operator delete(std::exchange(_storage, nullptr), std::align_val_t{alignof(C)});
    }

public:
    Place()              = default;
    Place(Place const &) = delete;
    ~Place() {
        free();
    }
    [[nodiscard]] std::shared_ptr<C>
    client(qb::io::uri uri) {
        return {new (_storage) C(std::move(uri)), [this](C *client) {
                    client->~C();
                    _gone = true;
                    if (QBM_ENDS_ASAN)
                        free();
                    else
                        std::memset(static_cast<void *>(_storage), 0xDB, sizeof(C));
                }};
    }
    [[nodiscard]] bool
    gone() const {
        return _gone;
    }
    [[nodiscard]] bool
    untouched_since() const {
        for (std::size_t i = 0; _storage && i < sizeof(C); ++i)
            if (_storage[i] != std::byte{0xDB})
                return false;
        return true;
    }
};

/// The last reference to a client, in a callable of any signature.
struct Owner {
    std::shared_ptr<void> keep;
    int                  *told;

    void
    operator()(auto &&...) const {
        ++*told;
    }
};

/// What a reply's handler makes its client do before it returns.
template <typename C>
struct Within {
    char const *name;
    int         told; ///< how many times the owner is called
    void (*run)(C &, Owner);
};

class CallbackEndsInTheLoop : public ::testing::Test {
protected:
    std::unique_ptr<Server> server;

    void
    SetUp() override {
        qb::io::async::init();
        server = std::make_unique<Server>();
        server->start();
    }
    template <typename Pred>
    [[nodiscard]] bool
    run_until(Pred &&pred, std::chrono::milliseconds timeout = 10000ms) {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        while (!pred() && std::chrono::steady_clock::now() < deadline)
            qb::io::async::run(EVRUN_NOWAIT);
        return pred();
    }
    void
    connect(auto &client) {
        bool up = false;
        client.connect([&up](bool ok) { up = ok; }, server->uri());
        ASSERT_TRUE(run_until([&] { return up; }));
    }
    /// The client went, and nothing of qb looked at it after.
    template <typename C>
    void
    ends_with(Place<C> const &place) {
        EXPECT_TRUE(run_until([&] { return place.gone(); }));
        for (int pass = 0; pass < 5; ++pass)
            qb::io::async::run(EVRUN_NOWAIT);
        EXPECT_TRUE(place.untouched_since());
    }
    template <typename C>
    void
    ends_after_the_handler(Within<C> const &within) {
        SCOPED_TRACE(within.name);
        Place<C> place;
        auto     owner  = place.client(server->uri());
        C       &client = *owner;
        connect(client);
        int told = 0;
        client.ping([&](auto &&) {
            within.run(client, Owner{std::move(owner), &told});
            EXPECT_EQ(told, within.told);
            EXPECT_FALSE(place.gone()) << "its handler runs";
        });
        ends_with(place);
    }
};

// ---------------------------------------------------------------------------------------------------------------------
// The callback of a command, or of a connect.

struct Case {
    std::string name;
    void (*run)(CallbackEndsInTheLoop &);
};

class ACallbackThatOwnsItsClient
    : public CallbackEndsInTheLoop
    , public ::testing::WithParamInterface<Case> {
public:
    /// `call` gives the client the closure that holds its last reference, itself or in a `std::function`.
    template <typename C, bool Up, typename Signature, bool InFunction>
    void
    ends(auto const &call) {
        Place<C>           place;
        std::shared_ptr<C> owner  = place.client(server->uri());
        C                 &client = *owner;
        if (Up)
            connect(client);
        int  told    = 0;
        auto closure = [keep = std::move(owner), &told](auto &&...) {
            ++told;
        };
        if constexpr (InFunction)
            call(client, std::function<Signature>{std::move(closure)});
        else
            call(client, std::move(closure));
        EXPECT_FALSE(place.gone()) << "the loop has not run";
        ends_with(place);
        EXPECT_GE(told, 1);
    }
};

template <typename Run>
void
add(std::vector<Case> &cases, std::string const &name, Run) {
    cases.push_back({name + "_Closure", [](CallbackEndsInTheLoop &test) { Run{}.template operator()<false>(test); }});
    cases.push_back({name + "_Function", [](CallbackEndsInTheLoop &test) { Run{}.template operator()<true>(test); }});
}

/// `c` is given `cb`, ready or idle.
#define GIVEN(CLIENT, UP, SIGNATURE, ...)                                                                  \
    []<bool in_function>(CallbackEndsInTheLoop &test) {                                                    \
        static_cast<ACallbackThatOwnsItsClient &>(test).template ends<CLIENT, UP, SIGNATURE, in_function>( \
            [](auto &c, auto &&cb) { static_cast<void>(__VA_ARGS__); });                                   \
    }
#define CB std::move(cb)

inline constexpr auto none = [](auto &&...) {
};
using Text   = std::optional<std::string>;
using Fields = qb::redis::scan<qb::unordered_map<std::string, std::string>>;
using Scores = qb::redis::scan<qb::unordered_map<std::string, double>>;
using Pairs  = std::vector<std::pair<std::string, std::string>>;

[[nodiscard]] inline qb::redis::oneway_batch
one_command() {
    qb::redis::oneway_batch batch;
    EXPECT_FALSE(batch.add("SET", "k", "v").has_value());
    return batch;
}
[[nodiscard]] inline qb::redis::command_retry
at_once() {
    qb::redis::command_retry retry;
    retry.backoff.with_initial_delay(1ms);
    return retry;
}
inline Client *
nowhere(std::string const &, std::uint16_t) {
    return nullptr;
}

[[nodiscard]] std::vector<Case>
cases() {
    std::vector<Case> all;
    // A command, by the way it ends.
    add(all, "Get", GIVEN(Client, true, Told<Text>, c.get(CB, "k")));
    add(all, "GetAnsweredByAnError", GIVEN(Client, true, Told<Text>, c.get(CB, "error")));
    add(all, "GetWithAnotherBehind", GIVEN(Client, true, Told<Text>, c.get(CB, "k").get(none, "k")));
    add(all, "GetWithAnotherBefore", GIVEN(Client, true, Told<Text>, c.get(none, "k").get(CB, "k")));
    add(all, "GetWhoseLinkIsLost", GIVEN(Client, true, Told<Text>, c.get(CB, "lost")));
    add(all, "GetWhoseTimeIsOver", GIVEN(Client, true, Told<Text>, c.set_command_timeout(100ms), c.get(CB, "silent")));
    add(all, "GetHeldForAConnect", GIVEN(Client, false, Told<Text>, c.connect(none), c.get(CB, "k")));
    add(all, "GetHeldForAConnectThatFails", GIVEN(Client, false, Told<Text>, c.connect(none, nobody()), c.get(CB, "k")));

    // The client's commands.
    add(all, "Append", GIVEN(Client, true, Told<long long>, c.append(CB, "k", "v")));
    add(all, "Command", GIVEN(Client, true, Told<std::string>, c.template command<std::string>(CB, std::string("PING"))));
    add(all, "Blpop", GIVEN(Client, true, Told<Text>, c.template command<Text>(CB, std::string("BLPOP"), "k", "1")));
    add(all, "Multi", GIVEN(Client, true, Told<qb::redis::status>, c.multi(CB)));
    add(all, "GetInMulti", GIVEN(Client, true, Told<Text>, c.multi(none), c.get(CB, "k"), c.template exec<std::string>(none)));
    add(all, "Exec", GIVEN(Client, true, Told<std::vector<std::string>>, c.multi(none), c.get(none, "k"), c.template exec<std::string>(CB)));
    add(all, "Discard", GIVEN(Client, true, Told<qb::redis::status>, c.multi(none), c.discard(CB)));
    add(all, "Watch", GIVEN(Client, true, Told<qb::redis::status>, c.watch(CB, "k")));
    add(all, "Reset", GIVEN(Client, true, Told<qb::redis::status>, c.reset(CB)));
    add(all, "Monitor", GIVEN(Client, true, Told<std::string>, c.monitor(CB), c.reset(none)));
    add(all, "MonitorWhoseLinkIsLost", GIVEN(Client, true, Told<std::string>, c.monitor(CB), c.quit(none)));
    add(all, "MonitorThatIsRefused", GIVEN(Client, true, Told<std::string>, c.set(none, "refuse", "MONITOR"), c.monitor(CB)));
    add(all, "MonitorThenReset", GIVEN(Client, true, Told<qb::redis::status>, c.monitor(none), c.reset(CB)));
    add(all, "Scan", GIVEN(Client, true, Told<qb::redis::scan<>>, c.scan(CB, "k*")));
    add(all, "Hscan", GIVEN(Client, true, Told<Fields>, c.hscan(CB, "k")));
    add(all, "Sscan", GIVEN(Client, true, Told<qb::redis::scan<>>, c.sscan(CB, "k")));
    add(all, "Zscan", GIVEN(Client, true, Told<Scores>, c.zscan(CB, "k")));
    add(all, "HvalsOfSeveral", GIVEN(Client, true, Told<std::vector<std::string>>, c.hvals(CB, std::vector<std::string>{"a", "b"})));
    add(all, "ConfigGet", GIVEN(Client, true, Told<Pairs>, c.config_get(CB, "maxmemory")));
    add(all, "Role", GIVEN(Client, true, Told<qb::json>, c.role(CB)));
    add(all, "SendOneway", GIVEN(Client, true, Told<qb::redis::oneway_result>, c.send_oneway(CB, one_command())));
    add(all, "Pipeline",
        GIVEN(Client, true, Told<std::string>, qb::redis::tcp::pipeline{c}.template command<std::string>(CB, std::string("PING"))));
    add(all, "RetryingGet", GIVEN(Client, true, Told<Text>, c.retrying().get(CB, "k")));
    add(all, "RetryingGetThatIsRetried", GIVEN(Client, true, Told<Text>, c.retrying(at_once()).get(CB, "loading")));
    // Two callables of one read, the first of which the client keeps for another attempt.
    add(all, "RetryingGetWithAnotherBehind",
        GIVEN(Client, true, Told<Text>, c.retrying(at_once()).get(CB, "loading"), c.get([kept = std::make_shared<int>(0)](auto &&) {}, "k")));
    add(all, "RedirectedAppend", GIVEN(Client, true, Told<long long>, c.following_redirects(nowhere).append(CB, "k", "v")));
    add(all, "RedirectedAppendThatIsSentOn",
        GIVEN(Client, true, Told<long long>,
              c.following_redirects([&c](std::string const &, std::uint16_t) { return &c; }).append(CB, "moved", "v")));

    // A connect.
    add(all, "Connect", GIVEN(Client, false, void(bool), c.connect(CB)));
    add(all, "ConnectRefused", GIVEN(Client, false, void(bool), c.connect(CB, nobody())));

    // The consumers.
    add(all, "ConsumerConnect", GIVEN(CbConsumer, false, void(bool), c.connect(CB)));
    add(all, "ConsumerPing", GIVEN(CbConsumer, true, Told<std::string>, c.ping(CB)));
    add(all, "ConsumerPingWhoseLinkIsLost", GIVEN(CoConsumer, true, Told<std::string>, c.ping(CB, "lost")));
    add(all, "ConsumerPingWhoseReplyIsUnreadable", GIVEN(CbConsumer, true, Told<std::string>, c.ping(CB, "unreadable")));
    add(all, "ConsumerReset", GIVEN(CbConsumer, true, Told<qb::redis::status>, c.reset(CB)));
    add(all, "Subscribe", GIVEN(CbConsumer, true, Told<qb::redis::subscription>, c.subscribe(CB, "ch")));
    add(all, "CoroutineConsumerSubscribe", GIVEN(CoConsumer, true, Told<qb::redis::subscription>, c.subscribe(CB, "ch")));
    add(all, "Unsubscribe", GIVEN(CbConsumer, true, Told<qb::redis::subscription>, c.subscribe(none, "ch"), c.unsubscribe(CB, "ch")));
    return all;
}

TEST_P(ACallbackThatOwnsItsClient, EndsItOnceTheClientHasReturned) {
    GetParam().run(*this);
}

INSTANTIATE_TEST_SUITE_P(Ends, ACallbackThatOwnsItsClient, ::testing::ValuesIn(cases()), [](auto const &info) { return info.param.name; });

// ---------------------------------------------------------------------------------------------------------------------
// What a client keeps for longer than a command, replaced by a reply's handler: the setter runs under the client's read.

template <typename C>
struct Kept {
    char const *name;
    void (*keep)(C &, std::function<void()>);
    void (*drop)(C &);
};

/// A callable of any signature that keeps what `f` keeps.
[[nodiscard]] inline auto
holds(std::function<void()> f) {
    return [f = std::move(f)](auto &&...) {
    };
}
[[nodiscard]] inline qb::io::reconnect_policy
policy(std::function<void()> f) {
    qb::io::reconnect_policy policy;
    policy.on_retry = holds(std::move(f));
    return policy;
}
template <typename C>
[[nodiscard]] typename C::handshake_hook
handshake(std::function<void()> f) {
    return [f = std::move(f)](typename C::handshake_client &) -> Hook {
        co_return true;
    };
}

template <typename C>
void
replaced_by_a_handler(CallbackEndsInTheLoop &, auto const &with) {
    const Kept<C> connection[] = {
        {"on_connected", [](C &c, auto f) { c.on_connected(holds(std::move(f))); }, [](C &c) { c.on_connected(none); }},
        {"on_disconnected", [](C &c, auto f) { c.on_disconnected(holds(std::move(f))); }, [](C &c) { c.on_disconnected(none); }},
        {"on_down", [](C &c, auto f) { c.on_down(holds(std::move(f))); }, [](C &c) { c.on_down(none); }},
        {"enable_auto_reconnect", [](C &c, auto f) { c.enable_auto_reconnect(policy(std::move(f))); },
         [](C &c) { c.enable_auto_reconnect({}); }},
        {"disable_auto_reconnect", [](C &c, auto f) { c.enable_auto_reconnect(policy(std::move(f))); },
         [](C &c) { c.disable_auto_reconnect(); }},
        {"set_handshake", [](C &c, auto f) { c.set_handshake(handshake<C>(std::move(f))); }, [](C &c) { c.set_handshake(handshake<C>({})); }},
        {"no handshake", [](C &c, auto f) { c.set_handshake(handshake<C>(std::move(f))); }, [](C &c) { c.set_handshake({}); }},
    };
    for (auto const &one : connection)
        with(one);
}

TEST_F(CallbackEndsInTheLoop, WhatAReplysHandlerReplacesEndsOnceTheReadIsOver) {
    const auto with = [this](Kept<Client> const &hook) {
        SCOPED_TRACE(hook.name);
        Place<Client> place;
        auto          owner  = place.client(server->uri());
        Client       &client = *owner;
        connect(client);
        hook.keep(client, [keep = std::move(owner)] {});
        client.get(
            [&](auto &&) {
                hook.drop(client);
                EXPECT_FALSE(place.gone()) << "its handler runs";
            },
            "k");
        ends_with(place);
    };
    replaced_by_a_handler<Client>(*this, with);
    with(
        {"on_command_complete", [](Client &c, auto f) { c.on_command_complete(holds(std::move(f))); },
         [](Client &c) { c.on_command_complete(none); }});
    with(
        {"no on_command_complete", [](Client &c, auto f) { c.on_command_complete(holds(std::move(f))); },
         [](Client &c) { c.on_command_complete({}); }});
}

// A reply's handler lets go of what the client held: a hook that owns the client, then the on_retry of its policy, then
// the on_retry of the policy it had just armed. Once the read is over the hook ends, and the client with it; each on_retry
// ends after it, once, in a place that is not the client's (ASan): arming a policy keeps its on_retry where no memory is
// asked, which is not in the client (Huly QB-1284).
TEST_F(CallbackEndsInTheLoop, TheOnRetriesLeftInTheReadOfAClientThatEndsFirstEndAfterIt) {
    Place<Client> place;
    auto          owner  = place.client(server->uri());
    Client       &client = *owner;
    connect(client);
    // What each on_retry holds: its count says whether that on_retry has ended.
    const auto first = std::make_shared<int>(0), second = std::make_shared<int>(0);
    client.on_connected(holds([keep = std::move(owner)] {}));
    client.enable_auto_reconnect(policy([first] {}));
    ASSERT_EQ(first.use_count(), 2);
    client.get(
        [&](auto &&) {
            client.on_connected(none);
            client.enable_auto_reconnect(policy([second] {})); // leaves the first
            client.enable_auto_reconnect({});                  // and the second: two left in one read
            EXPECT_FALSE(place.gone()) << "its handler runs";
            EXPECT_EQ(first.use_count(), 2) << "an on_retry ended inside the read";
            EXPECT_EQ(second.use_count(), 2) << "an on_retry ended inside the read";
        },
        "k");
    ends_with(place);
    EXPECT_EQ(first.use_count(), 1) << "the on_retry the handler left did not end";
    EXPECT_EQ(second.use_count(), 1) << "the on_retry the handler left did not end";
}

TEST_F(CallbackEndsInTheLoop, WhatAConsumersHandlerReplacesEndsOnceTheReadIsOver) {
    const auto with = [this]<typename C>(Kept<C> const &hook) {
        SCOPED_TRACE(hook.name);
        Place<C> place;
        auto     owner  = place.client(server->uri());
        C       &client = *owner;
        connect(client);
        hook.keep(client, [keep = std::move(owner)] {});
        client.ping([&](auto &&) {
            hook.drop(client);
            EXPECT_FALSE(place.gone()) << "its handler runs";
        });
        ends_with(place);
    };
    replaced_by_a_handler<CbConsumer>(*this, with);
    with(Kept<CbConsumer>{"on_gap", [](CbConsumer &c, auto f) { c.on_gap(holds(std::move(f))); }, [](CbConsumer &c) { c.on_gap(none); }});
    with(Kept<CbConsumer>{"no on_gap", [](CbConsumer &c, auto f) { c.on_gap(holds(std::move(f))); }, [](CbConsumer &c) { c.on_gap({}); }});
    with(Kept<CbConsumer>{
        "on_message", [](CbConsumer &c, auto f) { c.on_message(holds(std::move(f))); }, [](CbConsumer &c) { c.on_message(none); }
    });
    with(Kept<CbConsumer>{"on_error", [](CbConsumer &c, auto f) { c.on_error(holds(std::move(f))); }, [](CbConsumer &c) { c.on_error(none); }});
    with(Kept<CoConsumer>{
        "on_message_dropped", [](CoConsumer &c, auto f) { c.on_message_dropped(holds(std::move(f))); },
        [](CoConsumer &c) { c.on_message_dropped(none); }
    });
    with(Kept<CoConsumer>{
        "no on_message_dropped", [](CoConsumer &c, auto f) { c.on_message_dropped(holds(std::move(f))); },
        [](CoConsumer &c) { c.on_message_dropped({}); }
    });
}

TEST_F(CallbackEndsInTheLoop, WhatAViewWasGivenEndsWithItsCommandOnceTheReadIsOver) {
    const auto with = [this](char const *name, auto const &call) {
        SCOPED_TRACE(name);
        Place<Client> place;
        auto          owner  = place.client(server->uri());
        Client       &client = *owner;
        connect(client);
        call(client, [keep = std::move(owner)](auto &&...) { return keep.get(); });
        EXPECT_FALSE(place.gone()) << "the loop has not run";
        ends_with(place);
    };
    for (char const *key : {"k", "loading"})
        with(key, [key](Client &client, auto keeps) {
            auto retry             = at_once();
            retry.backoff.on_retry = [keeps = std::move(keeps)](int, qb::duration) {
                static_cast<void>(keeps());
            };
            client.retrying(std::move(retry)).get(none, key);
        });
    for (char const *key : {"k", "moved"})
        with(key, [key](Client &client, auto keeps) { client.following_redirects(std::move(keeps)).append(none, key, "v"); });
}

TEST_F(CallbackEndsInTheLoop, AMessageCallbackThatReplacesItselfKeepsWhatItHoldsUntilItReturns) {
    Place<CbConsumer> place;
    auto              owner    = place.client(server->uri());
    CbConsumer       &consumer = *owner;
    connect(consumer);
    int        told = 0;
    const auto kept = std::make_shared<int>(7);
    consumer.on_message([&consumer, &told, kept, keep = std::move(owner)](qb::redis::message &&) {
        consumer.on_message(none);
        told = *kept + static_cast<int>(kept.use_count());
    });
    consumer.subscribe(none, "ch");
    ends_with(place);
    EXPECT_EQ(told, 9) << "two owners: the test, and the callback that still runs";
    EXPECT_EQ(kept.use_count(), 1);
}

TEST_F(CallbackEndsInTheLoop, AMessageCallbackToldOfAGapThatReplacesItselfKeepsWhatItHoldsUntilItReturns) {
    CbConsumer consumer{server->uri()};
    connect(consumer);
    consumer.enable_auto_reconnect(at_once().backoff);
    int        told = 0;
    const auto kept = std::make_shared<int>(7);
    consumer.on_message([&consumer, &told, kept](qb::redis::message &&message) {
        if (!message.is_gap())
            return;
        consumer.on_message(none);
        told = *kept + static_cast<int>(kept.use_count());
    });
    consumer.ping(none, "lost");
    ASSERT_TRUE(run_until([&] { return told != 0; }));
    EXPECT_EQ(told, 9) << "two owners: the test, and the callback that still runs";
    EXPECT_EQ(kept.use_count(), 1);
}

TEST_F(CallbackEndsInTheLoop, ACallbackThatThrowsEndsAsAnyOther) {
    Place<Client> place;
    auto          owner  = place.client(server->uri());
    Client       &client = *owner;
    connect(client);
    client.get([keep = std::move(owner)](auto &&) { throw std::runtime_error{"thrown by the callback"}; }, "k");
    ends_with(place);
}

// ---------------------------------------------------------------------------------------------------------------------
// A handler that makes the client tell something before it returns: what ends then ends under its client's read.

/// Another link for what follows, in a handler of the one there is.
template <typename C>
[[nodiscard]] C &
again(C &c) {
    c.disconnect();
    c.connect(none);
    return c;
}

TEST_F(CallbackEndsInTheLoop, WhatAClientTellsWithinAHandlerEndsOnceTheHandlerHasReturned) {
    const Within<Client> rows[] = {
        {"the next link's answer", 1, [](Client &c, Owner f) { again(c).get(std::move(f), "k").await(); }},
        {"the next connect's verdict", 1,
         [](Client &c, Owner f) {
             c.disconnect();
             c.connect(std::move(f));
             c.get(none, "k").await();
         }},
        {"held for a connect that fails", 1,
         [](Client &c, Owner f) {
             c.disconnect();
             c.connect(none, nobody());
             c.get(std::move(f), "k").await();
         }},
        {"refused by a client that is down", 1,
         [](Client &c, Owner f) {
             c.disconnect();
             c.get(std::move(f), "k").await();
         }},
        {"refused by the client", 1, [](Client &c, Owner f) { c.command<std::string>(std::move(f), std::string("MONITOR")); }},
        {"a second monitor", 1, [](Client &c, Owner f) { c.monitor(none).monitor(std::move(f)); }},
        {"a command under a monitor", 1, [](Client &c, Owner f) { c.monitor(none).get(std::move(f), "k"); }},
        {"sent again", 1,
         [](Client &c, Owner f) {
             again(c).retrying(at_once()).get(std::move(f), "loading");
             c.await();
         }},
        {"not sent again, a transaction is open", 1,
         [](Client &c, Owner f) {
             auto retry             = at_once();
             retry.backoff.on_retry = [&c](int, qb::duration) {
                 c.multi(none);
             };
             again(c).retrying(std::move(retry)).get(std::move(f), "loading");
             c.await();
         }},
        {"a view's policy", 1,
         [](Client &c, Owner f) {
             auto retry             = at_once();
             retry.backoff.on_retry = std::move(f);
             again(c).retrying(std::move(retry)).get(none, "loading");
             c.await();
         }},
        {"sent on", 1,
         [](Client &c, Owner f) {
             again(c).following_redirects([&c](std::string const &, std::uint16_t) { return &c; }).append(std::move(f), "moved", "v");
             c.await();
         }},
        {"not sent on, a transaction is open", 1,
         [](Client &c, Owner f) {
             again(c)
                 .following_redirects([&c](std::string const &, std::uint16_t) {
                     c.multi(none);
                     return &c;
                 })
                 .append(std::move(f), "moved", "v");
             c.await();
         }},
        {"a run's policy", 0, [](Client &c, Owner f) {
             c.disconnect();
             auto run             = at_once().backoff;
             run.on_retry         = std::move(f);
             const auto reconnect = [](Client &c, qb::io::reconnect_policy run) -> qb::io::async::task<void> {
                 co_await c.connect_with_retry(std::move(run));
             };
             qb::io::async::coro_scheduler().spawn(reconnect(c, std::move(run)));
             qb::io::async::run(EVRUN_NOWAIT);
             c.get(none, "k").await();
         }},
    };
    for (auto const &row : rows)
        ends_after_the_handler(row);
}

TEST_F(CallbackEndsInTheLoop, WhatAConsumerTellsWithinAHandlerEndsOnceTheHandlerHasReturned) {
    const Within<CbConsumer> rows[] = {
        {"the next link's answer", 1, [](CbConsumer &c, Owner f) { again(c).ping(std::move(f)).await(); }},
        {"held for a connect that fails", 1,
         [](CbConsumer &c, Owner f) {
             c.disconnect();
             c.connect(none, nobody());
             c.subscribe(std::move(f), "ch").await();
         }},
        {"refused by a consumer that is down", 1,
         [](CbConsumer &c, Owner f) {
             c.disconnect();
             c.ping(std::move(f)).await();
         }},
        {"refused by the consumer", 1, [](CbConsumer &c, Owner f) { c.reset(none).subscribe(std::move(f), "ch"); }},
    };
    for (auto const &row : rows)
        ends_after_the_handler(row);
}

// The hook of a connection that a callback of its own handshake ends and replaces: the coroutine that ran it held it last.
TEST_F(CallbackEndsInTheLoop, AHandshakeHookThatEndsWithinAHandlerEndsOnceTheHandlerHasReturned) {
    Place<Client> place;
    auto          owner  = place.client(server->uri());
    Client       &client = *owner;
    bool          waited = false;
    const auto    within = [&](auto &&) {
        again(client).get(none, "k").await();
        waited = true;
        EXPECT_FALSE(place.gone()) << "its handler runs";
    };
    client.set_handshake([&client, within, keep = std::move(owner)](Client::handshake_client &handshake) -> Hook {
        client.set_handshake({});
        handshake.command<std::string>(within, std::string("PING"));
        co_return (co_await handshake.command<std::string>("PING")).ok();
    });
    client.connect(none);
    ends_with(place);
    EXPECT_TRUE(waited);
}

TEST_F(CallbackEndsInTheLoop, WhatWasInFlightFailsWithinAHandlerAndEndsOnceTheHandlerHasReturned) {
    const auto with = [this]<typename C>(std::type_identity<C>) {
        Place<C> place;
        auto     owner  = place.client(server->uri());
        C       &client = *owner;
        connect(client);
        int told = 0;
        client.ping([&](auto &&) {
            client.disconnect();
            client.await();
            EXPECT_EQ(told, 1);
            EXPECT_FALSE(place.gone()) << "its handler runs";
        });
        client.ping([keep = std::move(owner), &told](auto &&reply) { told += !reply.ok(); }, "silent");
        ends_with(place);
    };
    with(std::type_identity<Client>{});
    with(std::type_identity<CbConsumer>{});
}

// A handler that waits for the end of its link, then gives the client a socket: that one is read as any other, although
// nothing the handler had to do with waits for the read to be over.
TEST_F(CallbackEndsInTheLoop, ASocketAdoptedByAHandlerThatWaitedIsReadAsAnyLink) {
    Client client{server->uri()};
    connect(client);
    bool adopted = false;
    client.get(
        [&](auto &&) {
            client.disconnect();
            client.await();
            qb::io::tcp::socket next;
            ASSERT_EQ(next.connect(server->uri()), 0);
            adopted = client.setup_connection(server->uri(), std::move(next));
        },
        "k");
    client.get(none, "silent"); // what the wait is for
    ASSERT_TRUE(run_until([&] { return adopted; }));
    for (int i = 0; i < 3; ++i) {
        std::string told;
        client.get([&](auto &&reply) { told = reply.ok() ? reply.result().value_or("?") : reply.error(); }, "k");
        ASSERT_TRUE(run_until([&] { return !told.empty(); }));
        EXPECT_EQ(told, "v");
    }
}

// The loop may turn while its client reads again, under a handler of that read: what waits then waits for its end too.
TEST_F(CallbackEndsInTheLoop, WhatWaitsForItsEndIsNotEndedUnderALaterRead) {
    struct Kept final : qb::redis::detail::ended_callable {
        bool ended = false;

    private:
        void
        let_go_() noexcept final {
            ended = true;
        }
    } kept;
    qb::redis::detail::ended_callables list;
    const auto                         turn = [&] {
        list.end_in_the_loop();
        list.read_begins();
        qb::io::async::run(EVRUN_NOWAIT);
        return list.read_over();
    };
    list.read_begins();
    list.take(kept);
    ASSERT_TRUE(list.read_over());
    EXPECT_TRUE(turn()) << "it asks again";
    EXPECT_FALSE(kept.ended);
    list.end_in_the_loop();
    qb::io::async::run(EVRUN_NOWAIT);
    EXPECT_TRUE(kept.ended);
    list.read_begins();
    EXPECT_FALSE(list.read_over()) << "nothing waits";
}

// The last outcome of a view's command, told from the loop or by another node, while a handler of its client waits for it.
TEST_F(CallbackEndsInTheLoop, WhatAViewTellsToAWaitingHandlerEndsOnceTheHandlerHasReturned) {
    Client node{server->uri()};
    connect(node);
    node.append(none, "moved", "v").await(); // refused once on a link: the node now answers
    const auto with = [this](char const *name, auto const &call) {
        SCOPED_TRACE(name);
        Place<Client> place;
        auto          owner  = place.client(server->uri());
        Client       &client = *owner;
        int           told   = 0;
        connect(client);
        call(client, Owner{std::move(owner), &told}, [&](auto &&) {
            client.await();
            EXPECT_EQ(told, 1);
            EXPECT_FALSE(place.gone()) << "its handler runs";
        });
        ends_with(place);
    };
    with("not sent again, a transaction is open", [](Client &client, Owner owner, auto waits) {
        auto retry = at_once();
        retry.backoff.with_initial_delay(50ms).with_on_retry([&client, waits](int, qb::duration) { client.multi(none).ping(waits); });
        client.retrying(std::move(retry)).get(std::move(owner), "loading");
    });
    with("answered by another node", [&node](Client &client, Owner owner, auto waits) {
        node.pause_reading();
        client
            .following_redirects([&client, &node, waits](std::string const &, std::uint16_t) {
                client.ping([&node, waits](auto &&reply) {
                    node.resume_reading();
                    waits(reply);
                });
                return &node;
            })
            .append(std::move(owner), "moved", "v");
    });
}

// ---------------------------------------------------------------------------------------------------------------------
// When it ends, for a program that looks.

TEST_F(CallbackEndsInTheLoop, WhatWasToldHasEndedWhenAwaitReturns) {
    Client client{server->uri()};
    connect(client);
    std::weak_ptr<int> held[3];
    for (auto &one : held) {
        auto kept = std::make_shared<int>(0);
        one       = kept;
        client.get([kept = std::move(kept)](auto &&) {}, "k");
    }
    client.await();
    for (auto const &one : held)
        EXPECT_TRUE(one.expired());
}

TEST_F(CallbackEndsInTheLoop, WhatOneReadToldEndsInItsOrderBeforeWhatWasDeferred) {
    struct Log {
        std::vector<std::string> &seen;
        std::string               name;
        ~Log() {
            seen.push_back(name + " ended");
        }
    };
    Client client{server->uri()};
    connect(client);
    std::vector<std::string> seen;
    for (char const *name : {"first", "second"})
        client.get(
            [&seen, name, log = std::shared_ptr<Log>(new Log{seen, name})](auto &&) {
                seen.push_back(std::string{name} + " told");
                qb::io::async::defer([&seen, name] { seen.push_back(std::string{name} + " deferred"); });
            },
            "k");
    ASSERT_TRUE(run_until([&] { return seen.size() == 6; }));
    // Both replies in one read, or one in each: a callback ends after its own call and before what it deferred.
    const auto at = [&](std::string const &what) {
        return std::find(seen.begin(), seen.end(), what) - seen.begin();
    };
    EXPECT_LT(at("first told"), at("second told"));
    EXPECT_LT(at("first ended"), at("second ended"));
    for (std::string const name : {"first", "second"}) {
        EXPECT_LT(at(name + " told"), at(name + " ended"));
        EXPECT_LT(at(name + " ended"), at(name + " deferred"));
    }
}

// Another handler of the same pass destroys the client after its read, before the loop ended what that read told.
TEST_F(CallbackEndsInTheLoop, AClientDestroyedInTheSamePassEndsItsCallbacksWithItself) {
    bool met = false;
    for (int attempt = 0; attempt < 200 && !met; ++attempt) {
        std::unique_ptr<Client> clients[2];
        std::weak_ptr<int>      held[2];
        unsigned                pass[2] = {0, 0};
        int                     told    = 0;
        for (int i : {0, 1}) {
            clients[i] = std::make_unique<Client>(server->uri());
            connect(*clients[i]);
        }
        for (int i : {0, 1}) {
            auto kept = std::make_shared<int>(0);
            held[i]   = kept;
            clients[i]->get(
                [&, i, kept = std::move(kept)](auto &&) {
                    const int other = 1 - i;
                    pass[i]         = qb::io::async::listener::current.loop().iteration();
                    ++told;
                    if (!clients[other] || pass[other] != pass[i])
                        return;
                    met = !held[other].expired();
                    clients[other].reset();
                    EXPECT_TRUE(held[other].expired());
                },
                "k");
        }
        ASSERT_TRUE(run_until([&] { return told == 2; }));
        for (int turn = 0; turn < 3; ++turn)
            qb::io::async::run(EVRUN_NOWAIT);
        EXPECT_TRUE(held[0].expired());
        EXPECT_TRUE(held[1].expired());
    }
    EXPECT_TRUE(met) << "no pass read both clients";
}

} // namespace callback_ends_in_the_loop_test
