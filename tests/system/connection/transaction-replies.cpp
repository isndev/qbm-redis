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
 * @file transaction-replies.cpp
 * @brief What EXEC answers for a transaction whose commands answer different things.
 *
 * System tier: a loopback socket and NO external redis daemon. The test is the server.
 *
 * A program that reads `ok() == false` from EXEC retries its transaction. `exec<pipeline_result>()` is the call for mixed
 * replies: `ok()` says the server committed the transaction, whatever each command answered, one command's error
 * included; an aborted one is not `ok()` and its raw value is null. Both forms clear the client's transaction state.
 */

#include <gtest/gtest.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <functional>
#include <new>
#include <optional>
#include <string>
#include <utility>
#include <vector>
#include <qb/io/async.h>
#include <qb/io/async/coroutine.h>
#include <qb/io/tcp/listener.h>
#include <qb/io/tcp/socket.h>
#include <qbm/redis/redis.h>

using namespace std::chrono_literals;

namespace transaction_replies_test {

using Client = qb::redis::tcp::client;
using Mixed  = qb::redis::Reply<std::vector<qb::redis::pipeline_result>>;

template <typename Pred>
bool
run_until(Pred &&pred, std::chrono::milliseconds timeout = 3000ms) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (!pred() && std::chrono::steady_clock::now() < deadline)
        qb::io::async::run(EVRUN_NOWAIT);
    return pred();
}

const std::string mixed_replies = "*5\r\n"
                                  "+OK\r\n"                       // SET
                                  ":101\r\n"                      // INCR
                                  "-WRONGTYPE not a list\r\n"     // LPUSH on a string
                                  "$-1\r\n"                       // GET of a missing key
                                  "*2\r\n$1\r\na\r\n$1\r\nb\r\n"; // LRANGE

class TransactionReplies : public ::testing::Test {
protected:
    void
    SetUp() override {
        qb::io::async::init();
        ASSERT_EQ(_listener.listen_v4(0, "127.0.0.1"), qb::io::SocketStatus::Done);
        _listener.set_nonblocking(true);
        bool up = false;
        _client.connect([&](bool ok) { up = ok; }, qb::io::uri{"tcp://127.0.0.1:" + std::to_string(_listener.local_endpoint().port())});
        bool accepted = false;
        ASSERT_TRUE(run_until([&] {
            accepted = accepted || _listener.accept(_peer) == qb::io::SocketStatus::Done;
            return accepted && up;
        }));
        _client.multi([](auto &&) {});
        answer("+OK\r\n");
        ASSERT_TRUE(run_until([&] { return _client.is_in_multi(); }));
    }

    void
    answer(std::string const &reply) {
        ASSERT_EQ(_peer.write(reply.data(), reply.size()), static_cast<int>(reply.size()));
    }

    /// EXEC, answered `reply`, by the callback form or by the awaited one.
    std::optional<Mixed>
    exec(std::string const &reply, bool awaited) {
        std::optional<Mixed> out;
        if (awaited)
            qb::io::async::coro_scheduler().spawn([](Client &client, std::optional<Mixed> &told) -> qb::io::async::task<void> {
                told.emplace(co_await client.exec<qb::redis::pipeline_result>());
            }(_client, out));
        else
            _client.exec<qb::redis::pipeline_result>([&](Mixed &&told) { out.emplace(std::move(told)); });
        EXPECT_TRUE(run_until([&] { return _client.pending_reply_count() == 1; })); // the awaited form writes at a later pass
        answer(reply);
        EXPECT_TRUE(run_until([&] { return out.has_value(); }));
        EXPECT_FALSE(_client.is_in_multi()) << "EXEC ends the client's transaction";
        return out;
    }

    /// What the client answers a one-way batch: empty once the server has it.
    std::string
    batch() {
        std::string             refused;
        qb::redis::oneway_batch sets;
        (void) sets.add("SET", "k", "v");
        _client.send_oneway(std::move(sets), [&](auto &&reply) { refused = reply.error(); });
        return refused;
    }

    qb::io::tcp::listener _listener;
    qb::io::tcp::socket   _peer;
    Client                _client;
};

} // namespace transaction_replies_test

using namespace transaction_replies_test;

TEST_F(TransactionReplies, ACommittedTransactionIsOkWhateverItsCommandsAnswered) {
    for (const bool awaited : {false, true}) {
        SCOPED_TRACE(awaited ? "awaited" : "callback");
        const auto reply = exec(mixed_replies, awaited);
        ASSERT_TRUE(reply);
        ASSERT_TRUE(reply->ok()) << "a program that reads a failure here runs the transaction twice: " << reply->error();
        ASSERT_EQ(reply->result().size(), 5u);
        std::vector<bool> succeeded;
        for (const auto &command : reply->result())
            succeeded.push_back(command.all_succeeded);
        EXPECT_EQ(succeeded, (std::vector<bool>{true, true, false, true, true}));
        EXPECT_EQ(reply->result()[4].size, 2u);

        ASSERT_TRUE(reply->raw() && reply->raw()->is_array()) << "the values are read here, at the same index";
        const auto &values = reply->raw()->as_array();
        EXPECT_EQ(values[1]->as_integer().value, 101);
        EXPECT_EQ(values[2]->get_error_message(), "WRONGTYPE not a list");
        EXPECT_TRUE(values[3]->is_null());
    }
}

TEST_F(TransactionReplies, AnAbortedTransactionIsNotOkAndItsRawValueIsNull) {
    for (const std::string null : {"*-1\r\n", "_\r\n"})
        for (const bool awaited : {false, true}) {
            SCOPED_TRACE(null + (awaited ? "awaited" : "callback"));
            const auto reply = exec(null, awaited);
            ASSERT_TRUE(reply);
            EXPECT_FALSE(reply->ok());
            ASSERT_TRUE(reply->raw());
            EXPECT_TRUE(reply->raw()->is_null());
        }
}

TEST_F(TransactionReplies, ATransactionTheServerRefusedIsNotOkAndSaysWhy) {
    const auto reply = exec("-EXECABORT Transaction discarded because of previous errors.\r\n", false);
    ASSERT_TRUE(reply);
    EXPECT_FALSE(reply->ok());
    EXPECT_EQ(reply->error(), "EXECABORT Transaction discarded because of previous errors.");
}

/// EXEC, DISCARD, MULTI and RESET, by a callback that calls the test's, and owns nothing: its end does nothing.
struct Boundary {
    char const *name;
    void (*submit)(Client &, std::function<void()> const &);
};

std::vector<Boundary> const &
boundaries() {
    static const std::vector<Boundary> all{
        {"EXEC", [](Client &c, std::function<void()> const &f) { c.exec<std::string>([&f](auto &&) { f(); }); }},
        {"DISCARD", [](Client &c, std::function<void()> const &f) { c.discard([&f](auto &&) { f(); }); }},
        {"MULTI", [](Client &c, std::function<void()> const &f) { c.multi([&f](auto &&) { f(); }); }},
        {"RESET", [](Client &c, std::function<void()> const &f) { c.reset([&f](auto &&) { f(); }); }},
    };
    return all;
}

// While a MONITOR waits for its admission, the client refuses every other command within the call. An EXEC refused so never
// left: the transaction is still open on the server, and the client says so -- to the callback, and after (Huly QB-1284).
TEST_F(TransactionReplies, ABoundaryRefusedWithinItsCallLeavesTheTransactionOpen) {
    int ends = 0;
    _client.monitor([&](auto &&reply) { ends += !reply.ok(); });
    for (auto const &boundary : boundaries()) {
        if (std::string{boundary.name} == "RESET")
            continue; // the one that may leave, and end the MONITOR
        SCOPED_TRACE(boundary.name);
        int                         told     = 0;
        bool                        open     = false;
        const std::function<void()> callback = [&] {
            ++told;
            open = _client.is_in_multi();
        };
        boundary.submit(_client, callback);
        EXPECT_EQ(told, 1) << "refused within the call";
        EXPECT_TRUE(open);
        EXPECT_TRUE(_client.is_in_multi());
    }
    answer("-ERR Command not allowed inside a transaction\r\n");
    ASSERT_TRUE(run_until([&] { return ends == 1; }));

    const auto refused = batch();
    EXPECT_NE(refused.find("a MULTI is open"), std::string::npos) << "queued inside the transaction, its replies shift: " << refused;

    const auto reply = exec("*0\r\n", false);
    ASSERT_TRUE(reply);
    EXPECT_TRUE(reply->ok()) << reply->error();
}

// The failure of a MULTI says nothing of the one submitted after it: the transaction that one opens is known from its
// submission (Huly QB-1284).
TEST_F(TransactionReplies, AMultiThatFailsLeavesTheOneAfterItOpen) {
    ASSERT_TRUE(exec("*0\r\n", false));
    int failed = 0, opened = 0;
    _client.multi([&](auto &&reply) { failed += !reply.ok(); });
    _client.multi([&](auto &&reply) { opened += reply.ok(); });
    answer("-LOADING Redis is loading the dataset in memory\r\n");
    ASSERT_TRUE(run_until([&] { return failed == 1; }));
    EXPECT_NE(batch().find("a MULTI is open"), std::string::npos) << "the second one is on its way";
    answer("+OK\r\n");
    ASSERT_TRUE(run_until([&] { return opened == 1; }));
    EXPECT_TRUE(_client.is_in_multi());
}

// Its callback may destroy the client: nothing of the client is read or written after it (Huly QB-1284).
TEST_F(TransactionReplies, ABoundaryRefusedWithinItsCallMayDestroyTheClient) {
    static constexpr auto over = std::byte{0xa5};
    for (bool const nested : {false, true})
        for (auto const &boundary : boundaries()) {
            SCOPED_TRACE(std::string{boundary.name} + (nested ? ", others submitted by the hook told of it" : ""));
            alignas(Client) std::array<std::byte, sizeof(Client)> room{};
            auto                                                 *client = new (room.data()) Client;
            bool                                                  up = false, accepted = false;
            qb::io::tcp::socket                                   peer;
            client->connect([&](bool ok) { up = ok; }, qb::io::uri{"tcp://127.0.0.1:" + std::to_string(_listener.local_endpoint().port())});
            EXPECT_TRUE(run_until([&] {
                accepted = accepted || _listener.accept(peer) == qb::io::SocketStatus::Done;
                return accepted && up;
            }));
            client->monitor([](auto &&) {});
            const auto way_out = [&] {
                client->reset([](auto &&) {});
            }; // it leaves: a second RESET is refused too
            int told = 0;
            if (nested) // the first refusal: a DISCARD, refused as well; the second: what leaves
                client->on_command_complete([&](qb::redis::command_info const &) {
                    if (++told == 1)
                        client->discard([](auto &&) {});
                    else if (told == 2)
                        way_out();
                });
            else
                way_out();
            const auto destroy = [&] {
                std::exchange(client, nullptr)->~Client();
                room.fill(over);
            };
            const std::function<void()> callback = destroy;
            if (!nested || std::string{boundary.name} != "RESET") { // that one would be the first to leave
                boundary.submit(*client, callback);
                EXPECT_EQ(client, nullptr) << "refused within the call";
                EXPECT_EQ(told, nested ? 2 : 0);
                EXPECT_TRUE(std::all_of(room.begin(), room.end(), [](std::byte b) { return b == over; })) << "written where the client was";
            }
            if (client)
                destroy();
        }
}
