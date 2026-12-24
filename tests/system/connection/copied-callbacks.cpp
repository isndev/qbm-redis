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
 * @file copied-callbacks.cpp
 * @brief The calls that copied a callback given by name in 3.3.0, and those new since: they keep a copy, whatever its class.
 *
 * System tier: a loopback socket and NO external redis daemon. The scanners, multi-key `hvals`, `connect()`, a retried
 * command, `multi()`, `exec()` and `discard()` kept a decayed copy in 3.3.0; `send_oneway()` and `following_redirects()` are
 * new and keep one too. A callback given by name may be gone before its reply, one of a polymorphic class included, as a
 * program written for 3.3.0 has it. `std::ref(cb)` shares the caller's object.
 */

#include <functional>
#include <gtest/gtest.h>
#include <memory>
#include <optional>
#include <string>
#include <tuple>
#include <utility>
#include <vector>
#include "../../shared/callback_ways.h"
#include <qbm/redis/redis.h>

namespace copied_callbacks_test {
using namespace callback_ways;

const auto &
ways() {
#define FWD(x) std::forward<decltype(x)>(x)
    static const auto all = std::tuple{
        Way{"Multi", [](Scene &s, auto &&cb) { s.client.multi(FWD(cb)); }},
        Way{"Exec", [](Scene &s, auto &&cb) { s.client.exec<std::string>(FWD(cb)); }},
        Way{"Discard", [](Scene &s, auto &&cb) { s.client.discard(FWD(cb)); }},
        Way{"Scan", [](Scene &s, auto &&cb) { s.client.scan(FWD(cb)); }},
        Way{"Sscan", [](Scene &s, auto &&cb) { s.client.sscan(FWD(cb), "k"); }},
        Way{"Hscan", [](Scene &s, auto &&cb) { s.client.hscan(FWD(cb), "k"); }},
        Way{"Zscan", [](Scene &s, auto &&cb) { s.client.zscan(FWD(cb), "k"); }},
        Way{"HvalsOfSeveral", [](Scene &s, auto &&cb) { s.client.hvals(FWD(cb), std::vector<std::string>{"a", "b"}); }},
        Way{"Retried", [](Scene &s, auto &&cb) { s.client.retrying().get(FWD(cb), "k"); }},
        Way{"Connect", [](Scene &s, auto &&cb) { s.idle.connect(FWD(cb), s.server.uri()); }},
        Way{"OnewayBatch",
            [](Scene &s, auto &&cb) {
                qb::redis::oneway_batch batch;
                EXPECT_FALSE(batch.add("SET", "k", "v"));
                s.client.send_oneway(std::move(batch), FWD(cb));
            }},
        Way{"Redirected", [](Scene &s, auto &&cb) { s.client.following_redirects(s.nodes).get(FWD(cb), "k"); }},
        Way{"NotRedirected", [](Scene &s, auto &&cb) {
                s.client.multi([](auto &&) {});
                s.client.following_redirects(s.nodes).get(FWD(cb), "k");
            }},
    };
#undef FWD
    return all;
}

class CopiedCallbacks : public EachWay<&ways> {};

} // namespace copied_callbacks_test

using namespace copied_callbacks_test;

TEST_P(CopiedCallbacks, OneGivenByNameIsCopiedAndMayGoBeforeItsReply) {
    std::optional<Callback<true>> callback{std::in_place};
    const auto                    told = given([&](auto &&call) {
        call(*callback);
        EXPECT_EQ(callback->calls, 0);
        callback.reset(); // its storage stays, so a call that kept a reference is seen without a sanitizer
    });
    EXPECT_EQ(told.copies, 1);
}

TEST_P(CopiedCallbacks, ItsMemoryMayGoWithIt) {
    // The same, for AddressSanitizer.
    auto callback = std::make_unique<Callback<true>>();
    (void) given([&](auto &&call) {
        call(*callback);
        callback.reset();
    });
}

TEST_P(CopiedCallbacks, OneOfAPolymorphicClassMayGoBeforeItsReplyToo) {
    std::optional<Answering> callback{std::in_place};
    const auto               told = given([&](auto &&call) {
        call(*callback);
        callback.reset();
    });
    EXPECT_EQ(told.copies, 1);
}

TEST_P(CopiedCallbacks, ATemporaryIsNeverCopied) {
    EXPECT_EQ(given([](auto &&call) { call(Callback<true>{}); }).copies, 0);
    EXPECT_EQ(given([](auto &&call) { call(Callback<false>{}); }).copies, 0);
    Callback<true> moved;
    EXPECT_EQ(given([&](auto &&call) { call(std::move(moved)); }).copies, 0);
}

TEST_P(CopiedCallbacks, AConstNameIsCopiedOnce) {
    const Steady callback;
    EXPECT_EQ(given([&](auto &&call) { call(callback); }).copies, 1);
}

TEST_P(CopiedCallbacks, OneGivenByStdRefIsShared) {
    Callback<true> callback;
    const auto     told = given([&](auto &&call) { call(std::ref(callback)); });
    EXPECT_EQ(told.copies, 0);
    EXPECT_EQ(told.moves, 0);
    EXPECT_EQ(callback.calls, 1) << "the caller's own object is the one called";
}

INSTANTIATE_TEST_SUITE_P(EveryWay, CopiedCallbacks, ::testing::Range<std::size_t>(0, CopiedCallbacks::count), CopiedCallbacks::name);
