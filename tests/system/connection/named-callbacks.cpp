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
 * in and never copied; `std::ref(cb)` shares the caller's object. A const name is kept const. A name whose type cannot be
 * copied, or whose class is polymorphic and not final, is kept by reference, as in 3.3.0 (`detail::kept_callable_t`, whose
 * every row is asserted below). So do the two calls new since 3.3.0, `send_oneway()` and a command through
 * `following_redirects()`, followed or not. The calls that copied a name already are in copied-callbacks.cpp.
 */

#include <functional>
#include <gtest/gtest.h>
#include <memory>
#include <optional>
#include <string>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>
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

/// Its copy is not made by an initialisation written with `=`.
struct ExplicitCopy : Callback<true> {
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
    };
    return all;
}

/// And a command that `retrying()` does not send again. That view has a copy to make for those it does send again, so none of
/// its commands takes the name of a callback that cannot be copied, or by `=`, as in 3.3.0.
const auto &
ways_and_the_view() {
    static const auto all =
        std::tuple_cat(ways(), std::tuple{Way{"NotRetried", [](Scene &s, auto &&cb) { s.client.retrying().incr(FWD(cb), "k"); }}});
    return all;
}

#undef FWD

class NamedCallbacks : public EachWay<&ways_and_the_view> {};
class NamesThatCannotBeCopied : public EachWay<&ways> {};
class NamesWhoseCopyIsExplicit : public EachWay<&ways> {};

void
count_a_ping(qb::redis::Reply<std::string> &&) {
    ++tally.calls;
}

// What the module keeps of each kind of callable: every row of `detail::kept_callable_t`.
template <typename Given, typename Kept>
inline constexpr bool keeps = std::is_same_v<qb::redis::detail::kept_callable_t<Given>, Kept>;

struct Told;
using Function = void(Told &);
struct Plain {
    void operator()(Told &);
};
struct CopyDeleted {
    CopyDeleted(CopyDeleted const &) = delete;
};
struct CopyThatCannotBeMade {
    std::vector<std::unique_ptr<int>> held;
};
struct CopyOfNonConst {
    CopyOfNonConst(CopyOfNonConst &);
};
struct BuiltByItsTemplate {
    BuiltByItsTemplate(BuiltByItsTemplate const &) = delete;
    template <typename T>
    BuiltByItsTemplate(T &);
};
struct Abstract {
    virtual void operator()(Told &) = 0;
};
struct Open {
    virtual void operator()(Told &);
};
struct Closed final : Open {
    void operator()(Told &) override;
};
struct alignas(4096) Wide {
    void operator()(Told &);
};

static_assert(keeps<Plain, Plain> && keeps<Plain &, Plain>);
static_assert(keeps<Plain const &, Plain const> && keeps<Plain const, Plain const>, "a const name is kept const");
static_assert(keeps<Plain volatile &, Plain volatile &>, "nothing builds it from a volatile name");
static_assert(keeps<Function &, Function &>, "a function is no object: its name is a reference to it");
static_assert(keeps<Function *&, Function *> && keeps<Function *, Function *> && keeps<Function *const &, Function *const>);
static_assert(keeps<std::reference_wrapper<Plain>, std::reference_wrapper<Plain>>);
static_assert(keeps<std::reference_wrapper<Plain> &, std::reference_wrapper<Plain>>);
static_assert(keeps<std::reference_wrapper<Plain> const &, std::reference_wrapper<Plain> const>);
static_assert(keeps<std::reference_wrapper<Plain> const, std::reference_wrapper<Plain> const>);
static_assert(keeps<std::reference_wrapper<Abstract> &, std::reference_wrapper<Abstract>>, "the wrapper, whatever it names");
static_assert(keeps<CopyDeleted &, CopyDeleted &> && keeps<CopyDeleted const &, CopyDeleted const &>);
static_assert(keeps<ExplicitCopy &, ExplicitCopy> && keeps<ExplicitCopy const &, ExplicitCopy const>);
static_assert(keeps<CopyThatCannotBeMade &, CopyThatCannotBeMade>, "it declares a copy: the error is in the copy");
static_assert(keeps<CopyOfNonConst &, CopyOfNonConst> && keeps<CopyOfNonConst const &, CopyOfNonConst const &>);
static_assert(keeps<BuiltByItsTemplate &, BuiltByItsTemplate>);
static_assert(keeps<Abstract &, Abstract &> && keeps<Abstract const &, Abstract const &>);
static_assert(keeps<Open &, Open &> && keeps<Open const &, Open const &> && keeps<Open, Open>, "a copy of a name could be a slice");
static_assert(keeps<Closed &, Closed> && keeps<Closed const &, Closed const> && keeps<Closed, Closed>);
static_assert(keeps<Wide &, Wide> && keeps<Wide const &, Wide const> && keeps<Wide, Wide>);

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

TEST_P(NamedCallbacks, AConstNameIsKeptConst) {
    ConstOrNot::of_const = ConstOrNot::of_plain = 0;
    const ConstOrNot callback;
    const auto       told = given([&](auto &&call) { call(callback); });
    EXPECT_EQ(ConstOrNot::of_const, 1) << "the operator a const name calls, as in 3.3.0";
    EXPECT_EQ(ConstOrNot::of_plain, 0);
    EXPECT_GE(told.copies, 1);
    EXPECT_LE(told.copies, 2) << "one, and one more where the call wraps the callback: a const object is not moved from";
}

TEST_P(NamesWhoseCopyIsExplicit, AreCopied) {
    ExplicitCopy callback;
    EXPECT_EQ(given([&](auto &&call) { call(callback); }).copies, 1);
    EXPECT_EQ(callback.calls, 0);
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
INSTANTIATE_TEST_SUITE_P(EveryWay, NamesWhoseCopyIsExplicit, ::testing::Range<std::size_t>(0, NamesWhoseCopyIsExplicit::count),
                         NamesWhoseCopyIsExplicit::name);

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
