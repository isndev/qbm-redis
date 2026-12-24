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
 * @file named-callbacks.cpp
 * @brief A call that may run its callback after it has returned owns that callback, on every door of the module.
 *
 * System tier: a loopback socket and NO external redis daemon. The test is the server, and refuses every command: a
 * callback runs once all the same.
 *
 * `auto cb = [...] {...}; redis.get(cb, "k");` in an actor's handler: the scope of `cb` ends before the reply. The door
 * keeps a copy of a callback given by name; a temporary is moved in and never copied; `std::ref(cb)` shares the caller's
 * object; a named callback whose type cannot be copied, or whose class is polymorphic and not final, is kept by reference
 * (`detail::kept_callable_t`).
 */

#include <gtest/gtest.h>
#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <tuple>
#include <utility>
#include <vector>
#include <qb/io/async.h>
#include <qb/io/async/coroutine.h>
#include <qb/io/tcp/listener.h>
#include <qb/io/tcp/socket.h>
#include <qbm/redis/redis.h>

using namespace std::chrono_literals;

namespace named_callbacks_test {

using Client   = qb::redis::tcp::client;
using Consumer = qb::redis::tcp::cb_consumer;
using Handle   = Client::handshake_client;

template <typename Pred>
bool
run_until(Pred &&pred, std::chrono::milliseconds timeout = 3000ms) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (!pred() && std::chrono::steady_clock::now() < deadline)
        qb::io::async::run(EVRUN_NOWAIT);
    return pred();
}

/// What the doors did with the callbacks they were given. Static: a callback that is gone is counted too.
struct Tally {
    int copies = 0;
    int moves  = 0;
    int calls  = 0;
    int dead   = 0; ///< calls of a callback that was gone
};
Tally tally;

template <bool Copyable>
class Callback {
    volatile int _alive = 1;

public:
    int calls = 0; ///< of this object

    Callback() = default;
    Callback(Callback const &)
    requires Copyable
    {
        ++tally.copies;
    }
    Callback(Callback &&) noexcept {
        ++tally.moves;
    }
    ~Callback() {
        _alive = 0;
    }

    template <typename Told>
    void
    operator()(Told &&) {
        tell();
        ++calls;
    }

protected:
    void
    tell() const {
        ++tally.calls;
        tally.dead += _alive == 0;
    }
};

/// A callback that may be called through a const name.
struct Steady : Callback<true> {
    template <typename Told>
    void
    operator()(Told &&) const {
        tell();
    }
};

/// A callback whose answer is virtual: given through its base, the class derived from it answers. Counted as `Callback` is.
struct Answering : Callback<true> {
    int of_base = 0, of_derived = 0;

    Answering()                  = default;
    Answering(Answering const &) = default;
    Answering(Answering &&)      = default;
    virtual ~Answering()         = default;

    template <typename Told>
    void
    operator()(Told &&told) {
        Callback<true>::operator()(told);
        answer();
    }

protected:
    virtual void
    answer() {
        ++of_base;
    }
};
struct Derived : Answering {
protected:
    void
    answer() override {
        ++of_derived;
    }
};
struct Sealed final : Answering {};

/// Refuses every command it reads.
struct Server {
    qb::io::tcp::listener            listener;
    std::vector<qb::io::tcp::socket> peers;

    Server() {
        EXPECT_EQ(listener.listen_v4(0, "127.0.0.1"), qb::io::SocketStatus::Done);
        listener.set_nonblocking(true);
    }

    [[nodiscard]] qb::io::uri
    uri() const {
        return qb::io::uri{"tcp://127.0.0.1:" + std::to_string(listener.local_endpoint().port())};
    }

    void
    turn() {
        qb::io::tcp::socket next;
        if (listener.accept(next) == qb::io::SocketStatus::Done) {
            next.set_nonblocking(true);
            peers.push_back(std::move(next));
        }
        for (auto &peer : peers) {
            char bytes[4096];
            for (int n; (n = peer.read(bytes, sizeof(bytes))) > 0;)
                for (int i = 0; i < n; ++i)
                    if (bytes[i] == '*') // no argument of this suite holds one
                        (void) peer.write("-ERR not here\r\n", 15);
        }
    }
};

/// A ready client, a ready consumer, and a client held in its handshake: what the doors belong to.
struct Scene {
    Server                       server;
    Client                       client;
    Consumer                     consumer;
    Client                       handshaking;
    Client                       idle;
    qb::redis::node_pool<Client> nodes;
    std::optional<Handle>        handle;
    bool                         over = false;

    Scene() {
        client.connect([](bool) {}, server.uri());
        consumer.connect([](bool) {}, server.uri());
        handshaking.set_handshake([this](Handle &link) -> qb::io::async::task<bool> {
            handle.emplace(link);
            while (!over)
                co_await qb::io::async::sleep(1ms);
            co_return true;
        });
        handshaking.connect([](bool) {}, server.uri());
        EXPECT_TRUE(run([&] {
            return client.state() == qb::io::connection_state::ready && consumer.state() == qb::io::connection_state::ready && handle;
        }));
    }

    ~Scene() {
        over = true;
        run_until([&] { return handshaking.state() == qb::io::connection_state::ready; });
        client.disconnect();
        consumer.disconnect();
        handshaking.disconnect();
        idle.disconnect();
        handle.reset();
        run_until([] { return false; }, 2ms);
    }

    template <typename Pred>
    bool
    run(Pred &&pred) {
        return run_until([&] {
            server.turn();
            return pred();
        });
    }
};

template <typename Call>
struct Door {
    char const *name;
    Call        call;
};
template <typename Call>
Door(char const *, Call) -> Door<Call>;

/// One door a family: each place of the module that keeps a callback, and each way to it that is not a plain forward.
const auto &
doors() {
#define FWD(x) std::forward<decltype(x)>(x)
    static const auto all = std::tuple{
        Door{"Command", [](Scene &s, auto &&cb) { s.client.get(FWD(cb), "k"); }},
        Door{"RawCommand", [](Scene &s, auto &&cb) { s.client.command<std::string>(FWD(cb), "GET", "k"); }},
        Door{"Pipeline", [](Scene &s, auto &&cb) { qb::redis::tcp::pipeline{s.client}.command<std::string>(FWD(cb), "GET", "k"); }},
        Door{"NilAsDefault", [](Scene &s, auto &&cb) { s.client.lpop(FWD(cb), "k", 2); }},
        Door{"Role", [](Scene &s, auto &&cb) { s.client.role(FWD(cb)); }},
        Door{"CommandInfo", [](Scene &s, auto &&cb) { s.client.command_info(FWD(cb), {"get"}); }},
        Door{"CommandStats", [](Scene &s, auto &&cb) { s.client.command_stats(FWD(cb)); }},
        Door{"Multi", [](Scene &s, auto &&cb) { s.client.multi(FWD(cb)); }},
        Door{"Exec", [](Scene &s, auto &&cb) { s.client.exec<std::string>(FWD(cb)); }},
        Door{"Discard", [](Scene &s, auto &&cb) { s.client.discard(FWD(cb)); }},
        Door{"Reset", [](Scene &s, auto &&cb) { s.client.reset(FWD(cb)); }},
        Door{"Monitor", [](Scene &s, auto &&cb) { s.client.monitor(FWD(cb)); }},
        Door{"Scan", [](Scene &s, auto &&cb) { s.client.scan(FWD(cb)); }},
        Door{"Sscan", [](Scene &s, auto &&cb) { s.client.sscan(FWD(cb), "k"); }},
        Door{"Hscan", [](Scene &s, auto &&cb) { s.client.hscan(FWD(cb), "k"); }},
        Door{"Zscan", [](Scene &s, auto &&cb) { s.client.zscan(FWD(cb), "k"); }},
        Door{"HvalsOfSeveral", [](Scene &s, auto &&cb) { s.client.hvals(FWD(cb), std::vector<std::string>{"a", "b"}); }},
        Door{"Retried", [](Scene &s, auto &&cb) { s.client.retrying().get(FWD(cb), "k"); }},
        Door{"NotRetried", [](Scene &s, auto &&cb) { s.client.retrying().incr(FWD(cb), "k"); }},
        Door{"Redirected", [](Scene &s, auto &&cb) { s.client.following_redirects(s.nodes).get(FWD(cb), "k"); }},
        Door{
            "NotRedirected",
            [](Scene &s, auto &&cb) {
                s.client.multi([](auto &&) {});
                s.client.following_redirects(s.nodes).get(FWD(cb), "k");
            }
        },
        Door{
            "OnewayBatch",
            [](Scene &s, auto &&cb) {
                qb::redis::oneway_batch batch;
                EXPECT_FALSE(batch.add("SET", "k", "v"));
                s.client.send_oneway(std::move(batch), FWD(cb));
            }
        },
        Door{"Connect", [](Scene &s, auto &&cb) { s.idle.connect(FWD(cb), s.server.uri()); }},
        Door{"Idle", [](Scene &s, auto &&cb) { s.idle.get(FWD(cb), "k"); }},
        Door{"Handshake", [](Scene &s, auto &&cb) { s.handle->command<std::string>(FWD(cb), "PING"); }},
        Door{"HandshakeCommand", [](Scene &s, auto &&cb) { s.handle->ping(FWD(cb)); }},
        Door{"Held", [](Scene &s, auto &&cb) { s.handshaking.get(FWD(cb), "k"), s.over = true; }},
        Door{"Subscribe", [](Scene &s, auto &&cb) { s.consumer.subscribe(FWD(cb), "c"); }},
        Door{"Unsubscribe", [](Scene &s, auto &&cb) { s.consumer.punsubscribe(FWD(cb), "c*"); }},
        Door{"ConsumerCommand", [](Scene &s, auto &&cb) { s.consumer.ping(FWD(cb)); }},
        Door{"ConsumerReset", [](Scene &s, auto &&cb) { s.consumer.reset(FWD(cb)); }},
    };
#undef FWD
    return all;
}

constexpr std::size_t door_count = std::tuple_size_v<std::remove_cvref_t<decltype(doors())>>;

template <typename Visit>
void
at_door(std::size_t at, Visit &&visit) {
    [&]<std::size_t... I>(std::index_sequence<I...>) {
        ((I == at ? (void) visit(std::get<I>(doors())) : void()), ...);
    }(std::make_index_sequence<door_count>{});
}

std::string
door_name(::testing::TestParamInfo<std::size_t> const &info) {
    std::string name;
    at_door(info.param, [&](auto const &door) { name = door.name; });
    return name;
}

class NamedCallbacks : public ::testing::TestWithParam<std::size_t> {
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

    /// Give the door of this case what `give` hands it, then answer it: how often the callback was copied and called.
    template <typename Give>
    static Tally
    through_the_door(Give &&give) {
        at_door(GetParam(), [&](auto const &door) {
            Scene scene;
            tally = {};
            give([&](auto &&callback) { door.call(scene, std::forward<decltype(callback)>(callback)); });
            EXPECT_TRUE(scene.run([] { return tally.calls != 0; })) << "the callback was never called";
            scene.run([turns = 0]() mutable { return ++turns > 20; });
        });
        EXPECT_EQ(tally.calls, 1);
        EXPECT_EQ(tally.dead, 0) << "the door called a callback that was gone";
        return tally;
    }
};

void
count_a_ping(qb::redis::Reply<std::string> &&) {
    ++tally.calls;
}

} // namespace named_callbacks_test

using namespace named_callbacks_test;

TEST_P(NamedCallbacks, OneGivenByNameIsCopiedAndMayGoBeforeItsReply) {
    std::optional<Callback<true>> callback{std::in_place};
    const auto                    told = through_the_door([&](auto &&door) {
        door(*callback);
        EXPECT_EQ(callback->calls, 0);
        callback.reset(); // its storage stays, so a door that kept a reference is seen without a sanitizer
    });
    EXPECT_EQ(told.copies, 1);
}

TEST_P(NamedCallbacks, ItsMemoryMayGoWithIt) {
    // The same, for AddressSanitizer.
    auto callback = std::make_unique<Callback<true>>();
    (void) through_the_door([&](auto &&door) {
        door(*callback);
        callback.reset();
    });
}

TEST_P(NamedCallbacks, ATemporaryIsNeverCopied) {
    EXPECT_EQ(through_the_door([](auto &&door) { door(Callback<true>{}); }).copies, 0);
    EXPECT_EQ(through_the_door([](auto &&door) { door(Callback<false>{}); }).copies, 0);
    Callback<true> moved;
    EXPECT_EQ(through_the_door([&](auto &&door) { door(std::move(moved)); }).copies, 0);
}

TEST_P(NamedCallbacks, AConstNameIsCopiedOnce) {
    // What is kept is a plain object, not a const one: moved on from there, it is not copied again.
    const Steady callback;
    EXPECT_EQ(through_the_door([&](auto &&door) { door(callback); }).copies, 1);
}

TEST_P(NamedCallbacks, OneGivenByStdRefIsShared) {
    Callback<true> callback;
    const auto     told = through_the_door([&](auto &&door) { door(std::ref(callback)); });
    EXPECT_EQ(told.copies, 0);
    EXPECT_EQ(told.moves, 0);
    EXPECT_EQ(callback.calls, 1) << "the caller's own object is the one called";
}

TEST_P(NamedCallbacks, ANameThatCannotBeCopiedIsKeptByReference) {
    Callback<false> callback;
    const auto      told = through_the_door([&](auto &&door) { door(callback); });
    EXPECT_EQ(told.moves, 0);
    EXPECT_EQ(callback.calls, 1);
}

TEST_P(NamedCallbacks, ANameOfABaseIsKeptByReferenceSoTheDerivedClassAnswers) {
    Derived    callback;
    Answering &base = callback;
    const auto told = through_the_door([&](auto &&door) { door(base); });
    EXPECT_EQ(told.copies, 0) << "a copy would be a slice";
    EXPECT_EQ(told.moves, 0);
    EXPECT_EQ(callback.of_derived, 1);
    EXPECT_EQ(callback.of_base, 0);
}

TEST_P(NamedCallbacks, ANameOfAFinalClassIsCopied) {
    Sealed     callback; // polymorphic, and nothing derives from it: a copy is the whole object
    const auto told = through_the_door([&](auto &&door) { door(callback); });
    EXPECT_EQ(told.copies, 1);
    EXPECT_EQ(callback.calls, 0);
}

INSTANTIATE_TEST_SUITE_P(EveryDoor, NamedCallbacks, ::testing::Range<std::size_t>(0, door_count), door_name);

TEST(NamedFunction, IsACallbackToo) {
    qb::io::async::init();
    {
        Scene scene;
        tally = {};
        scene.client.command<std::string>(count_a_ping, "PING");
        scene.client.command<std::string>(&count_a_ping, "PING");
        EXPECT_TRUE(scene.run([] { return tally.calls == 2; }));
    }
    qb::io::async::listener::current.reset_coro_scheduler();
    qb::io::async::listener::current.clear();
}
