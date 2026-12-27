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
 * @file tests/system/connection/callback-ends-in-the-call.cpp
 * @brief A callback that owns the last reference to its client, and ends inside the call it is given to.
 *
 * The call moves the callback to where it is kept, and the one it was moved from may end then: a temporary of the call, or
 * the small target of a `std::function` whose library ends it as it moves it (Microsoft's does). A setter also ends the
 * callable it replaces. When that end lets go of the client, the call reads and writes nothing of the client after it.
 *
 * Each case is one call and one way to give it its callable. It runs once per end that falls inside the call, on a new
 * client each time: the client goes at the first end, then at the second, until the call returns before the next. A move
 * counts as an end, so that every library shows what Microsoft's does.
 */

#include <gtest/gtest.h>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <new>
#include <optional>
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

namespace callback_ends_in_the_call_test {

using Client      = qb::redis::tcp::client;
using CbConsumer  = qb::redis::tcp::cb_consumer;
using CoConsumer  = qb::redis::tcp::co_consumer;
using RetryPolicy = qb::io::reconnect_policy;

template <typename T>
using Told = void(qb::redis::Reply<T> &&);

template <typename Pred>
bool
run_until(Pred &&pred, std::chrono::milliseconds timeout = 5000ms) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (!pred() && std::chrono::steady_clock::now() < deadline)
        qb::io::async::run(EVRUN_NOWAIT);
    return pred();
}

/// The ends that fall inside the call: the one `left` reaches lets go of the client.
struct Ends {
    int                   left  = 0; ///< 0: not counting
    bool                  gone  = false;
    int                   told  = 0;       ///< calls of the callable under test
    void const           *given = nullptr; ///< what the application gave by name: a copy of it is no end
    std::function<void()> let_go;

    void
    one() {
        if (left > 0 && --left == 0) {
            gone = true;
            let_go();
        }
    }
};
inline Ends ends;

/// The part of a callable that acts when it ends, or is moved.
struct Tail {
    Tail() noexcept = default;
    Tail(Tail const &from) noexcept {
        if (&from != ends.given)
            ends.one();
    }
    Tail &
    operator=(Tail const &) noexcept {
        return *this;
    }
    ~Tail() {
        ends.one();
    }
};

template <typename Ret>
struct Callback {
    Tail tail;

    template <typename... X>
    Ret
    operator()(X &&...) const {
        ++ends.told;
        if constexpr (!std::is_void_v<Ret>)
            return Ret{};
    }
};

template <typename Signature>
struct returned;
template <typename Ret, typename... X>
struct returned<Ret(X...)> {
    using type = Ret;
};

enum class Way {
    temporary,     ///< a `std::function` moved in
    named,         ///< a `std::function` given by name
    closure,       ///< the callable itself moved in
    named_closure, ///< the callable itself given by name
    replaced,      ///< the callable the new one takes the place of
};
enum class Where { idle, ready, handshake };

struct Server {
    qb::io::tcp::listener            listener;
    std::vector<qb::io::tcp::socket> peers;
    std::uint16_t                    port = 0;

    Server() {
        EXPECT_EQ(listener.listen_v4(0, "127.0.0.1"), qb::io::SocketStatus::Done);
        listener.set_nonblocking(true);
        port = listener.local_endpoint().port();
    }
    [[nodiscard]] qb::io::uri
    uri() const {
        return qb::io::uri{"tcp://127.0.0.1:" + std::to_string(port)};
    }
    void
    accept() {
        while (listener.accept(peers.emplace_back()) == qb::io::SocketStatus::Done)
            continue;
        peers.pop_back();
    }
};
inline std::unique_ptr<Server> server;

[[nodiscard]] inline qb::io::uri
there() {
    return server->uri();
}

/// One client in a storage of its own, which goes with it under ASan. Elsewhere it is filled, and kept to be looked at.
template <typename C>
class Place {
    std::byte *_storage = static_cast<std::byte *>(::operator new(sizeof(C), std::align_val_t{alignof(C)}));
    C         *_client  = new (_storage) C(there());

public:
    Place()              = default;
    Place(Place const &) = delete;
    ~Place() {
        if (_client)
            end();
        if (_storage)
            ::operator delete(_storage, std::align_val_t{alignof(C)});
    }

    [[nodiscard]] C &
    client() const noexcept {
        return *_client;
    }
    void
    end() {
        std::exchange(_client, nullptr)->~C();
        if (QBM_ENDS_ASAN)
            ::operator delete(std::exchange(_storage, nullptr), std::align_val_t{alignof(C)});
        else
            std::memset(static_cast<void *>(_storage), 0xDB, sizeof(C));
    }
    [[nodiscard]] bool
    untouched_since() const {
        for (std::size_t i = 0; _storage && i < sizeof(C); ++i)
            if (_storage[i] != std::byte{0xDB})
                return false;
        return true;
    }
};

/// How the application holds the callable it gives: as a `std::function`, or as the on_retry of a policy.
template <typename Held, typename Signature>
[[nodiscard]] Held
holding(std::function<Signature> f) {
    Held held;
    if constexpr (requires { held.backoff; })
        held.backoff.on_retry = std::move(f);
    else if constexpr (requires { held.on_retry; })
        held.on_retry = std::move(f);
    else
        held = std::move(f);
    return held;
}
template <typename Signature, typename Held>
[[nodiscard]] std::function<Signature> &
held_in(Held &held) {
    if constexpr (requires { held.backoff; })
        return held.backoff.on_retry;
    else if constexpr (requires { held.on_retry; })
        return held.on_retry;
    else
        return held;
}

/// Give `call` the callable once, the client going at the `nth` end inside the call.
template <Way way, typename Signature, typename Held, typename Target, typename Call>
void
give(Target &target, Call const &call, int const nth) {
    using Ret      = typename returned<Signature>::type;
    using Function = std::function<Signature>;
    using Under    = Callback<Ret>;
    // Only what falls inside the call counts: neither what is made before it nor what the application ends after it.
    const auto counted = [&](auto &&given) {
        ends.told = 0;
        ends.left = nth;
        call(target, std::forward<decltype(given)>(given));
        ends.left = 0;
    };
    ends.given = nullptr;
    if constexpr (way == Way::closure || way == Way::named_closure) {
        Under f;
        if constexpr (way == Way::closure)
            counted(std::move(f));
        else {
            ends.given = &f.tail;
            counted(f);
        }
    } else if constexpr (way == Way::replaced) {
        call(target, holding<Held>(Function{Under{}}));
        Held next = holding<Held>(Function{[](auto &&...) -> Ret {
            if constexpr (!std::is_void_v<Ret>)
                return Ret{};
        }});
        counted(std::move(next));
    } else {
        Held f = holding<Held>(Function{Under{}});
        if constexpr (way == Way::temporary)
            counted(std::move(f));
        else {
            ends.given = &held_in<Signature>(f).template target<Under>()->tail;
            counted(f);
        }
    }
}

/// One client, one call; whether an `nth` end fell inside it.
template <typename C, Way way, Where where, typename Signature, typename Held, typename Call>
[[nodiscard]] bool
ends_inside(Call const &call, int const nth) {
    Place<C> place;
    ends        = Ends{};
    ends.let_go = [&place] {
        place.end();
    };
    C &client = place.client();
    if constexpr (where == Where::handshake) {
        bool ran = false;
        client.set_handshake([&](typename C::handshake_client &handle) -> qb::io::async::task<bool> {
            give<way, Signature, Held>(handle, call, nth);
            ran = true;
            co_return true;
        });
        client.connect([](bool) {}, there());
        EXPECT_TRUE(run_until([&] { return ran; }));
        for (int pass = 0; ends.gone && pass < 3; ++pass)
            qb::io::async::run(EVRUN_NOWAIT); // what the connection still had to run finds no client
    } else {
        if (where == Where::ready) {
            bool up = false;
            client.connect([&up](bool ok) { up = ok; }, there());
            EXPECT_TRUE(run_until([&] { return up; }));
        }
        give<way, Signature, Held>(client, call, nth);
    }
    if (ends.gone) {
        EXPECT_EQ(ends.told, 0) << "a callable whose client went with it is dropped, uncalled";
        EXPECT_TRUE(place.untouched_since()) << "the call wrote where its client was";
    }
    server->accept();
    return ends.gone;
}

/// The ends inside one call given its callable one way: the client goes at each in turn.
template <typename C, Way way, Where where, typename Signature, typename Held, typename Call>
[[nodiscard]] int
each_end(Call const &call) {
    int nth = 1;
    while (nth < 50 && ends_inside<C, way, where, Signature, Held>(call, nth))
        ++nth;
    EXPECT_LT(nth, 50);
    return nth - 1;
}

struct Case {
    std::string name;
    Way         way;
    int (*met)(); ///< runs the case, and says how many ends it met
};

template <Way...>
struct Ways {};
/// A call that copies any callable given by name.
using Any = Ways<Way::temporary, Way::named, Way::closure, Way::named_closure>;
/// A call that owns its callable by qb's rule, which refuses a `std::function` given by name (qb/utility/owned_callable.h).
using Owned = Ways<Way::temporary, Way::closure, Way::named_closure>;
/// A setter that takes a `std::function` by value: moved in, it would end in the caller.
using Setter  = Ways<Way::named, Way::replaced>;
using ByValue = Ways<Way::named>;
/// A setter that is given nothing: what it replaces ends.
using None = Ways<Way::replaced>;
/// A setter that takes it by rvalue reference.
using Sink = Ways<Way::temporary, Way::replaced>;

template <typename Run, Way... ways>
void
add(std::vector<Case> &cases, std::string const &name, Ways<ways...>, Run) {
    static constexpr char const *names[] = {"Temporary", "Named", "Closure", "NamedClosure", "Replaced"};
    (cases.push_back({name + "_" + names[static_cast<int>(ways)], ways, [] { return Run{}.template operator()<ways>(); }}), ...);
}

/// `c` is given `cb` in the last argument, held as a HELD: on a client that is idle, then on one that is ready.
#define GIVEN_AS(CLIENT, SIGNATURE, HELD, ...)                                                                                         \
    []<Way way>() {                                                                                                                    \
        const auto call = [](auto &c, auto &&cb) {                                                                                     \
            static_cast<void>(__VA_ARGS__);                                                                                            \
        };                                                                                                                             \
        return each_end<CLIENT, way, Where::idle, SIGNATURE, HELD>(call) + each_end<CLIENT, way, Where::ready, SIGNATURE, HELD>(call); \
    }
#define GIVEN(CLIENT, SIGNATURE, ...) GIVEN_AS(CLIENT, SIGNATURE, std::function<SIGNATURE>, __VA_ARGS__)
#define WITH_POLICY(POLICY, ...) GIVEN_AS(Client, void(int, qb::duration), POLICY, __VA_ARGS__)
/// `c` is the handle a handshake's hook is given.
#define IN_HANDSHAKE(CLIENT, SIGNATURE, ...)                                                 \
    []<Way way>() {                                                                          \
        return each_end<CLIENT, way, Where::handshake, SIGNATURE, std::function<SIGNATURE>>( \
            [](auto &c, auto &&cb) { static_cast<void>(__VA_ARGS__); });                     \
    }
#define CB std::forward<decltype(cb)>(cb)

using Pairs  = std::vector<std::pair<std::string, std::string>>;
using Fields = qb::redis::scan<qb::unordered_map<std::string, std::string>>;
using Scores = qb::redis::scan<qb::unordered_map<std::string, double>>;
using Hook   = qb::io::async::task<bool>;

[[nodiscard]] inline qb::redis::oneway_batch
one_command() {
    qb::redis::oneway_batch batch;
    EXPECT_FALSE(batch.add("SET", "k", "v").has_value());
    return batch;
}
/// A resolver that knows no node.
inline Client *
nowhere(std::string const &, std::uint16_t) {
    return nullptr;
}
[[nodiscard]] inline Client &
in_multi(Client &client) {
    client.multi([](qb::redis::Reply<qb::redis::status> &&) {});
    return client;
}
inline void
run_to_its_end(qb::io::async::task<bool> task) {
    auto done = std::make_shared<bool>(false);
    qb::io::async::coro_scheduler().spawn([](qb::io::async::task<bool> task, std::shared_ptr<bool> done) -> qb::io::async::task<void> {
        static_cast<void>(co_await std::move(task));
        *done = true;
    }(std::move(task), done));
    EXPECT_TRUE(run_until([&] { return *done; }));
}

[[nodiscard]] std::vector<Case>
cases() {
    std::vector<Case> all;
    add(all, "CommandInfo", Owned{}, GIVEN(Client, Told<qb::json>, c.command_info(CB, std::vector<std::string>{"get"})));
    add(all, "CommandStats", Owned{}, GIVEN(Client, Told<qb::json>, c.command_stats(CB)));
    add(all, "Role", Owned{}, GIVEN(Client, Told<qb::json>, c.role(CB)));
    add(all, "ConsumerReset", Owned{}, GIVEN(CbConsumer, Told<qb::redis::status>, c.reset(CB)));
    add(all, "OnConnected", Setter{}, GIVEN(Client, void(), c.on_connected(CB)));
    add(all, "OnDisconnected", Setter{}, GIVEN(Client, void(qb::io::down_reason), c.on_disconnected(CB)));
    add(all, "OnDown", Setter{}, GIVEN(Client, void(qb::io::down_reason), c.on_down(CB)));

    // The client's commands.
    add(all, "Command", Owned{}, GIVEN(Client, Told<std::string>, c.template command<std::string>(CB, std::string("PING"))));
    add(all, "Get", Owned{}, GIVEN(Client, Told<std::optional<std::string>>, c.get(CB, "k")));
    add(all, "Monitor", Owned{}, GIVEN(Client, Told<std::string>, c.monitor(CB)));
    add(all, "SendOneway", Owned{}, GIVEN(Client, Told<qb::redis::oneway_result>, c.send_oneway(CB, one_command())));
    add(all, "Pipeline", Owned{},
        GIVEN(Client, Told<std::string>, qb::redis::tcp::pipeline{c}.template command<std::string>(CB, std::string("PING"))));
    add(all, "Reset", Owned{}, GIVEN(Client, Told<qb::redis::status>, c.reset(CB)));
    add(all, "Multi", Any{}, GIVEN(Client, Told<qb::redis::status>, c.multi(CB)));
    add(all, "Exec", Any{}, GIVEN(Client, Told<std::vector<std::string>>, c.template exec<std::string>(CB)));
    add(all, "Discard", Any{}, GIVEN(Client, Told<qb::redis::status>, c.discard(CB)));
    add(all, "ConfigGet", Any{}, GIVEN(Client, Told<Pairs>, c.config_get(CB, "maxmemory")));
    add(all, "MemoryUsage", Owned{}, GIVEN(Client, Told<long long>, c.memory_usage(CB, "k")));
    add(all, "LpopSeveral", Owned{}, GIVEN(Client, Told<std::vector<std::string>>, c.lpop(CB, "k", 2)));
    add(all, "RpopSeveral", Owned{}, GIVEN(Client, Told<std::vector<std::string>>, c.rpop(CB, "k", 2)));
    add(all, "Scan", Any{}, GIVEN(Client, Told<qb::redis::scan<>>, c.scan(CB, "k*")));
    add(all, "Hscan", Any{}, GIVEN(Client, Told<Fields>, c.hscan(CB, "k")));
    add(all, "Sscan", Any{}, GIVEN(Client, Told<qb::redis::scan<>>, c.sscan(CB, "k")));
    add(all, "Zscan", Any{}, GIVEN(Client, Told<Scores>, c.zscan(CB, "k")));
    add(all, "HvalsOfSeveral", Any{}, GIVEN(Client, Told<std::vector<std::string>>, c.hvals(CB, std::vector<std::string>{"a", "b"})));

    // Its connection.
    add(all, "Connect", Any{}, GIVEN(Client, void(bool), c.connect(CB, there())));
    add(all, "ConnectTimeout", Any{}, GIVEN(Client, void(bool), c.connect(CB, 3s)));
    add(all, "ConnectWithRetry", ByValue{}, WITH_POLICY(RetryPolicy, run_to_its_end(c.connect_with_retry(CB))));
    add(all, "ConnectWithRetryTo", ByValue{}, WITH_POLICY(RetryPolicy, run_to_its_end(c.connect_with_retry(there(), CB))));
    add(all, "EnableAutoReconnect", Setter{}, WITH_POLICY(RetryPolicy, c.enable_auto_reconnect(CB)));
    add(all, "DisableAutoReconnect", None{}, WITH_POLICY(RetryPolicy, ends.left ? c.disable_auto_reconnect() : c.enable_auto_reconnect(CB)));

    // Its setters, an empty function included.
    add(all, "SetHandshake", Setter{}, GIVEN(Client, Hook(Client::handshake_client &), c.set_handshake(CB)));
    add(all, "OnCommandComplete", Setter{}, GIVEN(Client, void(qb::redis::command_info const &), c.on_command_complete(CB)));
    add(all, "NoHandshake", None{}, GIVEN(Client, Hook(Client::handshake_client &), ends.left ? c.set_handshake({}) : c.set_handshake(CB)));
    add(all, "NoCommandComplete", None{},
        GIVEN(Client, void(qb::redis::command_info const &), ends.left ? c.on_command_complete({}) : c.on_command_complete(CB)));

    // Its views, and what they carry.
    add(all, "Retrying", ByValue{}, WITH_POLICY(qb::redis::command_retry, c.retrying(CB)));
    add(all, "RetryingGet", Owned{}, GIVEN(Client, Told<std::optional<std::string>>, c.retrying().get(CB, "k")));
    add(all, "RetryingAppend", Owned{}, GIVEN(Client, Told<long long>, c.retrying().append(CB, "k", "v"))); // not retried: passed on
    add(all, "RetryingRole", Owned{}, GIVEN(Client, Told<qb::json>, c.retrying().role(CB)));
    add(all, "FollowingRedirects", ByValue{}, GIVEN(Client, Client * (std::string const &, std::uint16_t), c.following_redirects(CB)));
    add(all, "RedirectedAppend", Owned{}, GIVEN(Client, Told<long long>, c.following_redirects(nowhere).append(CB, "k", "v")));
    add(all, "RedirectedInMulti", Owned{}, GIVEN(Client, Told<long long>, in_multi(c).following_redirects(nowhere).append(CB, "k", "v")));
    add(all, "RedirectedConfigGet", Any{}, GIVEN(Client, Told<Pairs>, c.following_redirects(nowhere).config_get(CB, "maxmemory")));

    // The handle of a handshake.
    add(all, "InHandshakeCommand", Owned{}, IN_HANDSHAKE(Client, Told<std::string>, c.template command<std::string>(CB, std::string("PING"))));
    add(all, "InHandshakeGet", Owned{}, IN_HANDSHAKE(Client, Told<std::optional<std::string>>, c.get(CB, "k")));
    add(all, "InHandshakeRole", Owned{}, IN_HANDSHAKE(Client, Told<qb::json>, c.role(CB)));
    add(all, "InHandshakeConsumerPing", Owned{}, IN_HANDSHAKE(CbConsumer, Told<std::string>, c.ping(CB)));
    add(all, "InHandshakeSubscribe", Owned{}, IN_HANDSHAKE(CbConsumer, Told<qb::redis::subscription>, c.subscribe(CB, "k")));

    // The consumers.
    add(all, "ConsumerConnect", Any{}, GIVEN(CoConsumer, void(bool), c.connect(CB, there())));
    add(all, "ConsumerPing", Owned{}, GIVEN(CoConsumer, Told<std::string>, c.ping(CB)));
    add(all, "Subscribe", Owned{}, GIVEN(CbConsumer, Told<qb::redis::subscription>, c.subscribe(CB, "k")));
    add(all, "Psubscribe", Owned{}, GIVEN(CoConsumer, Told<qb::redis::subscription>, c.psubscribe(CB, "k*")));
    add(all, "Unsubscribe", Owned{}, GIVEN(CbConsumer, Told<qb::redis::subscription>, c.unsubscribe(CB)));
    add(all, "OnMessage", Sink{}, GIVEN(CbConsumer, void(qb::redis::message &&), c.on_message(CB)));
    add(all, "OnError", Sink{}, GIVEN(CbConsumer, void(qb::redis::error &&), c.on_error(CB)));
    add(all, "OnGap", Setter{}, GIVEN(CbConsumer, void(qb::io::gap_info const &), c.on_gap(CB)));
    add(all, "OnMessageDropped", Setter{}, GIVEN(CoConsumer, void(qb::redis::message &&), c.on_message_dropped(CB)));
    add(all, "NoMessage", None{}, GIVEN(CbConsumer, void(qb::redis::message &&), ends.left ? c.on_message({}) : c.on_message(CB)));
    add(all, "NoGap", None{}, GIVEN(CbConsumer, void(qb::io::gap_info const &), ends.left ? c.on_gap({}) : c.on_gap(CB)));
    add(all, "NoMessageDropped", None{},
        GIVEN(CoConsumer, void(qb::redis::message &&), ends.left ? c.on_message_dropped({}) : c.on_message_dropped(CB)));
    return all;
}

class CallbackEndsInTheCall : public ::testing::TestWithParam<Case> {
protected:
    void
    SetUp() override {
        qb::io::async::init();
        server = std::make_unique<Server>();
    }
    void
    TearDown() override {
        for (int pass = 0; pass < 5; ++pass)
            qb::io::async::run(EVRUN_NOWAIT);
        ends = Ends{};
        server.reset();
    }
};

TEST_P(CallbackEndsInTheCall, NothingOfTheClientIsReadOrWrittenAfter) {
    const int met = GetParam().met();
    if (GetParam().way == Way::closure || GetParam().way == Way::replaced) {
        EXPECT_GT(met, 0) << "no end fell inside the call: nothing was tried";
    }
}

INSTANTIATE_TEST_SUITE_P(Calls, CallbackEndsInTheCall, ::testing::ValuesIn(cases()), [](auto const &info) { return info.param.name; });

// A handshake hook runs from a copy of its own. One that takes itself off its client leaves that copy the last to hold what
// it owns: the copy ends once nothing of the client is left to read.
template <typename C>
class AHandshakeHookThatRemovesItself : public ::testing::Test {};
using ClientAndConsumer = ::testing::Types<Client, CbConsumer>;
TYPED_TEST_SUITE(AHandshakeHookThatRemovesItself, ClientAndConsumer);

TYPED_TEST(AHandshakeHookThatRemovesItself, EndsWithItsClientOnceNothingIsLeftToRead) {
    qb::io::async::init();
    server = std::make_unique<Server>();
    Place<TypeParam> place;
    bool             gone = false;
    {
        const std::shared_ptr<void> owner{static_cast<void *>(&place), [&](void *) {
                                              place.end();
                                              gone = true;
                                          }};
        TypeParam                  &client = place.client();
        client.set_handshake([owner, &client](typename TypeParam::handshake_client &) -> Hook {
            client.set_handshake({});
            co_return true;
        });
        client.connect([](bool) {}, there());
    }
    EXPECT_FALSE(gone) << "the client's hook owns it";
    EXPECT_TRUE(run_until([&] { return gone; }));
    for (int pass = 0; pass < 5; ++pass)
        qb::io::async::run(EVRUN_NOWAIT);
    EXPECT_TRUE(place.untouched_since());
    server.reset();
}

// A hook runs from a share of its own: one that takes itself off its client keeps what it holds until it returns.
class AHookThatTakesItselfOff : public ::testing::Test {
protected:
    int  _told = 0;
    long _held = 0; ///< the owners of what the hook holds, read by the hook after it was taken off

    void
    SetUp() override {
        qb::io::async::init();
        server = std::make_unique<Server>();
    }
    void
    TearDown() override {
        server.reset();
    }
    template <typename Off>
    [[nodiscard]] auto
    hook(Off off) {
        return [this, off, kept = std::make_shared<int>(0)](auto &&...) {
            off();
            ++_told;
            _held = kept.use_count();
        };
    }
    void
    connected(auto &client) {
        bool up = false;
        client.connect([&up](bool ok) { up = ok; }, there());
        EXPECT_TRUE(run_until([&] { return up; }));
        server->accept();
    }
    void
    told_once() {
        EXPECT_TRUE(run_until([&] { return _told > 0; }));
        EXPECT_EQ(_told, 1);
        EXPECT_EQ(_held, 1);
    }
};

TEST_F(AHookThatTakesItselfOff, OnCommandComplete) {
    Client client{there()};
    client.on_command_complete(hook([&client] { client.on_command_complete({}); }));
    client.get([](auto &&) {}, "never connected");
    told_once();
}

TEST_F(AHookThatTakesItselfOff, OnGap) {
    CbConsumer consumer{there()};
    connected(consumer);
    consumer.on_gap(hook([&consumer] { consumer.on_gap({}); }));
    server->peers.clear();
    EXPECT_TRUE(run_until([&] { return !consumer.is_connected(); }));
    connected(consumer);
    told_once();
}

TEST_F(AHookThatTakesItselfOff, OnMessageDropped) {
    CoConsumer consumer{there(), 1};
    connected(consumer);
    consumer.on_message_dropped(hook([&consumer] { consumer.on_message_dropped({}); }));
    const std::string message = "*3\r\n$7\r\nmessage\r\n$1\r\nc\r\n$1\r\nm\r\n";
    const std::string three   = message + message + message;
    EXPECT_EQ(server->peers.front().write(three.data(), three.size()), static_cast<int>(three.size()));
    told_once();
}

} // namespace callback_ends_in_the_call_test
