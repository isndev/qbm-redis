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

/// Give `call` the callable once, the client going at the `nth` end inside the call.
template <Way way, typename Signature, typename Target, typename Call>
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
        call(target, Function{Under{}});
        Function next{[](auto &&...) -> Ret {
            if constexpr (!std::is_void_v<Ret>)
                return Ret{};
        }};
        counted(std::move(next));
    } else {
        Function f{Under{}};
        if constexpr (way == Way::temporary)
            counted(std::move(f));
        else {
            ends.given = &f.template target<Under>()->tail;
            counted(f);
        }
    }
}

/// One client, one call; whether an `nth` end fell inside it.
template <typename C, Way way, Where where, typename Signature, typename Call>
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
            give<way, Signature>(handle, call, nth);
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
        give<way, Signature>(client, call, nth);
    }
    if (ends.gone) {
        EXPECT_EQ(ends.told, 0) << "a callable whose client went with it is dropped, uncalled";
        EXPECT_TRUE(place.untouched_since()) << "the call wrote where its client was";
    }
    server->accept();
    return ends.gone;
}

/// The ends inside one call given its callable one way: the client goes at each in turn.
template <typename C, Way way, Where where, typename Signature, typename Call>
[[nodiscard]] int
each_end(Call const &call) {
    int nth = 1;
    while (nth < 50 && ends_inside<C, way, where, Signature>(call, nth))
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
/// A call that takes any callable.
using Any = Ways<Way::temporary, Way::named, Way::closure, Way::named_closure>;
/// A setter that takes a `std::function` by value: moved in, it would end in the caller.
using Setter = Ways<Way::named, Way::replaced>;
/// A setter that takes it by rvalue reference.
using Sink = Ways<Way::temporary, Way::replaced>;

template <typename Run, Way... ways>
void
add(std::vector<Case> &cases, std::string const &name, Ways<ways...>, Run) {
    static constexpr char const *names[] = {"Temporary", "Named", "Closure", "NamedClosure", "Replaced"};
    (cases.push_back({name + "_" + names[static_cast<int>(ways)], ways, [] { return Run{}.template operator()<ways>(); }}), ...);
}

/// `c` is given `cb` in the last argument: on a client that is idle, then on one that is ready.
#define GIVEN(CLIENT, SIGNATURE, ...)                                                                                      \
    []<Way way>() {                                                                                                        \
        const auto call = [](auto &c, auto &&cb) {                                                                         \
            static_cast<void>(__VA_ARGS__);                                                                                \
        };                                                                                                                 \
        return each_end<CLIENT, way, Where::idle, SIGNATURE>(call) + each_end<CLIENT, way, Where::ready, SIGNATURE>(call); \
    }
#define CB std::forward<decltype(cb)>(cb)

[[nodiscard]] std::vector<Case>
cases() {
    std::vector<Case> all;
    add(all, "CommandInfo", Any{}, GIVEN(Client, Told<qb::json>, c.command_info(CB, std::vector<std::string>{"get"})));
    add(all, "CommandStats", Any{}, GIVEN(Client, Told<qb::json>, c.command_stats(CB)));
    add(all, "Role", Any{}, GIVEN(Client, Told<qb::json>, c.role(CB)));
    add(all, "ConsumerReset", Any{}, GIVEN(CbConsumer, Told<qb::redis::status>, c.reset(CB)));
    add(all, "OnConnected", Setter{}, GIVEN(Client, void(), c.on_connected(CB)));
    add(all, "OnDisconnected", Setter{}, GIVEN(Client, void(qb::io::down_reason), c.on_disconnected(CB)));
    add(all, "OnDown", Setter{}, GIVEN(Client, void(qb::io::down_reason), c.on_down(CB)));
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

} // namespace callback_ends_in_the_call_test
