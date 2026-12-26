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
 *
 * `auto get = redis.following_redirects(nodes).get("k");` ends its view with the statement too, and `co_await get;` comes in a
 * later one. Those cases put another view, of another client, where the first was: a command that follows a pointer to the
 * view it was made on arrives at the other server.
 */

#include <gtest/gtest.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <functional>
#include <memory>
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
    /// Ends it, and `other` is where it was: what follows a pointer to the first reaches the second.
    void
    become(View const &other) {
        end();
        _view = new (_room.data()) View(other);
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

/// Awaits `*awaitable` in a statement of its own, later than the one that made it.
template <typename Awaitable, typename Told>
qb::io::async::task<void>
await_later(Awaitable *awaitable, std::optional<Told> *told) {
    told->emplace(co_await *awaitable);
}

/// Another server and its client, held in its handshake when asked: a command that follows a pointer to a view that is
/// gone, to the view that took its place, arrives here.
struct Elsewhere {
    qb::io::tcp::listener listener;
    qb::io::tcp::socket   peer;
    std::string           seen;
    Client                client;
    std::optional<Handle> handle; ///< of its handshake, which waits until `over`
    bool                  over = false;

    Elsewhere() {
        EXPECT_EQ(listener.listen_v4(0, "127.0.0.1"), qb::io::SocketStatus::Done);
        listener.set_nonblocking(true);
    }
    Elsewhere(Elsewhere const &)            = delete;
    Elsewhere &operator=(Elsewhere const &) = delete;
    ~Elsewhere() {
        over = true; // its hook reads this object: over before it goes
        run_until([&] { return !handle || client.is_connected(); });
    }

    void
    connect(bool const held = false) {
        if (held)
            client.set_handshake([this](Handle &link) -> qb::io::async::task<bool> {
                handle.emplace(link);
                while (!over)
                    co_await qb::io::async::sleep(1ms);
                co_return true;
            });
        bool accepted = false;
        client.connect([](bool) {}, qb::io::uri{"tcp://127.0.0.1:" + std::to_string(listener.local_endpoint().port())});
        ASSERT_TRUE(run_until([&] {
            if (!accepted && listener.accept(peer) == qb::io::SocketStatus::Done) {
                accepted = true;
                peer.set_nonblocking(true);
            }
            return accepted && (held ? handle.has_value() : client.is_connected());
        }));
    }

    /// Whether anything was written to this server.
    [[nodiscard]] bool
    reached() {
        std::array<char, 512> room;
        const int             n = peer.read(room.data(), room.size());
        if (n > 0)
            seen.append(room.data(), static_cast<std::size_t>(n));
        return !seen.empty();
    }
};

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

    /// What `made` gave to be awaited -- by a command group, by command() -- is awaited once `made` has ended and `decoy`, a
    /// view of the client of `other`, is where it was: each command is still the client's it was made for.
    template <typename View>
    void
    awaited_once_the_view_is_gone(View const &made, View const &decoy, Elsewhere &other) {
        Ended<View> view{made};
        auto        get  = (*view).get("k");
        auto        incr = (*view).template command<long long>("INCR", "n");
        view.become(decoy);

        std::optional<qb::redis::Reply<std::optional<std::string>>> got;
        qb::io::async::coro_scheduler().spawn(await_later(&get, &got));
        ASSERT_TRUE(asked("GET")) << "the command of a group did not reach the client its view was made on";
        answer(bulk("v"));
        ASSERT_TRUE(run_until([&] { return got.has_value(); }));
        EXPECT_TRUE(got->ok()) << got->error();
        EXPECT_EQ(got->result(), "v");

        std::optional<qb::redis::Reply<long long>> counted;
        qb::io::async::coro_scheduler().spawn(await_later(&incr, &counted));
        ASSERT_TRUE(asked("INCR")) << "command() did not reach the client its view was made on";
        answer(":7\r\n");
        ASSERT_TRUE(run_until([&] { return counted.has_value(); }));
        EXPECT_TRUE(counted->ok()) << counted->error();
        EXPECT_EQ(counted->result(), 7);

        EXPECT_FALSE(other.reached()) << "a command went through the view that took the place of its own: " << other.seen;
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

// `auto get = redis.following_redirects(nodes).get("k");` then `co_await get;`: the view ended with the first statement.
TEST_F(ViewEndsFirst, AnAwaitableOfARedirectingViewIsAwaitedOnceTheViewIsGone) {
    ASSERT_NO_FATAL_FAILURE(connect());
    Elsewhere other;
    ASSERT_NO_FATAL_FAILURE(other.connect());
    const auto no_node = [](std::string const &, std::uint16_t) -> Client * {
        return nullptr;
    };
    awaited_once_the_view_is_gone(_client.following_redirects(no_node), other.client.following_redirects(no_node), other);
}

TEST_F(ViewEndsFirst, AnAwaitableOfARetryingViewIsAwaitedOnceTheViewIsGone) {
    ASSERT_NO_FATAL_FAILURE(connect());
    Elsewhere other;
    ASSERT_NO_FATAL_FAILURE(other.connect());
    awaited_once_the_view_is_gone(_client.retrying(), other.client.retrying(), other);
}

// The redirection such an awaitable is answered is followed with what its own copy of the view holds: its resolver, its bound.
TEST_F(ViewEndsFirst, ARedirectionIsFollowedByTheAwaitablesOwnCopyOfTheView) {
    ASSERT_NO_FATAL_FAILURE(connect());
    Elsewhere node, other;
    ASSERT_NO_FATAL_FAILURE(node.connect());
    ASSERT_NO_FATAL_FAILURE(other.connect());
    int                   resolved = 0, resolved_by_the_other = 0;
    auto                  made = _client.following_redirects([&](std::string const &, std::uint16_t) {
        ++resolved;
        return &node.client;
    });
    Ended<decltype(made)> view{made};
    auto                  get = (*view).get("k");
    view.become(other.client.following_redirects([&](std::string const &, std::uint16_t) {
        ++resolved_by_the_other;
        return &other.client;
    }));

    std::optional<qb::redis::Reply<std::optional<std::string>>> got;
    qb::io::async::coro_scheduler().spawn(await_later(&get, &got));
    ASSERT_TRUE(asked("GET"));
    answer("-MOVED 1 127.0.0.1:1\r\n");
    ASSERT_TRUE(run_until([&] { return node.reached(); })) << "the redirection was not followed to the node of its own resolver";
    EXPECT_NE(node.seen.find("\r\nGET\r\n"), std::string::npos) << node.seen;
    const std::string value = bulk("moved");
    ASSERT_EQ(node.peer.write(value.data(), value.size()), static_cast<int>(value.size()));
    ASSERT_TRUE(run_until([&] { return got.has_value(); }));
    EXPECT_TRUE(got->ok()) << got->error();
    EXPECT_EQ(got->result(), "moved");
    EXPECT_EQ(resolved, 1);
    EXPECT_EQ(resolved_by_the_other, 0);
    EXPECT_EQ(_client.stats().redirects, 1u);
    EXPECT_FALSE(other.reached()) << other.seen;
}

// An awaitable made on a handshake's handle keeps a copy of it, which is the same handle. Awaited in the hook's next
// statement, the handle it was made on gone, it writes on the link of its own handshake; awaited once the hook is over, it
// is told so, and writes nothing.
TEST_F(ViewEndsFirst, AnAwaitableOfAHandshakesHandleKeepsItsOwnCopyOfTheHandle) {
    Elsewhere other;
    ASSERT_NO_FATAL_FAILURE(other.connect(true));
    using Ping = decltype(std::declval<Handle &>().ping());
    using Pong = decltype(std::declval<Ping &>().await_resume());
    std::optional<Ended<Handle>> handle;
    std::unique_ptr<Ping>        kept;
    std::optional<bool>          ponged, echoed;
    _client.set_handshake([&](Handle &link) -> qb::io::async::task<bool> {
        handle.emplace(link);
        auto ping = (**handle).ping();
        auto echo = (**handle).command<std::string>("ECHO", "x"); // command() keeps its own copy too
        kept.reset(new Ping((**handle).ping()));                  // made in place: an awaitable is not copied
        handle->become(*other.handle);
        ponged = (co_await ping).ok();
        echoed = (co_await echo).ok();
        co_return true;
    });
    ASSERT_NO_FATAL_FAILURE(connect([&] {
        if (here("PING"))
            answer("+PONG\r\n");
        if (here("ECHO"))
            answer(bulk("x"));
    }));
    EXPECT_EQ(ponged, true) << "written on the link of the handshake it was made in";
    EXPECT_EQ(echoed, true) << "command() too";

    std::optional<Pong> late;
    qb::io::async::coro_scheduler().spawn(await_later(kept.get(), &late));
    ASSERT_TRUE(run_until([&] { return late.has_value(); }));
    EXPECT_FALSE(late->ok());
    EXPECT_EQ(late->error(), "handshake over");
    EXPECT_FALSE(other.reached()) << "a command went through the handle that took the place of its own: " << other.seen;
}
