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
 * @brief The calls that kept a reference to a callback given by name in 3.3.0 keep a copy of it, but for two kinds of name.
 *
 * System tier: a loopback socket and NO external redis daemon. `auto cb = [...] {...}; redis.get(cb, "k");` in an actor's
 * handler: the scope of `cb` ends before the reply. The call keeps a copy of a callback given by name; a temporary is moved
 * in and never copied; `std::ref(cb)` shares the caller's object. A name whose type cannot be copied, or whose class is
 * polymorphic and not final, is kept by reference, as in 3.3.0 (`detail::kept_callable_t`). The calls that copied a name
 * already are in copied-callbacks.cpp.
 */

#include <functional>
#include <gtest/gtest.h>
#include <memory>
#include <optional>
#include <string>
#include <tuple>
#include <utility>
#include "../../shared/callback_ways.h"
#include <qbm/redis/redis.h>

namespace named_callbacks_test {
using namespace callback_ways;

/// Given by the name of its base, this is still the one that answers.
struct Derived : Answering {
protected:
    void
    answer() override {
        ++of_derived;
    }
};
struct Sealed final : Answering {};

#define FWD(x) std::forward<decltype(x)>(x)

/// One way a family: each place of the module that kept a reference, and each way to it that is not a plain forward.
const auto &
ways() {
    static const auto all = std::tuple{
        Way{"Command", [](Scene &s, auto &&cb) { s.client.get(FWD(cb), "k"); }},
        Way{"RawCommand", [](Scene &s, auto &&cb) { s.client.command<std::string>(FWD(cb), "GET", "k"); }},
        Way{"Pipeline", [](Scene &s, auto &&cb) { qb::redis::tcp::pipeline{s.client}.command<std::string>(FWD(cb), "GET", "k"); }},
        Way{"NilAsDefault", [](Scene &s, auto &&cb) { s.client.lpop(FWD(cb), "k", 2); }},
        Way{"Role", [](Scene &s, auto &&cb) { s.client.role(FWD(cb)); }},
        Way{"CommandInfo", [](Scene &s, auto &&cb) { s.client.command_info(FWD(cb), {"get"}); }},
        Way{"CommandStats", [](Scene &s, auto &&cb) { s.client.command_stats(FWD(cb)); }},
        Way{"Reset", [](Scene &s, auto &&cb) { s.client.reset(FWD(cb)); }},
        Way{"Monitor", [](Scene &s, auto &&cb) { s.client.monitor(FWD(cb)); }},
        Way{"Idle", [](Scene &s, auto &&cb) { s.idle.get(FWD(cb), "k"); }},
        Way{"Handshake", [](Scene &s, auto &&cb) { s.handle->command<std::string>(FWD(cb), "PING"); }},
        Way{"HandshakeCommand", [](Scene &s, auto &&cb) { s.handle->ping(FWD(cb)); }},
        Way{"Held", [](Scene &s, auto &&cb) { s.handshaking.get(FWD(cb), "k"), s.over = true; }},
        Way{"Subscribe", [](Scene &s, auto &&cb) { s.consumer.subscribe(FWD(cb), "c"); }},
        Way{"Unsubscribe", [](Scene &s, auto &&cb) { s.consumer.punsubscribe(FWD(cb), "c*"); }},
        Way{"ConsumerCommand", [](Scene &s, auto &&cb) { s.consumer.ping(FWD(cb)); }},
        Way{"ConsumerReset", [](Scene &s, auto &&cb) { s.consumer.reset(FWD(cb)); }},
    };
    return all;
}

/// And a command that `retrying()` does not send again. That view has a copy to make for those it does send again, so none of
/// its commands takes the name of a callback that cannot be copied, as in 3.3.0.
const auto &
ways_and_the_view() {
    static const auto all =
        std::tuple_cat(ways(), std::tuple{Way{"NotRetried", [](Scene &s, auto &&cb) { s.client.retrying().incr(FWD(cb), "k"); }}});
    return all;
}

#undef FWD

class NamedCallbacks : public EachWay<&ways_and_the_view> {};
class NamesThatCannotBeCopied : public EachWay<&ways> {};

void
count_a_ping(qb::redis::Reply<std::string> &&) {
    ++tally.calls;
}

} // namespace named_callbacks_test

using namespace named_callbacks_test;

TEST_P(NamedCallbacks, OneGivenByNameIsCopiedAndMayGoBeforeItsReply) {
    std::optional<Callback<true>> callback{std::in_place};
    const auto                    told = given([&](auto &&call) {
        call(*callback);
        EXPECT_EQ(callback->calls, 0);
        callback.reset(); // its storage stays, so a call that kept a reference is seen without a sanitizer
    });
    EXPECT_EQ(told.copies, 1);
}

TEST_P(NamedCallbacks, ItsMemoryMayGoWithIt) {
    // The same, for AddressSanitizer.
    auto callback = std::make_unique<Callback<true>>();
    (void) given([&](auto &&call) {
        call(*callback);
        callback.reset();
    });
}

TEST_P(NamedCallbacks, ATemporaryIsNeverCopied) {
    EXPECT_EQ(given([](auto &&call) { call(Callback<true>{}); }).copies, 0);
    EXPECT_EQ(given([](auto &&call) { call(Callback<false>{}); }).copies, 0);
    Callback<true> moved;
    EXPECT_EQ(given([&](auto &&call) { call(std::move(moved)); }).copies, 0);
}

TEST_P(NamedCallbacks, AConstNameIsCopiedOnce) {
    // What is kept is a plain object, not a const one: moved on from there, it is not copied again.
    const Steady callback;
    EXPECT_EQ(given([&](auto &&call) { call(callback); }).copies, 1);
}

TEST_P(NamedCallbacks, OneGivenByStdRefIsShared) {
    Callback<true> callback;
    const auto     told = given([&](auto &&call) { call(std::ref(callback)); });
    EXPECT_EQ(told.copies, 0);
    EXPECT_EQ(told.moves, 0);
    EXPECT_EQ(callback.calls, 1) << "the caller's own object is the one called";
}

TEST_P(NamesThatCannotBeCopied, AreKeptByReference) {
    Callback<false> callback;
    const auto      told = given([&](auto &&call) { call(callback); });
    EXPECT_EQ(told.moves, 0);
    EXPECT_EQ(callback.calls, 1);
}

TEST_P(NamedCallbacks, ANameOfABaseIsKeptByReferenceSoTheDerivedClassAnswers) {
    Derived    callback;
    Answering &base = callback;
    const auto told = given([&](auto &&call) { call(base); });
    EXPECT_EQ(told.copies, 0) << "a copy would be a slice";
    EXPECT_EQ(told.moves, 0);
    EXPECT_EQ(callback.of_derived, 1);
    EXPECT_EQ(callback.of_base, 0);
}

TEST_P(NamedCallbacks, ANameOfAFinalClassIsCopied) {
    Sealed     callback; // polymorphic, and nothing derives from it: a copy is the whole object
    const auto told = given([&](auto &&call) { call(callback); });
    EXPECT_EQ(told.copies, 1);
    EXPECT_EQ(callback.calls, 0);
}

INSTANTIATE_TEST_SUITE_P(EveryWay, NamedCallbacks, ::testing::Range<std::size_t>(0, NamedCallbacks::count), NamedCallbacks::name);
INSTANTIATE_TEST_SUITE_P(EveryWay, NamesThatCannotBeCopied, ::testing::Range<std::size_t>(0, NamesThatCannotBeCopied::count),
                         NamesThatCannotBeCopied::name);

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
