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
 * @file named-callback-with-state.cpp
 * @brief A command given, by its name, a callback that its call changes does not compile (Huly QB-1362).
 *
 * The command owns its callback, so it would copy the name, and the program would read on its own object what the copy alone
 * was told. The refusal is `qb::detail::owns_callable`'s message (qb/utility/owned_callable.h), whose clauses qb's own tests
 * hold: that a command asks it, about the call it makes, is held here, on a command of the `retrying()` view, which the view
 * passes through. The callback takes the reply as an object that is not const; as const it takes something else, which would
 * be accepted. This unit is built on demand by the ctest entry `qbm-redis-test-unit-named-callback-with-state`, which passes
 * when the build fails with that message as its only error. Built with `QB_CONTRACT_CONTROL`, the name is shared with
 * `std::ref`, as the message says: that unit is the target of the entry's name, built and linked with the suite.
 */

#include <functional>
#include <string>
#include <qbm/redis/redis.h>

namespace named_callback_with_state_contract {

struct counter {
    long long sum = 0;
    void
    operator()(qb::redis::Reply<long long> &&reply) {
        sum += reply.ok() ? reply.result() : 0;
    }
    void
    operator()(std::string const &) const {}
};

/// What instantiates the command; never called.
[[maybe_unused]] inline void
count(qb::redis::tcp::client &redis, counter &name) {
#ifdef QB_CONTRACT_CONTROL
    redis.retrying().incr(std::ref(name), "visits");
#else
    redis.retrying().incr(name, "visits");
#endif
}
} // namespace named_callback_with_state_contract

int
main() {
    return 0;
}
