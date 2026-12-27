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
 * @brief A call that takes a callback owns it: a temporary is moved in, a name is copied, `std::ref` shares the caller's.
 *
 * System tier: a loopback socket and NO external redis daemon. `auto cb = [...] {...}; redis.get(cb, "k");` in an actor's
 * handler: the scope of `cb` ends before the reply. The rule is qb's (`qb/utility/owned_callable.h`), for each call that kept
 * a reference to a name in 3.3.0, for every command of the `retrying()` view, sent again or not, and for the two calls new
 * since: `send_oneway()` and a command through `following_redirects()`, followed or not. What the rule refuses does not
 * compile: the build contract qbm-redis-test-unit-named-callback-with-state holds that, at a real call. The calls that have
 * always copied a name, whatever its class, are in copied-callbacks.cpp.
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

/// Given by `std::ref` of its base, this is still the one that answers.
struct Derived : Answering {
protected:
    void
    answer() override {
        ++of_derived;
    }
};

struct Rooted {
    Rooted()               = default;
    Rooted(Rooted const &) = default;
    Rooted(Rooted &&)      = default;
    virtual ~Rooted()      = default;
};

/// Polymorphic by its base, and nothing derives from it: a copy is the whole object.
struct Sealed final
    : Steady
    , Rooted {};

/// Its copy is not made by an initialisation written with `=`.
struct ExplicitCopy : Steady {
    ExplicitCopy()                              = default;
    explicit ExplicitCopy(ExplicitCopy const &) = default;
    explicit ExplicitCopy(ExplicitCopy &&)      = default;
};

/// Says which of its two operators answered.
struct ConstOrNot : Callback<true> {
    static inline int of_const = 0, of_plain = 0;

    template <typename Told>
    void
    operator()(Told &&) {
        tell();
        ++of_plain;
    }
    template <typename Told>
    void
    operator()(Told &&) const {
        tell();
        ++of_const;
    }
};

#define FWD(x) std::forward<decltype(x)>(x)

/// One way a family: each place of the module that owns a callback by the rule, and each way to it that is not a plain forward.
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
        Way{"OnewayBatch",
            [](Scene &s, auto &&cb) {
                qb::redis::oneway_batch batch;
                EXPECT_FALSE(batch.add("SET", "k", "v"));
                s.client.send_oneway(FWD(cb), std::move(batch));
            }},
        Way{"Redirected", [](Scene &s, auto &&cb) { s.client.following_redirects(s.nodes).get(FWD(cb), "k"); }},
        Way{"RedirectedRawCommand",
            [](Scene &s, auto &&cb) { s.client.following_redirects(s.nodes).command<std::string>(FWD(cb), "GET", "k"); }},
        Way{"NotRedirected", [](Scene &s, auto &&cb) {
                s.client.multi([](auto &&) {});
                s.client.following_redirects(s.nodes).get(FWD(cb), "k");
            }},
        Way{"Retried", [](Scene &s, auto &&cb) { s.client.retrying().get(FWD(cb), "k"); }},
        Way{"RetriedRawCommand", [](Scene &s, auto &&cb) { s.client.retrying().command<std::string>(FWD(cb), "GET", "k"); }},
        Way{"NotRetried", [](Scene &s, auto &&cb) { s.client.retrying().incr(FWD(cb), "k"); }},
    };
    return all;
}

#undef FWD

class NamedCallbacks : public EachWay<&ways> {};

void
count_a_ping(qb::redis::Reply<std::string> &&) {
    ++tally.calls;
}

} // namespace named_callbacks_test

using namespace named_callbacks_test;

TEST_P(NamedCallbacks, OneGivenByNameIsCopiedAndMayGoBeforeItsReply) {
    std::optional<Steady> callback{std::in_place};
    const auto            told = given([&](auto &&call) {
        call(*callback);
        callback.reset(); // its storage stays, so a call that kept a reference is seen without a sanitizer
    });
    EXPECT_EQ(told.copies, 1);
}

TEST_P(NamedCallbacks, ItsMemoryMayGoWithIt) {
    // The same, for AddressSanitizer.
    auto callback = std::make_unique<Steady>();
    (void) given([&](auto &&call) {
        call(*callback);
        callback.reset();
    });
}

TEST_P(NamedCallbacks, ATemporaryIsNeverCopied) {
    EXPECT_EQ(given([](auto &&call) { call(Callback<true>{}); }).copies, 0);
    EXPECT_EQ(given([](auto &&call) { call(Callback<false>{}); }).copies, 0);
}

TEST_P(NamedCallbacks, OneGivenByStdMoveIsHandedOver) {
    // Its call changes it, and it may not copy: the two kinds a name of which is refused.
    std::optional<Callback<true>> moved{std::in_place};
    EXPECT_EQ(given([&](auto &&call) {
                  call(std::move(*moved));
                  moved.reset();
              }).copies,
              0);
    std::optional<Callback<false>> unique{std::in_place};
    (void) given([&](auto &&call) {
        call(std::move(*unique));
        unique.reset();
    });
}

TEST_P(NamedCallbacks, AConstNameIsCopiedOnceAndCalledAsConst) {
    ConstOrNot::of_const = ConstOrNot::of_plain = 0;
    std::optional<const ConstOrNot> callback{std::in_place};
    const auto                      told = given([&](auto &&call) {
        call(*callback);
        callback.reset();
    });
    EXPECT_EQ(told.copies, 1);
    EXPECT_EQ(ConstOrNot::of_const, 1) << "the operator a const name calls";
    EXPECT_EQ(ConstOrNot::of_plain, 0);
}

TEST_P(NamedCallbacks, ANameWhoseCopyIsExplicitIsCopied) {
    ExplicitCopy callback;
    EXPECT_EQ(given([&](auto &&call) { call(callback); }).copies, 1);
}

TEST_P(NamedCallbacks, ANameOfAFinalClassIsCopied) {
    Sealed callback;
    EXPECT_EQ(given([&](auto &&call) { call(callback); }).copies, 1);
}

TEST_P(NamedCallbacks, OneGivenByStdRefIsShared) {
    Callback<true> callback;
    const auto     told = given([&](auto &&call) { call(std::ref(callback)); });
    EXPECT_EQ(told.copies, 0);
    EXPECT_EQ(told.moves, 0);
    EXPECT_EQ(callback.calls, 1) << "the caller's own object is the one called";
}

TEST_P(NamedCallbacks, StdRefOfABaseCallsTheDerivedClass) {
    Derived    callback;
    Answering &base = callback;
    const auto told = given([&](auto &&call) { call(std::ref(base)); });
    EXPECT_EQ(told.copies, 0);
    EXPECT_EQ(told.moves, 0);
    EXPECT_EQ(callback.of_derived, 1);
    EXPECT_EQ(callback.of_base, 0);
}

INSTANTIATE_TEST_SUITE_P(EveryWay, NamedCallbacks, ::testing::Range<std::size_t>(0, NamedCallbacks::count), NamedCallbacks::name);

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
