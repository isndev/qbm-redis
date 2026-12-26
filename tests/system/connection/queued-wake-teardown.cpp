/**
 * @file qbm/redis/tests/system/connection/queued-wake-teardown.cpp
 * @brief A coroutine of the program's own type may be destroyed at any step of the module's waits (Huly QB-1292).
 *
 * A command and a `connect()` are awaited by whatever coroutine the program writes. Destroyed between the reply and the
 * loop's next pass, a coroutine whose type is not qb's leaves no wake behind; and one that goes on and queues itself keeps
 * that wake. qb's qb_test_queued_wake.h says how a wait is driven. No daemon: what a command waits for is told by the test,
 * and a loopback listener that never answers holds the handshakes.
 */

#include <functional>
#include <memory>
#include <string>
#include <utility>

#include <gtest/gtest.h>

#include <qb/io/tcp/listener.h>
#include <qbm/redis/redis.h>

#include "qb_test_queued_wake.h"

namespace redis_queued_wake_test {

using qb::test::queued_wake::wait_on;
using namespace std::chrono_literals;

struct RedisQueuedWake : qb::test::queued_wake::Teardown {};

using tell_type = std::function<void(qb::redis::Reply<long long> &&)>;

/// A client whose server listens and never reads: its AUTH is never answered.
struct unanswered {
    qb::io::tcp::listener  server;
    qb::redis::tcp::client client;

    unanswered() {
        EXPECT_EQ(server.listen_v4(0, "127.0.0.1"), qb::io::SocketStatus::Done);
        client.set_uri(qb::io::uri{"tcp://127.0.0.1:" + std::to_string(server.local_endpoint().port())});
        client.with_auth("secret");
    }
};

QB_EVERY_STEP_OF(RedisQueuedWake, ACommand, [] {
    return wait_on(
        std::make_shared<tell_type>(),
        [](tell_type &tell) { return qb::redis::detail::make_redis_awaiter<long long>([&tell](auto done) { tell = std::move(done); }); },
        [](tell_type &tell) {
            if (tell)
                tell(qb::redis::Reply<long long>{});
        });
})
auto const connects = [](unanswered &peer) {
    return peer.client.connect();
};

QB_EVERY_STEP_OF(RedisQueuedWake, AConnectWhoseServerLeaves,
                 [] { return wait_on(std::make_shared<unanswered>(), connects, [](unanswered &peer) { peer.server.close(); }); })
QB_EVERY_STEP_OF(RedisQueuedWake, AConnectGivenUp,
                 [] { return wait_on(std::make_shared<unanswered>(), connects, [](unanswered &peer) { peer.client.disconnect(); }); })

} // namespace redis_queued_wake_test
