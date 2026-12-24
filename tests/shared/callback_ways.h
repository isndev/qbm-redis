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
 * @file callback_ways.h
 * @brief The ways to give the module a callback, one test a way: a callback that counts, a server, the clients.
 *
 * A suite lists its ways, `Way{"Command", [](Scene &s, auto &&cb) { s.client.get(FWD(cb), "k"); }}`, and derives its fixture
 * from `EachWay<&its_list>`. The server is the test, and refuses every command: a callback runs once all the same.
 */

#ifndef QBM_REDIS_TESTS_SHARED_CALLBACK_WAYS_H
#define QBM_REDIS_TESTS_SHARED_CALLBACK_WAYS_H

#include <chrono>
#include <cstddef>
#include <gtest/gtest.h>
#include <optional>
#include <string>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>
#include <qb/io/async.h>
#include <qb/io/async/coroutine.h>
#include <qb/io/tcp/listener.h>
#include <qb/io/tcp/socket.h>
#include <qbm/redis/redis.h>

namespace callback_ways {

using namespace std::chrono_literals;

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

/// What the calls did with the callbacks they were given. Static: a callback that is gone is counted too.
struct Tally {
    int copies = 0;
    int moves  = 0;
    int calls  = 0;
    int dead   = 0; ///< calls of a callback that was gone
};
inline Tally tally;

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

/// A callback of a polymorphic class: what is given by the name of a base may be of a derived class.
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

/// A ready client, a ready consumer, and a client held in its handshake: what the ways belong to.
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

/// One way: its name, and the call that takes the callback.
template <typename Call>
struct Way {
    char const *name;
    Call        call;
};
template <typename Call>
Way(char const *, Call) -> Way<Call>;

/// The cases of a suite, one a way of `Ways()`, a tuple of `Way`.
template <auto Ways>
class EachWay : public ::testing::TestWithParam<std::size_t> {
public:
    static constexpr std::size_t count = std::tuple_size_v<std::remove_cvref_t<decltype(Ways())>>;

    static std::string
    name(::testing::TestParamInfo<std::size_t> const &info) {
        std::string name;
        at(info.param, [&](auto const &way) { name = way.name; });
        return name;
    }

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

    /// Give the way of this case what `give` hands it, then answer it: how often the callback was copied and called.
    template <typename Give>
    static Tally
    given(Give &&give) {
        at(GetParam(), [&](auto const &way) {
            Scene scene;
            tally = {};
            give([&](auto &&callback) { way.call(scene, std::forward<decltype(callback)>(callback)); });
            EXPECT_TRUE(scene.run([] { return tally.calls != 0; })) << "the callback was never called";
            scene.run([turns = 0]() mutable { return ++turns > 20; });
        });
        EXPECT_EQ(tally.calls, 1);
        EXPECT_EQ(tally.dead, 0) << "the callback called was gone";
        return tally;
    }

private:
    template <typename Visit>
    static void
    at(std::size_t which, Visit &&visit) {
        [&]<std::size_t... I>(std::index_sequence<I...>) {
            ((I == which ? (void) visit(std::get<I>(Ways())) : void()), ...);
        }(std::make_index_sequence<count>{});
    }
};

} // namespace callback_ways

#endif // QBM_REDIS_TESTS_SHARED_CALLBACK_WAYS_H
