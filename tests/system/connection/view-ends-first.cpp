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
 * @file view-ends-first.cpp
 * @brief What stands for a client ends before the commands given to it are answered (Huly QB-1284).
 *
 * System tier: a loopback socket and no redis daemon. The test is the server.
 *
 * `redis.retrying().scan(callback, pattern)` makes a view that ends with the statement, and a handshake's handle ends with
 * the hook. A command of several round trips goes on after them, and a MULTI's answer is recorded after them. Each case makes
 * the view in memory of its own, ends it as soon as the command is submitted, and writes over it: what reads it then follows
 * a pointer that leads nowhere, and what writes to it shows.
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

namespace view_ends_first_test {

using Client = qb::redis::tcp::client;
using Handle = Client::handshake_client;

template <typename Pred>
bool
run_until(Pred &&pred, std::chrono::milliseconds timeout = 3000ms) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    for (;;) {
        if (pred())
            return true;
        if (std::chrono::steady_clock::now() >= deadline)
            return false;
        qb::io::async::run(EVRUN_NOWAIT);
    }
}

/// A copy of a view, ended when the test says, in memory the test keeps and writes over.
template <typename View>
class Ended {
    static constexpr auto over = std::byte{0xa5};

    alignas(View) std::array<std::byte, sizeof(View)> _room{};
    View *_view;

public:
    explicit Ended(View const &view)
        : _view(new (_room.data()) View(view)) {}
    ~Ended() {
        end();
    }
    Ended(Ended const &)            = delete;
    Ended &operator=(Ended const &) = delete;

    View &
    operator*() noexcept {
        return *_view;
    }
    void
    end() {
        if (std::exchange(_view, nullptr)) {
            std::launder(reinterpret_cast<View *>(_room.data()))->~View();
            _room.fill(over);
        }
    }
    /// Whether nothing was written where the view was.
    [[nodiscard]] bool
    untouched() const {
        return std::all_of(_room.begin(), _room.end(), [](std::byte b) { return b == over; });
    }
};

/// What a command of several round trips told.
struct Told {
    int                      times = 0;
    bool                     ok    = false;
    std::vector<std::string> items;
    std::string              error;
};

template <typename Reply>
void
tell(Told &told, Reply const &reply) {
    ++told.times;
    told.ok    = reply.ok();
    told.error = reply.error();
    for (auto const &item : reply.result().items) {
        if constexpr (requires { item.second; })
            told.items.emplace_back(item.first);
        else
            told.items.emplace_back(item);
    }
    std::sort(told.items.begin(), told.items.end()); // of a hash or a sorted set: in no order
}

std::string
bulk(std::string const &text) {
    return "$" + std::to_string(text.size()) + "\r\n" + text + "\r\n";
}

/// One of the four commands that go through every page by themselves.
struct Scan {
    char const *name;
    bool        pairs; ///< its page gives two elements an item
};
constexpr std::array scans{Scan{"SCAN", false}, Scan{"HSCAN", true}, Scan{"SSCAN", false}, Scan{"ZSCAN", true}};

template <typename View>
void
begin(View &view, Scan const &scan, Told &told) {
    const auto callback = [&told](auto &&reply) {
        tell(told, reply);
    };
    const std::string name = scan.name;
    if (name == "SCAN")
        view.scan(callback, std::string{"*"});
    else if (name == "HSCAN")
        view.hscan(callback, std::string{"key"}, std::string{"*"});
    else if (name == "SSCAN")
        view.sscan(callback, std::string{"key"}, std::string{"*"});
    else
        view.zscan(callback, std::string{"key"}, std::string{"*"});
}

class ViewEndsFirst : public ::testing::Test {
protected:
    void
    SetUp() override {
        qb::io::async::init();
        ASSERT_EQ(_listener.listen_v4(0, "127.0.0.1"), qb::io::SocketStatus::Done);
        _listener.set_nonblocking(true);
    }

    /// The client connected, `serve` called at each turn of the loop meanwhile.
    void
    connect(std::function<void()> const &serve = [] {}) {
        bool up = false, accepted = false;
        _client.connect([&](bool ok) { up = ok; }, qb::io::uri{"tcp://127.0.0.1:" + std::to_string(_listener.local_endpoint().port())});
        ASSERT_TRUE(run_until([&] {
            if (!accepted && _listener.accept(_peer) == qb::io::SocketStatus::Done) {
                accepted = true;
                _peer.set_nonblocking(true);
            }
            if (accepted)
                serve();
            return accepted && up;
        }));
    }

    /// Whether the client's next command is there, `verb`.
    bool
    here(std::string const &verb) {
        std::array<char, 512> room;
        const int             n = _peer.read(room.data(), room.size());
        if (n > 0)
            _seen.append(room.data(), static_cast<std::size_t>(n));
        if (_seen.find("\r\n" + verb + "\r\n") == std::string::npos)
            return false;
        _seen.clear();
        return true;
    }
    bool
    asked(std::string const &verb) {
        return run_until([&] { return here(verb); });
    }

    void
    answer(std::string const &reply) {
        ASSERT_EQ(_peer.write(reply.data(), reply.size()), static_cast<int>(reply.size()));
    }

    static std::string
    page(Scan const &scan, std::string const &cursor, std::string const &item) {
        return "*2\r\n" + bulk(cursor) + (scan.pairs ? "*2\r\n" + bulk(item) + bulk("1") : "*1\r\n" + bulk(item));
    }

    template <typename View>
    void
    every_page_comes(View const &made) {
        for (auto const &scan : scans) {
            SCOPED_TRACE(scan.name);
            Told        told;
            Ended<View> view{made};
            begin(*view, scan, told);
            view.end();
            ASSERT_TRUE(asked(scan.name));
            answer(page(scan, "7", "first"));
            ASSERT_TRUE(asked(scan.name)) << "the second page is asked for";
            answer(page(scan, "0", "second"));
            EXPECT_TRUE(run_until([&] { return told.times != 0; }));
            EXPECT_EQ(told.times, 1);
            EXPECT_TRUE(told.ok) << told.error;
            EXPECT_EQ(told.items, (std::vector<std::string>{"first", "second"}));
            EXPECT_TRUE(view.untouched());
        }
    }

    qb::io::tcp::listener _listener;
    qb::io::tcp::socket   _peer;
    std::string           _seen;
    Client                _client;
};

} // namespace view_ends_first_test

using namespace view_ends_first_test;

TEST_F(ViewEndsFirst, AScanThroughARetryingViewAsksForEveryPage) {
    ASSERT_NO_FATAL_FAILURE(connect());
    every_page_comes(_client.retrying());
}

TEST_F(ViewEndsFirst, AScanThroughARedirectingViewAsksForEveryPage) {
    ASSERT_NO_FATAL_FAILURE(connect());
    every_page_comes(_client.following_redirects([](std::string const &, std::uint16_t) -> Client * { return nullptr; }));
}

// The handshake is over when the first page comes: the handle writes nothing more, and the scan is told so.
TEST_F(ViewEndsFirst, AScanThroughAHandshakesHandleIsToldTheHandshakeIsOver) {
    for (auto const &scan : scans) {
        SCOPED_TRACE(scan.name);
        Told                         told;
        std::optional<Ended<Handle>> handle;
        _client.set_handshake([&](Handle &link) -> qb::io::async::task<bool> {
            handle.emplace(link);
            begin(**handle, scan, told);
            handle->end();
            co_return true;
        });
        ASSERT_NO_FATAL_FAILURE(connect());
        ASSERT_TRUE(asked(scan.name));
        answer(page(scan, "7", "first"));
        EXPECT_TRUE(run_until([&] { return told.times != 0; }));
        EXPECT_EQ(told.times, 1);
        EXPECT_FALSE(told.ok);
        EXPECT_EQ(told.error, "handshake over");
        EXPECT_TRUE(handle->untouched());
        _client.disconnect();
        _peer.disconnect();
    }
}

// A MULTI, an EXEC, a DISCARD or a RESET given to a handshake's handle is answered once the handle is gone.
TEST_F(ViewEndsFirst, ATransactionOfAHandshakesHandleIsAnsweredWithoutIt) {
    int                          told = 0;
    std::optional<Ended<Handle>> handle;
    bool                         open_while_there = true;
    _client.set_handshake([&](Handle &link) -> qb::io::async::task<bool> {
        handle.emplace(link);
        auto const any = [&](auto &&) {
            ++told;
        };
        (**handle).multi(any);
        (**handle).exec<std::string>(any);
        (**handle).multi(any);
        (**handle).discard(any);
        (**handle).multi(any);
        (**handle).reset(any);
        (**handle).multi(any);
        open_while_there = (**handle).is_in_multi();
        handle->end();
        co_return true;
    });
    ASSERT_NO_FATAL_FAILURE(connect());
    EXPECT_FALSE(open_while_there) << "no MULTI was answered yet";
    answer("+OK\r\n*0\r\n+OK\r\n+OK\r\n+OK\r\n+RESET\r\n+OK\r\n");
    EXPECT_TRUE(run_until([&] { return told == 7; })) << told;
    EXPECT_TRUE(handle->untouched()) << "written where the handle was";
}

// While the handle is there, it knows what its own transaction is at, and so do its copies: a copy is the same handle.
TEST_F(ViewEndsFirst, ACopyOfAHandshakesHandleKnowsItsTransaction) {
    std::vector<bool> open, copy_open;
    _client.set_handshake([&](Handle &link) -> qb::io::async::task<bool> {
        const Handle copy = link;
        const auto   note = [&] {
            open.push_back(link.is_in_multi());
            copy_open.push_back(copy.is_in_multi());
        };
        note();
        (void) co_await link.multi();
        note();
        (void) co_await link.exec<std::string>();
        note();
        co_return true;
    });
    ASSERT_NO_FATAL_FAILURE(connect([&] {
        if (here("MULTI"))
            answer("+OK\r\n");
        else if (here("EXEC"))
            answer("*0\r\n");
    }));
    EXPECT_EQ(open, (std::vector<bool>{false, true, false}));
    EXPECT_EQ(copy_open, open);
}
