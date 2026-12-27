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
 * @file run_until.h
 * @brief The wait of a test that turns the event loop itself: until what it waits for has come.
 *
 * Such a test is the client, and often its server, on one thread. A host that is loaded stops that thread for seconds, at
 * any point: a wait judged by the clock alone then gives up on what came during the stop and has not been read yet.
 */

#ifndef QBM_REDIS_TESTS_SHARED_RUN_UNTIL_H
#define QBM_REDIS_TESTS_SHARED_RUN_UNTIL_H

#include <chrono>
#include <qb/io/async.h>

namespace qb::redis::test {

/// The time a wait gives to what must come: only a hang reaches it, and a wait that is met costs none of it.
inline constexpr std::chrono::milliseconds kWaitBound = std::chrono::seconds(30);

/// The passes of the loop a wait still makes once its time is over: enough for an exchange that a stop cut in two.
inline constexpr int kLastPasses = 20;

/**
 * @brief Turns the loop until `pred()` holds, or until `timeout` is over and @ref kLastPasses more passes were made.
 *
 * `pred()` is called ahead of each pass and after the last one, and never again once it held. One that never holds,
 * `[] { return false; }`, turns the loop for `timeout`: what is still due is run.
 *
 * @return whether `pred()` held.
 */
template <typename Pred>
bool
run_until(Pred &&pred, std::chrono::milliseconds timeout = kWaitBound) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    for (int late = 0; !pred();) {
        if (std::chrono::steady_clock::now() >= deadline && ++late > kLastPasses)
            return false;
        qb::io::async::run(EVRUN_NOWAIT);
    }
    return true;
}

} // namespace qb::redis::test

#endif // QBM_REDIS_TESTS_SHARED_RUN_UNTIL_H
