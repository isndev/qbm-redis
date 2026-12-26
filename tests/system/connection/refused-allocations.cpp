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
 * @file refused-allocations.cpp
 * @brief A client that is refused memory: each command is told once, and never takes another's reply (Huly QB-1284).
 *
 * System tier: a loopback socket and no redis daemon. The test is the server and the client on one thread, and replaces the
 * global allocation functions. Each case is played again and again, one more allocation of the client's made each time and
 * the next one refused, until it asks for no more. What the test itself allocates is never refused.
 *
 *   - RefusedAllocations: the replies of the commands, read.
 *   - RefusedCommands: a command asked for -- by a callback, awaited, through a view --, on a client that is ready,
 *     connecting, or was never connected. The server answers each command by itself, so a reply given to another shows.
 *   - RefusedLoss: the link lost with commands in flight, a reconnection armed or not.
 *   - RefusedConnect: every way to connect, with commands held meanwhile, accepted or refused by the server.
 *   - RefusedConsumer: subscriptions, messages, and their replay on the next link.
 */

#include <gtest/gtest.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <deque>
#include <functional>
#include <memory>
#include <new>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>
#ifdef __GLIBC__
#include <malloc.h>
#endif
#include <qb/io/async.h>
#include <qb/io/async/coroutine.h>
#include <qb/io/tcp/listener.h>
#include <qb/io/tcp/socket.h>
#include <qbm/redis/redis.h>
#include "qb_test_global_allocation.h" // qb's tests/shared: the twenty global allocation forms, replaced

using namespace std::chrono_literals;

namespace refused_allocations_test {

using Client      = qb::redis::tcp::client;
using Nodes       = qb::redis::node_pool<Client>;
using CbConsumer  = qb::redis::tcp::cb_consumer;
using CoConsumer  = qb::redis::tcp::co_consumer;
using Command     = std::vector<std::string>;
using RetryPolicy = qb::redis::RetryPolicy;
using State       = qb::io::connection_state;

inline thread_local bool counting = false; ///< the window is open on this thread
inline thread_local int  spare    = 0;     ///< so many of its allocations are made, the next one refused
inline thread_local bool refused  = false;

} // namespace refused_allocations_test

bool
qb::test::global_allocation::admit([[maybe_unused]] std::size_t bytes) noexcept {
#if defined(_ITERATOR_DEBUG_LEVEL) && _ITERATOR_DEBUG_LEVEL != 0
    // MSVC's debug library asks for a proxy in moves that are noexcept: granted, and any other request of its size with
    // it -- in that library's build alone; every other build refuses each request, that host's release one included.
    if (bytes == sizeof(std::_Container_proxy))
        return true;
#endif
    using namespace refused_allocations_test;
    if (!counting || refused || spare-- > 0)
        return true;
    refused = true;
    return false;
}

namespace refused_allocations_test {

/// What the test keeps is its own memory, never refused.
class Aside {
    bool _was = std::exchange(counting, false);

public:
    Aside() = default;
    ~Aside() {
        counting = _was;
    }
    Aside(Aside const &)            = delete;
    Aside &operator=(Aside const &) = delete;
};

/// So many allocations made, the next one refused, from here.
void
count_from_here(int before) {
    refused  = false;
    spare    = before;
    counting = true;
}

/// So many allocations as nothing here asks for: counted, and none of them refused.
inline constexpr int plenty = 1 << 20;

/// The blocks qb keeps on a thread for the next coroutines, taken from it: a frame then asks for its own.
class KeptFrames {
    using Frames = qb::io::async::detail::CoroutineFrameAllocator;
    std::vector<std::pair<void *, std::size_t>> _taken;

public:
    KeptFrames() = default;
    ~KeptFrames() {
        for (auto const &[block, size] : _taken)
            Frames::deallocate(block, size);
    }
    KeptFrames(KeptFrames const &)            = delete;
    KeptFrames &operator=(KeptFrames const &) = delete;

    void
    take() {
        for (std::size_t size = Frames::kAlign; size <= Frames::kAlign * Frames::kMaxBucket; size += Frames::kAlign)
            for (bool kept = true; kept;) {
                count_from_here(plenty);
                void *const block = Frames::allocate(size);
                counting          = false;
                kept              = spare == plenty; // a new block asks for itself, and may for its place among the ready ones
                _taken.emplace_back(block, size);
            }
    }
};
inline thread_local std::optional<KeptFrames> kept_frames;

/// From here the client's allocations are counted, and the `nth` one refused.
void
refuse(int nth) {
    counting = false;
    kept_frames.emplace().take();
    count_from_here(nth);
}

/// Two sockets over the loopback interface. What this thread sent over it before has arrived once an octet has crossed: the
/// interface hands over in order, and macOS does so on a thread of its own, after the call that sent has returned.
class Loopback {
    qb::io::tcp::socket _near, _far;

public:
    Loopback() {
        const Aside           aside;
        qb::io::tcp::listener door;
        EXPECT_EQ(door.listen_v4(0, "127.0.0.1"), qb::io::SocketStatus::Done);
        EXPECT_EQ(_near.connect_v4("127.0.0.1", door.local_endpoint().port()), qb::io::SocketStatus::Done);
        EXPECT_EQ(door.accept(_far), qb::io::SocketStatus::Done);
        EXPECT_EQ(_near.set_optval(IPPROTO_TCP, TCP_NODELAY, 1), 0);
        EXPECT_EQ(_far.set_nonblocking(false), 0); // it waits for its octet
    }

    static void
    cross() {
        const Aside     aside;
        static Loopback way;
        char            octet = 'x';
        EXPECT_EQ(way._near.write(&octet, 1), 1);
        EXPECT_EQ(way._far.read(&octet, 1), 1);
    }
};

template <typename Pred>
bool
run_until(Pred &&pred, std::chrono::milliseconds timeout = 5000ms) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (!pred() && std::chrono::steady_clock::now() < deadline)
        qb::io::async::run(EVRUN_NOWAIT);
    return pred();
}

std::string
bulk(std::string const &text) {
    return "$" + std::to_string(text.size()) + "\r\n" + text + "\r\n";
}

/// How many commands a client sends, from its first, before the place of the next one's reply asks for memory: a reply waits
/// in a deque of two-word entries, whose blocks differ from one standard library to the next.
int
commands_of_a_block() {
    static const int count = [] {
        std::deque<std::array<void *, 2>> replies;
        for (int n = 0;; ++n) {
            count_from_here(1 << 20);
            replies.emplace_back();
            counting = false;
            if (n > 0 && spare != 1 << 20)
                return n;
        }
    }();
    return count;
}

/// How one command ended.
struct Told {
    int         times = 0;
    bool        ok    = false;
    bool        right = false; ///< ok, with the value the server gave it
    std::string error{};
    int         threw = 0; ///< the call itself was refused, and said so
};

template <typename Reply, typename Right>
void
tell(Told &told, Reply const &reply, Right const &right) {
    const Aside aside;
    ++told.times;
    told.ok    = reply.ok();
    told.right = reply.ok() && right(reply.result());
    told.error = reply.error();
}

/// One command: how it is asked for, by a callback or awaited, the server's reply, and what that reply brings.
struct Row {
    char const                           *name;
    std::function<void(Client &, Told &)> called, awaited;
    std::string                           reply;
    bool                                  is_error = false;
};

template <typename Call, typename Right>
Row
row(char const *name, std::string reply, Call call, Right right, bool is_error = false) {
    return Row{
        name, [call, right](Client &client, Told &told) { call(client, [&told, right](auto &&reply_) { tell(told, reply_, right); }); },
        [call, right](Client &client, Told &told) {
            qb::io::async::coro_scheduler().spawn([](Client &c, Told &t, Call ask, Right is_right) -> qb::io::async::task<void> {
                auto reply_ = co_await ask(c);
                tell(t, reply_, is_right);
            }(client, told, call, right));
        },
        std::move(reply), is_error
    };
}

std::vector<Row>
rows() {
    static const std::string text(300, 'v');
    return {
        row(
            "AnInteger", ":42\r\n", [](Client &c, auto... f) -> decltype(auto) { return c.incr(std::move(f)..., "k"); },
            [](auto const &v) { return v == 42; }),
        row(
            "AStatus", "+OK\r\n", [](Client &c, auto... f) -> decltype(auto) { return c.set(std::move(f)..., "k", "v"); },
            [](auto const &) { return true; }),
        row(
            "ALongString", bulk(text), [](Client &c, auto... f) -> decltype(auto) { return c.get(std::move(f)..., "k"); },
            [](auto const &v) { return v && *v == text; }),
        row(
            "AListOfLongStrings", "*3\r\n" + bulk(text) + bulk("x") + bulk(text),
            [](Client &c, auto... f) -> decltype(auto) { return c.lrange(std::move(f)..., "k", 0, -1); },
            [](auto const &v) { return v.size() == 3 && v[0] == text && v[1] == "x" && v[2] == text; }),
        row(
            "ACommandThatWaits", "*2\r\n" + bulk("k") + bulk(text), // no deadline runs while it is in flight: its reply starts one
            [](Client &c, auto... f) -> decltype(auto) { return c.blpop(std::move(f)..., std::vector<std::string>{"k"}, 0LL); },
            [](auto const &v) { return v && v->first == "k" && v->second == text; }),
        row(
            "ARefusalOfTheServer", "-WRONGTYPE " + std::string(200, 'w') + "\r\n",
            [](Client &c, auto... f) -> decltype(auto) { return c.get(std::move(f)..., "k"); }, [](auto const &) { return false; }, true)
    };
}

// ---------------------------------------------------------------------------------------------------------------------
// A server that answers each command by itself
// ---------------------------------------------------------------------------------------------------------------------

/// A server that reads whole commands and answers each: a value names the key it was asked, so a shifted reply shows.
struct Echo {
    struct Link {
        qb::io::tcp::socket      sock;
        std::string              in;
        bool                     open = true, in_multi = false, off = false;
        std::vector<std::string> queued;
        std::set<std::string>    channels;

        /// Ended with a reset: the cases open some thousands of links, and each one ended in order keeps its port a minute
        /// or two -- a host whose ports are all kept refuses the next connection, of this program and of any other.
        ~Link() {
            struct linger hard{};
            hard.l_onoff  = 1;
            hard.l_linger = 0;
            (void) sock.set_optval(SOL_SOCKET, SO_LINGER, hard);
            sock.close(QB_SD_NONE);
        }
    };

    qb::io::tcp::listener              listener;
    std::vector<std::unique_ptr<Link>> links;
    std::vector<Command>               seen;
    bool                               silent     = false; ///< read, and never answer
    bool                               wrong_pass = false;
    int                                loading    = 0; ///< so many GET of "key" are answered -LOADING first
    std::string                        moved_to{};     ///< a GET is answered -MOVED to this node

    Echo() {
        EXPECT_EQ(listener.listen_v4(0, "127.0.0.1"), qb::io::SocketStatus::Done);
        listener.set_nonblocking(true);
    }

    [[nodiscard]] std::string
    endpoint() const {
        return "127.0.0.1:" + std::to_string(listener.local_endpoint().port());
    }
    [[nodiscard]] qb::io::uri
    uri() const {
        return qb::io::uri{"tcp://" + endpoint()};
    }

    void
    turn() {
        const Aside aside;
        for (;;) {
            auto link = std::make_unique<Link>();
            if (listener.accept(link->sock) != qb::io::SocketStatus::Done)
                break;
            link->sock.set_nonblocking(true);
            links.push_back(std::move(link));
        }
        for (auto &link : links) {
            if (!link->open)
                continue;
            char bytes[8192];
            int  n;
            while ((n = link->sock.read(bytes, sizeof(bytes))) > 0)
                link->in.append(bytes, static_cast<std::size_t>(n));
            if (n == 0 || !qb::io::socket::not_recv_error(qb::io::socket::get_last_errno()))
                link->open = false; // the client ended it
            for (auto &command : parse(link->in)) {
                const auto reply = silent ? std::string{} : answer(*link, command);
                seen.push_back(std::move(command));
                if (!reply.empty())
                    send(*link, reply);
            }
        }
    }

    void
    send(Link &link, std::string const &bytes) {
        const Aside aside;
        if (link.open)
            (void) link.sock.write(bytes.data(), bytes.size()); // the client may have dropped the link
    }

    /// How many links the client has not ended.
    [[nodiscard]] std::size_t
    open_links() const {
        std::size_t n = 0;
        for (auto const &link : links)
            n += link->open;
        return n;
    }

    /// Every link ends, from this side.
    void
    drop() {
        const Aside aside;
        for (auto &link : links)
            if (std::exchange(link->open, false))
                link->sock.disconnect();
    }

    /// `payload` published on `channel`: to every link subscribed to it.
    void
    publish(std::string const &channel, std::string const &payload) {
        const Aside aside;
        for (auto &link : links)
            if (link->channels.contains(channel))
                send(*link, "*3\r\n" + bulk("message") + bulk(channel) + bulk(payload));
    }

private:
    static std::vector<Command>
    parse(std::string &in) {
        std::vector<Command> out;
        for (;;) {
            auto end = in.find("\r\n");
            if (in.empty() || end == std::string::npos)
                return out;
            EXPECT_EQ(in[0], '*') << "the bytes of a command that did not leave: " << in;
            if (in[0] != '*')
                return out;
            const int   count = std::stoi(in.substr(1, end - 1));
            std::size_t pos   = end + 2;
            Command     command;
            for (int i = 0; i < count; ++i) {
                end = in.find("\r\n", pos);
                if (end == std::string::npos)
                    return out;
                const auto size = static_cast<std::size_t>(std::stoul(in.substr(pos + 1, end - pos - 1)));
                if (in.size() < end + 2 + size + 2)
                    return out;
                command.push_back(in.substr(end + 2, size));
                pos = end + 2 + size + 2;
            }
            in.erase(0, pos);
            out.push_back(std::move(command));
        }
    }

    std::string
    answer(Link &link, Command const &command) {
        auto const &verb = command[0];
        if (verb == "CLIENT" && command[1] == "REPLY") {
            link.off = command[2] == "OFF";
            return link.off ? "" : "+OK\r\n";
        }
        if (link.off)
            return "";
        if (verb == "MULTI")
            return std::exchange(link.in_multi, true) ? "-ERR MULTI calls can not be nested\r\n" : "+OK\r\n";
        if (verb == "RESET") {
            link.in_multi = false;
            link.queued.clear();
            link.channels.clear();
            return "+RESET\r\n";
        }
        if (verb == "EXEC" || verb == "DISCARD") {
            if (!std::exchange(link.in_multi, false))
                return "-ERR " + verb + " without MULTI\r\n";
            const auto queued = std::exchange(link.queued, {});
            if (verb == "DISCARD")
                return "+OK\r\n";
            std::string replies = "*" + std::to_string(queued.size()) + "\r\n";
            for (auto const &reply : queued)
                replies += reply;
            return replies;
        }
        if (link.in_multi) {
            link.queued.push_back(value(link, command));
            return "+QUEUED\r\n";
        }
        return value(link, command);
    }

    std::string
    value(Link &link, Command const &command) {
        auto const &verb = command[0];
        if (verb == "AUTH")
            return wrong_pass ? "-WRONGPASS invalid username-password pair or user is disabled.\r\n" : "+OK\r\n";
        if (verb == "GET") {
            if (loading > 0 && command[1] == "key") {
                --loading;
                return "-LOADING Redis is loading the dataset in memory\r\n";
            }
            return moved_to.empty() ? bulk(command[1]) : "-MOVED 3999 " + moved_to + "\r\n";
        }
        if (verb == "BLPOP")
            return "*2\r\n" + bulk(command[1]) + bulk("popped");
        if (verb == "DEL")
            return ":" + std::to_string(command.size() - 1) + "\r\n";
        if (verb == "UNSUBSCRIBE" && command.size() == 1) { // of everything: one confirmation each, or one that names none
            std::string replies;
            while (!link.channels.empty()) {
                const auto name = *link.channels.begin();
                replies += value(link, {verb, name});
            }
            return replies.empty() ? "*3\r\n" + bulk("unsubscribe") + "$-1\r\n:0\r\n" : replies;
        }
        if (verb == "SUBSCRIBE" || verb == "UNSUBSCRIBE") {
            std::string replies;
            for (std::size_t i = 1; i < command.size(); ++i) {
                if (verb == "SUBSCRIBE")
                    link.channels.insert(command[i]);
                else
                    link.channels.erase(command[i]);
                replies += "*3\r\n" + bulk(verb == "SUBSCRIBE" ? "subscribe" : "unsubscribe") + bulk(command[i]) + ":"
                           + std::to_string(link.channels.size()) + "\r\n";
            }
            return replies;
        }
        return "+OK\r\n";
    }
};

/// The connection policy of the cases: three attempts, a millisecond apart.
RetryPolicy
quick() {
    return RetryPolicy{}.with_max_attempts(3).with_initial_delay(1ms).with_jitter(false).with_connect_timeout(2000ms);
}

/// The client, its server, and the node a redirection names.
struct Scene {
    Echo         server, other;
    Nodes        nodes{{}, 2000ms};
    Client       client;
    int          downs = 0, losses = 0;
    qb::duration longest{}; ///< of the commands completed, on a client that is watched

    explicit Scene(bool watched = false) {
        client.on_down([this](qb::io::down_reason) { ++downs; });
        client.on_disconnected([this](qb::io::down_reason) { ++losses; });
        if (watched) {
            client.set_command_timeout(30s);
            client.set_latency_stats(true);
            client.on_command_complete([this](qb::redis::command_info const &info) { longest = std::max(longest, info.duration); });
        }
    }

    template <typename Pred>
    bool
    until(Pred &&pred, std::chrono::milliseconds timeout = 4000ms) {
        return run_until(
            [&] {
                server.turn();
                other.turn();
                return pred();
            },
            timeout);
    }

    /// The loop turned until nothing the case began can still be on its way: at each turn, what was sent has arrived.
    void
    settle() {
        int turns = 0;
        (void) until([&] {
            Loopback::cross();
            return ++turns > 8;
        });
    }

    [[nodiscard]] bool
    up() {
        const Aside aside;
        bool        ok = false, told = false;
        client.connect([&](bool ready) { told = true, ok = ready; }, server.uri(), 2000ms);
        return until([&] { return told; }) && ok;
    }

    /// So many commands sent and answered that the place of the reply of the second one from here asks for memory.
    void
    fill_a_block() {
        const Aside aside;
        int         answered = 0;
        const int   n        = commands_of_a_block() - 1;
        for (int i = 0; i < n; ++i)
            client.get([&](auto &&) { ++answered; }, "filler");
        EXPECT_TRUE(until([&] { return answered >= n; }));
        server.seen.clear();
    }

    /// A GET as long as the memory the client writes in, `spared` bytes but: past them, the next command asks for more.
    void
    fill_the_room(Told &told, std::size_t spared = 0) {
        const Aside aside;
        auto       &out    = client.out();
        const auto  room   = out.capacity() - out.size();
        const auto  around = std::string{"*2\r\n$3\r\nGET\r\n$0000\r\n\r\n"}.size();
        ASSERT_TRUE(room > around + spared + 1000 && room < around + spared + 10000) << room;
        std::string key(room - around - spared, 'k');
        client.get([&told, key](auto &&reply) { tell(told, reply, [&](auto const &v) { return v == key; }); }, key);
        ASSERT_EQ(out.capacity() - out.size(), spared);
    }

    /// The client goes on: connected again if it must be, it has every reply of its own.
    void
    goes_on() {
        settle();
        if (client.state() != State::ready) {
            (void) until([&] { return client.state() == State::ready || client.state() == State::down || client.state() == State::idle; });
            if (client.state() != State::ready) {
                EXPECT_TRUE(up()) << "it connects when nothing is refused";
                settle(); // the server has taken the link
            }
        }
        const bool in_multi = !server.links.empty() && server.links.back()->in_multi;
        EXPECT_EQ(client.is_in_multi(), in_multi) << "the client knows whether a transaction is open";
        Told       after[2], batch;
        const auto asked = qb::mono_now();
        longest          = {};
        client.get([&](auto &&reply) { tell(after[0], reply, [](auto const &v) { return v == "after"; }); }, "after");
        client.get([&](auto &&reply) { tell(after[1], reply, [](auto const &v) { return v == "it"; }); }, "it");
        qb::redis::oneway_batch sets;
        (void) sets.add("SET", "k", "v");
        client.send_oneway([&](auto &&reply) { tell(batch, reply, [](auto const &) { return true; }); }, std::move(sets));
        EXPECT_TRUE(until([&] { return after[0].times && after[1].times && batch.times; }));
        EXPECT_EQ(after[0].right, !in_multi) << after[0].error;
        EXPECT_EQ(after[1].right, !in_multi) << after[1].error;
        EXPECT_EQ(batch.ok, !in_multi) << batch.error;
        EXPECT_LE(longest, qb::mono_now() - asked) << "timed from another command's departure";
        EXPECT_EQ(client.pending_reply_count(), 0u);
        if (!::testing::Test::HasFailure())
            client.await(); // nothing is waited for: it returns
        client.disconnect();
        settle();
    }
};

/// Plays a case with each allocation refused in turn, until none is. `play` opens the window with `refuse(nth)`. Each time on
/// a thread of its own: what qb keeps for the next coroutine, or the next pass, is asked for again.
template <typename Play>
void
each_refused(std::string const &what, Play &&play) {
    bool more = true;
    for (int nth = 0; more && !::testing::Test::HasFailure(); ++nth) {
        ASSERT_LT(nth, 3000);
        std::thread{[&] {
            SCOPED_TRACE(what + ", allocation " + std::to_string(nth));
            qb::io::async::init();
            play(nth);
            counting = false;
            more     = refused;
            kept_frames.reset();
            qb::io::async::run_for(1ms);
            qb::io::async::listener::current.reset_coro_scheduler();
            qb::io::async::listener::current.clear();
        }}.join();
        EXPECT_TRUE(more || nth > 0) << "the premise: the case asks for memory";
    }
}

/// A command as the application asks for it.
struct Ask {
    char const                          *name;
    std::function<void(Scene &, Told &)> ask;
    std::function<void(Scene &)>         before = {};    ///< on the server, before the client asks
    bool                                 multi  = false; ///< a transaction is open when it is asked
};

template <typename Call, typename Right>
Ask
called(char const *name, Call call, Right right, bool multi = false) {
    return Ask{
        name, [call, right](Scene &s, Told &told) { call(s.client, [&told, right](auto &&reply) { tell(told, reply, right); }); }, {}, multi
    };
}

template <typename Call, typename Right>
qb::io::async::task<void>
awaited_flow(Client &client, Told &told, Call call, Right right) {
    try {
        auto reply = co_await call(client);
        tell(told, reply, right);
    } catch (std::bad_alloc const &) {
        ++told.threw;
    }
}

template <typename Call, typename Right>
Ask
awaited(char const *name, Call call, Right right, bool multi = false) {
    return Ask{
        name,
        [call, right](Scene &s, Told &told) { qb::io::async::coro_scheduler().spawn(awaited_flow(s.client, told, call, right)); },
        {},
        multi
    };
}

qb::redis::command_retry
retry() {
    qb::redis::command_retry r;
    r.backoff = qb::io::reconnect_policy{}.with_max_attempts(3).with_initial_delay(1ms).with_jitter(false);
    return r;
}

std::vector<Ask>
asks() {
    const auto any = [](auto const &) {
        return true;
    };
    const auto key = [](auto const &v) {
        return v == "key";
    };
    static const std::string large(20000, 'v');

    std::vector<Ask> all{
        called(
            "Get", [](Client &c, auto f) { c.get(std::move(f), "key"); }, key),
        called(
            "SetOfALongValue", [](Client &c, auto f) { c.set(std::move(f), "key", large); }, any),
        called(
            "ACommandThatWaits", [](Client &c, auto f) { c.blpop(std::move(f), std::vector<std::string>{"key"}, 0LL); },
            [](auto const &v) { return v && v->first == "key" && v->second == "popped"; }),
        called(
            "Multi", [](Client &c, auto f) { c.multi(std::move(f)); }, any),
        called(
            "Exec", [](Client &c, auto f) { c.exec<std::string>(std::move(f)); }, [](auto const &v) { return v.empty(); }, true),
        called(
            "Discard", [](Client &c, auto f) { c.discard(std::move(f)); }, any, true),
        called(
            "Reset", [](Client &c, auto f) { c.reset(std::move(f)); }, any, true),
        awaited(
            "AwaitedGet", [](Client &c) { return c.get("key"); }, key),
        awaited(
            "AwaitedSetOfALongValue", [](Client &c) { return c.set("key", large); }, any),
        awaited(
            "AwaitedSetOfALongName", [](Client &c) { return c.set(large, "value"); }, any),
        awaited(
            "AwaitedDelOfTwoNames", [](Client &c) { return c.del(std::vector<std::string>{"key", large}); },
            [](auto const &v) { return v == 2; }),
        awaited(
            "AwaitedExec", [](Client &c) { return c.exec<std::string>(); }, [](auto const &v) { return v.empty(); }, true),
        called(
            "GetRetriedAtOnce", [](Client &c, auto f) { c.retrying(retry()).get(std::move(f), "key"); }, key),
        called(
            "GetRetried", [](Client &c, auto f) { c.retrying(retry()).get(std::move(f), "key"); }, key),
        called(
            "GetRedirected", [](Client &, auto) {}, key),
        Ask{"Batch", [any](Scene &s, Told &told) {
                qb::redis::oneway_batch sets;
                {
                    const Aside aside;
                    for (int i = 0; i < 3; ++i)
                        (void) sets.add("SET", "key", large);
                }
                s.client.send_oneway([&told, any](auto &&reply) { tell(told, reply, any); }, std::move(sets));
            }},
    };
    for (auto &one : all) {
        if (std::string{one.name} == "GetRetried")
            one.before = [](Scene &s) {
                s.server.loading = 1;
            };
        if (std::string{one.name} == "GetRedirected") {
            one.before = [](Scene &s) {
                s.server.moved_to = s.other.endpoint();
            };
            one.ask = [key](Scene &s, Told &told) {
                s.client.following_redirects(s.nodes).get([&told, key](auto &&reply) { tell(told, reply, key); }, "key");
            };
        }
    }
    return all;
}

class RefusedLoop : public ::testing::Test {
protected:
    void
    SetUp() override {
        if (!qb::test::global_allocation::replaced)
            GTEST_SKIP() << "the sanitizer's runtime owns the global allocation functions: nothing can be refused";
    }
};

class RefusedAllocations
    : public RefusedLoop
    , public ::testing::WithParamInterface<Row> {};

// The reply of a command is told to it once: with its value, with the server's refusal, or with the failure of what could not
// be kept of it. The command behind it, answered in the same read, never takes its reply, nor waits for ever. A connection
// that lost its place in the replies ends, and tells everyone; one that goes on answers (Huly QB-1284).
TEST_P(RefusedAllocations, EveryCommandIsToldOnce) {
    Row const &row = GetParam();
    for (bool const awaited : {false, true})
        for (bool const watched : {false, true})
            each_refused(std::string{awaited ? "awaited" : "called"} + (watched ? ", watched" : ""), [&](int nth) {
                Scene s{watched};
                Told  first, second;
                ASSERT_TRUE(s.up());
                s.server.silent = true;
                (awaited ? row.awaited : row.called)(s.client, first);
                // An awaited command is asked for at the scheduler's next turn: before the one behind.
                ASSERT_TRUE(s.until([&] { return s.server.seen.size() == 1; }));
                s.client.get([&](auto &&reply) { tell(second, reply, [](auto const &v) { return v == "behind"; }); }, "behind");
                ASSERT_TRUE(s.until([&] { return s.server.seen.size() == 2; }));
                s.server.silent = false;
                s.server.send(*s.server.links.back(), row.reply + bulk("behind"));
                refuse(nth);
                (void) s.until([&] { return first.times != 0 && second.times != 0; });
                counting = false;
                s.settle();
                EXPECT_EQ(first.times, 1);
                EXPECT_EQ(second.times, 1);
                EXPECT_EQ(first.ok, first.right);
                EXPECT_EQ(second.ok, second.right);
                EXPECT_TRUE(first.ok || !first.error.empty());
                EXPECT_TRUE(second.ok || !second.error.empty());
                if (!refused) {
                    EXPECT_EQ(first.ok, !row.is_error) << first.error;
                    EXPECT_TRUE(second.ok) << second.error;
                }
                s.goes_on();
            });
}
INSTANTIATE_TEST_SUITE_P(Of, RefusedAllocations, ::testing::ValuesIn(rows()), [](auto const &info) { return std::string{info.param.name}; });

class RefusedCommands
    : public RefusedLoop
    , public ::testing::WithParamInterface<Ask> {};

/// Where the client stands when the command is asked for.
enum class When { ready, full, connecting, idle };

// A command is put on the link with its place among the replies, or neither is: refused, it is told so once, by what the call
// throws or by its callback, and the replies of the others stay theirs (Huly QB-1284).
TEST_P(RefusedCommands, IsToldOnceAndTheOthersKeepTheirReplies) {
    Ask const &ask = GetParam();
    for (auto const when : {When::ready, When::full, When::connecting, When::idle})
        for (bool const watched : {false, true}) {
            const bool ready = when == When::ready || when == When::full;
            if (ask.multi && !ready)
                continue; // a transaction is opened on a link
            const std::string what = when == When::ready        ? "ready"
                                     : when == When::full       ? "ready, no room left to write"
                                     : when == When::connecting ? "connecting"
                                                                : "idle";
            each_refused(what + (watched ? ", watched" : ""), [&](int nth) {
                Scene s{watched};
                Told  before, told, behind, connected;
                if (ready) {
                    ASSERT_TRUE(s.up());
                    s.fill_a_block(); // the command before is the first from here, or the MULTI
                    if (ask.multi && when == When::ready) {
                        Told multi;
                        s.client.multi([&](auto &&reply) { tell(multi, reply, [](auto const &) { return true; }); });
                        ASSERT_TRUE(s.until([&] { return multi.times != 0; }));
                    }
                } else if (when == When::connecting)
                    s.client.connect([&](bool ok) { ++connected.times, connected.ok = ok; }, s.server.uri());
                if (when == When::full) { // what is written waits for the loop, and leaves with what is asked, or without it
                    const std::string multi = "*1\r\n$5\r\nMULTI\r\n";
                    ASSERT_NO_FATAL_FAILURE(s.fill_the_room(before, ask.multi ? multi.size() : 0));
                    if (ask.multi)
                        s.client.multi([](auto &&) {});
                } else if (!ask.multi && when != When::idle)
                    s.client.get([&](auto &&reply) { tell(before, reply, [](auto const &v) { return v == "before"; }); }, "before");
                else
                    before.times = 1;
                if (ask.before)
                    ask.before(s);
                if (when != When::full)
                    s.settle();
                const auto left = s.server.seen.size() + (when == When::connecting ? 1 : when != When::full ? 0 : ask.multi ? 2 : 1);
                refuse(nth);
                try {
                    ask.ask(s, told);
                } catch (std::bad_alloc const &) {
                    ++told.threw;
                }
                (void) s.until([&] { return told.times + told.threw != 0; });
                counting = false;
                if (told.threw) {
                    s.settle();
                    EXPECT_LE(s.server.seen.size(), left) << "it left all the same";
                }
                s.client.incr([&](auto &&reply) { ++behind.times, behind.error = reply.error(); }, "behind"); // answered +OK: no integer
                (void) s.until([&] { return behind.times != 0 && before.times != 0; });
                s.settle();
                EXPECT_EQ(told.times + told.threw, 1) << told.times << " told, " << told.threw << " thrown";
                EXPECT_EQ(before.times, 1);
                EXPECT_EQ(behind.times, 1);
                EXPECT_EQ(told.ok, told.right);
                EXPECT_EQ(before.ok, before.right);
                EXPECT_TRUE(told.threw || told.ok || !told.error.empty());
                if (when == When::connecting) {
                    EXPECT_EQ(connected.times, 1);
                }
                if (!refused) {
                    EXPECT_EQ(told.ok, when != When::idle) << told.error;
                }
                if (std::string{ask.name} == "GetRedirected" && s.client.state() == State::ready) {
                    Told again; // the node is connected again, were its connect what was refused
                    ask.ask(s, again);
                    EXPECT_TRUE(s.until([&] { return again.times != 0; }));
                    EXPECT_TRUE(again.right) << again.error;
                }
                s.server.loading = 0;
                s.server.moved_to.clear();
                s.goes_on();
            });
        }
}
INSTANTIATE_TEST_SUITE_P(Of, RefusedCommands, ::testing::ValuesIn(asks()), [](auto const &info) { return std::string{info.param.name}; });

class RefusedBoundary : public RefusedLoop {};

// A MULTI refused while a transaction is open leaves it open: the one-way batch the server would queue in it is refused still
// (Huly QB-1284).
TEST_F(RefusedBoundary, ANestedMultiLeavesTheTransactionOpen) {
    each_refused("MULTI in MULTI", [&](int nth) {
        Scene s;
        ASSERT_TRUE(s.up());
        Told before, nested;
        ASSERT_NO_FATAL_FAILURE(s.fill_the_room(before, std::string{"*1\r\n$5\r\nMULTI\r\n"}.size()));
        s.client.multi([](auto &&) {});
        refuse(nth);
        try {
            s.client.multi([&](auto &&reply) { tell(nested, reply, [](auto const &) { return true; }); });
        } catch (std::bad_alloc const &) {
            ++nested.threw;
        }
        (void) s.until([&] { return nested.times + nested.threw != 0; });
        counting = false;
        EXPECT_EQ(nested.times + nested.threw, 1);
        EXPECT_FALSE(nested.ok);
        s.goes_on();
        EXPECT_EQ(before.times, 1);
    });
}

// The callback of an EXEC refused within its call, or the hook told of it just before, may end that transaction, and open
// another there: the client knows of it, and not of the end of the EXEC that never left (Huly QB-1284).
TEST_F(RefusedBoundary, WhatIsToldWithinTheCallMayEndTheTransactionAndOpenAnother) {
    for (auto const &[by_hook, opens] : {std::pair{false, true}, {true, true}, {true, false}}) {
        bool within = false; // the premise: one of the refusals is told within the call
        each_refused(!by_hook ? "by the callback"
                     : opens  ? "by the hook"
                              : "by the hook, none opened",
                     [&, by_hook, opens](int nth) {
                         Scene s;
                         ASSERT_TRUE(s.up());
                         Told       before, exec, reset, multi;
                         bool       in_the_call = false;
                         const auto another     = [&] {
                             if (!std::exchange(in_the_call, false))
                                 return;
                             const Aside aside;
                             within = true;
                             s.client.reset([&](auto &&r) { tell(reset, r, [](auto const &) { return true; }); });
                             if (opens)
                                 s.client.multi([&](auto &&r) { tell(multi, r, [](auto const &) { return true; }); });
                         };
                         if (by_hook)
                             s.client.on_command_complete([&](qb::redis::command_info const &info) {
                                 if (info.outcome == qb::redis::command_outcome::failed)
                                     another();
                             });
                         ASSERT_NO_FATAL_FAILURE(s.fill_the_room(before, std::string{"*1\r\n$5\r\nMULTI\r\n"}.size()));
                         s.client.multi([](auto &&) {});
                         refuse(nth);
                         in_the_call = true;
                         try {
                             s.client.exec<std::string>([&](auto &&reply) {
                                 tell(exec, reply, [](auto const &v) { return v.empty(); });
                                 if (!by_hook && !reply.ok())
                                     another();
                             });
                         } catch (std::bad_alloc const &) {
                             ++exec.threw;
                         }
                         in_the_call = false;
                         (void) s.until([&] { return exec.times + exec.threw != 0; });
                         counting = false;
                         EXPECT_EQ(exec.times + exec.threw, 1);
                         EXPECT_TRUE(s.until([&] { return multi.times == (opens ? reset.times : 0) && s.client.pending_reply_count() == 0; }));
                         EXPECT_EQ(reset.ok, reset.times == 1);
                         EXPECT_EQ(multi.ok, multi.times == 1);
                         s.goes_on();
                     });
        EXPECT_TRUE(within);
    }
}

class RefusedMonitor : public RefusedLoop {};

// A MONITOR stream gives each line of the server, or a failure in its place, and one failure when it ends. The command
// before it keeps its reply, and RESET gives the connection back.
TEST_F(RefusedMonitor, GivesEachLineAndEndsOnce) {
    static const std::string line  = "+1339518083.107412 [0 127.0.0.1:60866] \"set\" \"key\" \"" + std::string(100, 'v') + "\"\r\n";
    static const std::string three = line + line + line;
    for (bool const held : {false, true})
        each_refused(held ? "held" : "ready", [&](int nth) {
            Scene s;
            Told  before, reset;
            int   threw = 0, lines = 0, ends = 0;
            if (held)
                s.client.connect([](bool) {}, s.server.uri());
            else {
                ASSERT_TRUE(s.up());
            }
            s.client.get([&](auto &&reply) { tell(before, reply, [](auto const &v) { return v == "before"; }); }, "before");
            refuse(nth);
            try {
                s.client.monitor([&](qb::redis::Reply<std::string> &&reply) {
                    if (!reply.raw())
                        ++ends;
                    else
                        ++lines;
                    EXPECT_TRUE(reply.ok() || !reply.error().empty());
                });
            } catch (std::bad_alloc const &) {
                ++threw;
            }
            (void) s.until([&] { return threw || s.server.seen.size() == 2 || s.client.state() == State::down; });
            if (s.server.seen.size() == 2 && !threw)
                s.server.send(*s.server.links.back(), three);
            (void) s.until([&] { return threw || lines == 4 || ends != 0; });
            counting = false;
            (void) s.until([&] { return before.times != 0; });
            s.settle();
            if (s.client.state() == State::ready) {
                s.client.reset([&](auto &&reply) { tell(reset, reply, [](auto const &) { return true; }); });
                EXPECT_TRUE(s.until([&] { return reset.times != 0; }));
                EXPECT_TRUE(threw || lines == 4) << lines << " of OK and three lines";
            }
            s.settle();
            EXPECT_TRUE(!threw || s.server.seen.size() <= 2) << "MONITOR left all the same"; // the command before, and RESET
            EXPECT_EQ(before.times, 1);
            EXPECT_EQ(before.ok, before.right);
            EXPECT_EQ(ends + threw, 1) << ends << " ends told, " << threw << " thrown";
            EXPECT_TRUE(!threw || lines == 0);
            if (!refused) {
                EXPECT_TRUE(reset.ok) << reset.error;
            }
            s.goes_on();
        });
}

class RefusedWait : public RefusedLoop {};

// A handler that ends its link, connects again and waits: `await()` serves the next link itself, and a read it has no memory
// for ends that link, as the loop's does. What was asked for is told, and the next wait returns (Huly QB-1284).
TEST_F(RefusedWait, UnderAHandlerOfTheLinkBefore) {
    static const std::string large(300000, 'v'); // its reply takes several reads: the buffer grows
    each_refused("await()", [&](int nth) {
        Echo              server;
        std::atomic<bool> over = false;
        std::thread       serving{[&] {
            while (!over) {
                server.turn();
                std::this_thread::sleep_for(50us);
            }
        }};
        {
            Client client;
            Told   first, next;
            bool   up = false, waited = false;
            client.connect([&](bool ok) { up = ok; }, server.uri());
            EXPECT_TRUE(run_until([&] { return up; }));
            client.get(
                [&](auto &&reply) {
                    tell(first, reply, [](auto const &v) { return v == "first"; });
                    refuse(nth);
                    try {
                        client.disconnect();
                        client.connect([](bool) {}, server.uri());
                        try {
                            client.get([&](auto &&r) { tell(next, r, [](auto const &v) { return v == large; }); }, large);
                        } catch (std::bad_alloc const &) {
                            ++next.threw;
                        }
                        client.await();
                    } catch (std::bad_alloc const &) {
                    }
                    counting = false;
                    client.await(); // whatever the first wait was refused
                    waited = true;
                },
                "first");
            EXPECT_TRUE(run_until([&] { return waited; }));
            EXPECT_TRUE(first.right);
            EXPECT_LE(next.times + next.threw, 1);
            EXPECT_EQ(next.ok, next.right);
            EXPECT_EQ(client.pending_reply_count(), 0u);
            if (!refused) {
                EXPECT_TRUE(next.right) << next.error;
            }
            client.disconnect();
        }
        over = true;
        serving.join();
    });
}

/// A callback whose end destroys the client.
struct EndsTheClient {
    std::unique_ptr<Client> *client;
    int                     *told;

    EndsTheClient(std::unique_ptr<Client> &c, int &n)
        : client(&c)
        , told(&n) {}
    EndsTheClient(EndsTheClient &&other) noexcept
        : client(std::exchange(other.client, nullptr))
        , told(other.told) {}
    ~EndsTheClient() {
        if (client)
            client->reset();
    }
    void
    operator()(qb::redis::Reply<std::optional<std::string>> &&) {
        ++*told;
    }
};

class RefusedEnd : public RefusedLoop {};

// A callback that a refused command gives up ends once nothing of the client is read after it (Huly QB-1284).
TEST_F(RefusedEnd, OfACallbackMayDestroyTheClient) {
#ifdef __GLIBC__
    (void) mallopt(M_PERTURB, 0xa5); // what is freed is written over: a client read after its end shows, as under a sanitizer
#endif
    for (bool const connected : {true, false})
        each_refused(connected ? "ready" : "connecting", [&](int nth) {
            Echo server;
            auto client = std::make_unique<Client>();
            int  told = 0, threw = 0;
            bool up = false;
            client->set_command_timeout(30s);
            client->set_latency_stats(true);
            client->connect([&](bool ok) { up = ok; }, server.uri());
            const auto until = [&](auto const &pred) {
                return run_until([&] {
                    server.turn();
                    return pred();
                });
            };
            if (connected) {
                ASSERT_TRUE(until([&] { return up; }));
                int answered = 0;
                for (int i = 0; i < commands_of_a_block(); ++i)
                    client->get([&](auto &&) { ++answered; }, "filler");
                ASSERT_TRUE(until([&] { return answered >= commands_of_a_block(); }));
            }
            refuse(nth);
            try {
                client->get(EndsTheClient{client, told}, "key");
            } catch (std::bad_alloc const &) {
                ++threw;
            }
            EXPECT_TRUE(until([&] { return !client; }));
            counting = false;
            EXPECT_LE(told + threw, 1);
            if (!refused) {
                EXPECT_EQ(told, 1);
            }
        });
#ifdef __GLIBC__
    (void) mallopt(M_PERTURB, 0);
#endif
}

class RefusedDeadline : public RefusedLoop {
protected:
    static qb::io::async::task<bool>
    slow_handshake(bool &begun) {
        begun = true;
        co_await qb::io::async::sleep(3s);
        co_return true;
    }
    static qb::io::async::task<void>
    asleep() {
        co_await qb::io::async::sleep(3s);
    }
};

// A command the server never answers is told so at its deadline, or before: a watcher there was no memory for is not taken
// for one that runs (Huly QB-1284).
TEST_F(RefusedDeadline, NoCommandStaysWithoutOne) {
    for (bool const held : {false, true})
        each_refused(held ? "held" : "in flight", [&](int nth) {
            Scene      s;
            Told       told[3];
            const auto ask = [&](int i) {
                s.client.get([&told, i](auto &&reply) { tell(told[i], reply, [](auto const &) { return true; }); }, "key" + std::to_string(i));
            };
            if (held) { // a handshake that takes its time, with nothing in flight: what is held has the only deadline
                bool begun = false;
                s.client.set_handshake([&](Client::handshake_client &) { return slow_handshake(begun); });
                s.client.connect([](bool) {}, s.server.uri(), 5000ms);
                ASSERT_TRUE(s.until([&] { return begun; }));
            } else {
                ASSERT_TRUE(s.up());
                s.server.silent = true;
            }
            s.client.set_command_timeout(20ms);
            refuse(nth);
            for (int i : {0, 1})
                try {
                    ask(i);
                } catch (std::bad_alloc const &) {
                    ++told[i].threw;
                }
            if (!held && !told[0].threw) {
                (void) s.until([&] { return s.server.seen.size() == 2u - static_cast<unsigned>(told[1].threw); }, 1000ms);
                const Aside aside;
                s.server.send(*s.server.links.back(), bulk("one answered")); // the deadline goes on for the other
            }
            const auto both = [&] {
                return told[0].times + told[0].threw != 0 && told[1].times + told[1].threw != 0;
            };
            EXPECT_TRUE(s.until(both, 1000ms));
            counting = false;
            if (s.client.state() == State::ready || held) {
                ask(2);
                EXPECT_TRUE(s.until([&] { return told[2].times != 0; }, 1000ms)) << "nothing refused, and no deadline";
                EXPECT_FALSE(told[2].ok);
            }
            for (int i : {0, 1})
                EXPECT_EQ(told[i].times + told[i].threw, 1);
            s.client.set_command_timeout(0ms);
            s.client.set_handshake({});
            s.server.silent = false;
            s.client.disconnect();
            s.goes_on();
        });
}

// What is held is told at its deadline, or before: all of it, when there was no memory to wait for one. The scheduler asks for
// memory when the coroutines that wait are twice as many as before: others wait, one more each time, until it is this one.
TEST_F(RefusedDeadline, NothingHeldStaysWithoutOne) {
    for (bool const late : {false, true}) {
        int own = 0;
        for (int others = 0; others < 64 && !own && !HasFailure(); ++others)
            each_refused(
                std::string{late ? "held, then given a deadline, " : "held, "} + std::to_string(others) + " others wait", [&](int nth) {
                    Scene s;
                    Told  told[2];
                    bool  begun = false;
                    for (int i = 0; i < others; ++i)
                        qb::io::async::coro_scheduler().spawn(asleep());
                    s.client.set_handshake([&](Client::handshake_client &) { return slow_handshake(begun); });
                    s.client.connect([](bool) {}, s.server.uri(), 5000ms);
                    ASSERT_TRUE(s.until([&] { return begun; }));
                    if (!late) {
                        s.client.set_command_timeout(2ms);
                        refuse(nth);
                    }
                    for (auto &one : told)
                        try {
                            s.client.get([&one](auto &&reply) { tell(one, reply, [](auto const &) { return true; }); }, "key");
                        } catch (std::bad_alloc const &) {
                            ++one.threw;
                        }
                    if (late) {
                        refuse(nth);
                        s.client.set_command_timeout(2ms);
                    }
                    const bool at_once = told[0].times || told[1].times; // no memory for the watcher itself, not for its wait
                    EXPECT_TRUE(s.until([&] { return told[0].times + told[0].threw != 0 && told[1].times + told[1].threw != 0; }, 1000ms));
                    counting = false;
                    for (auto const &one : told) {
                        EXPECT_EQ(one.times + one.threw, 1);
                        EXPECT_FALSE(one.ok);
                        own += !at_once && one.error == "no memory for the deadline of the commands held";
                    }
                    s.client.set_command_timeout(0ms);
                    s.client.set_handshake({});
                    s.client.disconnect();
                    s.goes_on();
                });
        EXPECT_EQ(own, 2) << "the premise: the wait for this deadline is refused its memory";
    }
}

// A handshake the server never answers ends at its deadline, or before: one there was no memory to wait for has none.
TEST_F(RefusedDeadline, NoHandshakeStaysWithoutOne) {
    each_refused("a handshake never answered", [&](int nth) {
        Scene s;
        Told  told;
        s.client.with_auth("password");
        s.server.silent = true;
        refuse(nth);
        try {
            s.client.connect([&](bool ok) { ++told.times, told.ok = ok; }, s.server.uri(), 20ms);
        } catch (std::bad_alloc const &) {
            ++told.threw;
        }
        EXPECT_TRUE(s.until([&] { return told.times + told.threw != 0; }, 1000ms));
        counting = false;
        EXPECT_EQ(told.times + told.threw, 1);
        EXPECT_FALSE(told.ok);
        s.server.silent = false;
        s.goes_on();
    });
}

class RefusedLoss : public RefusedLoop {};

// A link lost with commands in flight tells each of them, and `on_disconnected`, once; a reconnection armed ends ready or
// down, never between the two (Huly QB-1284).
TEST_F(RefusedLoss, TellsEveryCommandInFlightOnce) {
    for (bool const armed : {false, true})
        for (bool const watched : {false, true}) {
            each_refused(std::string{armed ? "armed" : "not armed"} + (watched ? ", watched" : ""), [&](int nth) {
                Scene s{watched};
                Told  told[4];
                if (armed)
                    s.client.enable_auto_reconnect(quick());
                ASSERT_TRUE(s.up());
                s.server.silent = true;
                const auto any  = [](auto const &) {
                    return true;
                };
                s.client.get([&](auto &&reply) { tell(told[0], reply, any); }, "key");
                s.client.blpop([&](auto &&reply) { tell(told[1], reply, any); }, std::vector<std::string>{"key"}, 0LL);
                qb::io::async::coro_scheduler().spawn(awaited_flow(s.client, told[2], [](Client &c) { return c.get("key"); }, any));
                ASSERT_TRUE(s.until([&] { return s.server.seen.size() == 3; }));
                s.client.multi([&](auto &&reply) { tell(told[3], reply, any); });
                ASSERT_TRUE(s.until([&] { return s.server.seen.size() == 4; }));
                s.server.silent = false;
                s.server.drop();
                refuse(nth);
                (void) s.until([&] {
                    return told[0].times && told[1].times && told[2].times && told[3].times && s.losses != 0
                           && (s.client.state() == State::ready || s.client.state() == State::down);
                });
                counting = false;
                s.settle();
                for (auto const &one : told) {
                    EXPECT_EQ(one.times, 1);
                    EXPECT_FALSE(one.ok);
                    EXPECT_FALSE(one.error.empty());
                }
                EXPECT_EQ(s.losses, 1);
                EXPECT_EQ(s.downs, s.client.state() == State::down ? 1 : 0);
                EXPECT_TRUE(s.client.state() == State::ready || s.client.state() == State::down);
                if (!refused) {
                    EXPECT_EQ(s.client.state(), armed ? State::ready : State::down);
                }
                s.goes_on();
            });
        }
}

// Arming a reconnection asks for no memory, and disarming one neither: with every request refused nothing is, and the
// policy armed last is the one a loss runs (Huly QB-1284). It asked for a place to keep the policy, and threw without one.
TEST_F(RefusedLoss, ArmingAReconnectionAsksForNoMemory) {
    Scene s;
    ASSERT_TRUE(s.up());
    auto recovers = quick();
    auto gives_up = RetryPolicy{}.with_max_attempts(0); // a run of no attempt: down at once
    count_from_here(0);                                 // the next request is refused
    EXPECT_NO_THROW(s.client.enable_auto_reconnect(std::move(recovers)));
    EXPECT_NO_THROW(s.client.disable_auto_reconnect());
    EXPECT_NO_THROW(s.client.enable_auto_reconnect(std::move(gives_up)));
    counting = false;
    EXPECT_FALSE(refused) << "a request for memory was made";

    s.server.drop();
    EXPECT_TRUE(s.until([&] { return s.client.state() == State::down; }));
    EXPECT_EQ(s.client.down_reason(), qb::io::down_reason::retries_exhausted) << "the policy armed last is not the one the loss ran";
    EXPECT_EQ(s.losses, 1);
}

/// One way to connect.
struct Way {
    char const                          *name;
    std::function<void(Scene &, Told &)> connect;
};

qb::io::async::task<void>
connect_flow(Scene &s, Told &told, bool with_retry) {
    try {
        const bool ok = with_retry ? co_await s.client.connect_with_retry(s.server.uri(), quick()) : co_await s.client.connect(s.server.uri());
        ++told.times;
        told.ok = ok;
    } catch (std::bad_alloc const &) {
        ++told.threw;
    }
}

std::vector<Way>
ways() {
    return {
        Way{"Called", [](Scene &s, Told &told) { s.client.connect([&told](bool ok) { ++told.times, told.ok = ok; }, s.server.uri()); }},
        Way{"Awaited", [](Scene &s, Told &told) { qb::io::async::coro_scheduler().spawn(connect_flow(s, told, false)); }},
        Way{"WithRetry", [](Scene &s, Told &told) { qb::io::async::coro_scheduler().spawn(connect_flow(s, told, true)); }},
        Way{"Adopted", [](Scene &s, Told &) { // told by the hooks, on_down or on_connected: the test counts them
                qb::io::tcp::socket socket;
                {
                    const Aside aside;
                    ASSERT_EQ(socket.connect(s.server.uri()), 0);
                    socket.set_nonblocking(true);
                }
                ASSERT_TRUE(s.client.setup_connection(s.server.uri(), std::move(socket)));
            }}
    };
}

class RefusedConnect
    : public RefusedLoop
    , public ::testing::WithParamInterface<Way> {};

// A connect is told once: by what the call throws, or by how the attempt ended. What was asked for meanwhile is told once
// too, and the client connects when nothing is refused (Huly QB-1284).
TEST_P(RefusedConnect, IsToldOnceAndSoIsWhatWaitsForIt) {
    Way const &way = GetParam();
    for (int const password : {0, 1, 2}) // none, the right one, a wrong one
        for (bool const hook : {false, true}) {
            const std::string what = password == 0 ? "no password" : password == 1 ? "a password" : "a wrong password";
            each_refused(what + (hook ? ", a handshake hook" : ""), [&](int nth) {
                Scene s;
                Told  told, held[2];
                int   ready = 0;
                s.client.on_connected([&] { ++ready; });
                if (password)
                    s.client.with_auth("password");
                s.server.wrong_pass = password == 2;
                if (hook)
                    s.client.set_handshake([](Client::handshake_client &handshake) -> qb::io::async::task<bool> {
                        auto reply = co_await handshake.set("hook", "ran");
                        co_return reply.ok();
                    });
                refuse(nth);
                try {
                    way.connect(s, told);
                } catch (std::bad_alloc const &) {
                    ++told.threw;
                }
                if (!told.threw) { // held until the client is ready
                    (void) run_until([&] { return s.client.state() != State::idle || told.threw || told.times; }, 1000ms);
                    const Aside aside;
                    s.client.get([&](auto &&reply) { tell(held[0], reply, [](auto const &v) { return v == "one"; }); }, "one");
                    s.client.get([&](auto &&reply) { tell(held[1], reply, [](auto const &v) { return v == "two"; }); }, "two");
                    (void) s.until([&] { return s.client.state() == State::ready || s.client.state() == State::down; }, 0ms);
                } else
                    held[0].times = held[1].times = 1;
                (void) s.until(
                    [&] { return held[0].times && held[1].times && (told.threw || told.times || std::string{way.name} == "Adopted"); });
                counting = false;
                s.settle();
                EXPECT_EQ(s.server.open_links(), s.client.state() == State::ready ? 1u : 0u);
                EXPECT_LE(s.losses, ready) << "a link that was never ready is not one lost";
                if (std::string{way.name} == "Adopted") { // a link that was ready, then lost, is down after it was ready
                    EXPECT_EQ(told.threw + ready + s.downs - s.losses, 1) << ready << " ready, " << s.downs << " down";
                } else {
                    EXPECT_EQ(told.times + told.threw, 1) << told.times << " told, " << told.threw << " thrown";
                    EXPECT_EQ(told.ok, ready == 1);
                }
                for (auto const &one : held) {
                    EXPECT_EQ(one.times, 1);
                    EXPECT_EQ(one.ok, one.right);
                }
                if (!refused) {
                    EXPECT_EQ(ready, password == 2 ? 0 : 1);
                    EXPECT_EQ(held[0].ok && held[1].ok, password != 2) << held[0].error << held[1].error;
                }
                s.server.wrong_pass = false;
                s.goes_on();
            });
        }
}
INSTANTIATE_TEST_SUITE_P(Of, RefusedConnect, ::testing::ValuesIn(ways()), [](auto const &info) { return std::string{info.param.name}; });

class RefusedHeld : public RefusedLoop {};

// Commands held until the client is ready leave whole and in their order, each with its place among the replies. The memory of
// one refused, the client was not ready: nothing says it was, each command is told, and none reaches the server twice.
TEST_F(RefusedHeld, LeavesOnce) {
    const int n = commands_of_a_block() + 2;
    for (bool const with_retry : {false, true})
        each_refused(with_retry ? "with a retry" : "one attempt", [&](int nth) {
            Scene             s;
            std::vector<Told> held(static_cast<std::size_t>(n));
            Told              told;
            int               ready = 0;
            s.client.on_connected([&] { ++ready; });
            if (with_retry)
                qb::io::async::coro_scheduler().spawn(connect_flow(s, told, true));
            else
                s.client.connect([&](bool ok) { ++told.times, told.ok = ok; }, s.server.uri());
            (void) run_until([&] { return s.client.state() != State::idle; });
            for (std::size_t i = 0; i < held.size(); ++i)
                s.client.get(
                    [&held, i](auto &&reply) { tell(held[i], reply, [i](auto const &v) { return v == "held " + std::to_string(i); }); },
                    "held " + std::to_string(i));
            refuse(nth);
            (void) s.until([&] { return told.times != 0 && held.back().times != 0; });
            counting = false;
            s.settle();
            EXPECT_EQ(told.times, 1);
            EXPECT_EQ(told.ok, ready == 1);
            EXPECT_LE(s.losses, ready) << "a link that was never ready is not one lost";
            for (std::size_t i = 0; i < held.size(); ++i) {
                EXPECT_EQ(held[i].times, 1) << i;
                EXPECT_EQ(held[i].ok, held[i].right) << i;
                EXPECT_LE(std::count(s.server.seen.begin(), s.server.seen.end(), Command{"GET", "held " + std::to_string(i)}), 1) << i;
            }
            if (!refused) {
                EXPECT_TRUE(told.ok && held.back().ok) << held.back().error;
            }
            s.goes_on();
        });
}

/// A consumer, its server, and what it was given: by its message callback, or received by a coroutine.
template <typename Consumer>
struct Feed {
    static constexpr bool awaited = std::is_same_v<Consumer, CoConsumer>;

    Echo                          server;
    Consumer                      consumer;
    std::vector<std::string>      got;
    std::vector<qb::io::gap_info> gaps;
    int                           downs = 0, losses = 0;
    bool                          stream_ended = false;

    Feed() {
        consumer.on_down([this](qb::io::down_reason) { ++downs; });
        consumer.on_disconnected([this](qb::io::down_reason) { ++losses; });
        if constexpr (!awaited)
            consumer.on_message([this](qb::redis::message &&message) { take(message); });
    }

    void
    take(qb::redis::message const &message) {
        const Aside aside;
        if (message.is_gap())
            gaps.push_back(message.gap);
        else
            got.push_back(message.payload);
    }

    static qb::io::async::task<void>
    drain(Feed *feed) {
        while (auto message = co_await feed->consumer.receive())
            feed->take(*message);
        feed->stream_ended = true;
    }

    template <typename Pred>
    bool
    until(Pred &&pred, std::chrono::milliseconds timeout = 4000ms) {
        return run_until(
            [&] {
                server.turn();
                return pred();
            },
            timeout);
    }
    void
    settle() {
        int turns = 0;
        (void) until([&] {
            Loopback::cross();
            return ++turns > 8;
        });
    }

    [[nodiscard]] bool
    up() {
        const Aside aside;
        bool        ok = false, told = false;
        consumer.connect([&](bool ready) { told = true, ok = ready; }, server.uri(), 2000ms);
        return until([&] { return told; }) && ok;
    }

    void
    subscribe(Told &told, std::vector<std::string> const &channels) {
        consumer.subscribe([&](auto &&reply) { tell(told, reply, [](auto const &) { return true; }); }, channels);
    }

    [[nodiscard]] std::uint64_t
    lost() const {
        std::uint64_t n = 0;
        for (auto const &gap : gaps)
            n += gap.lost;
        return n;
    }

    /// The consumer goes on: connected again if it must be, it is subscribed to "after" and hears it.
    void
    goes_on() {
        settle();
        if (consumer.state() != State::ready) {
            EXPECT_TRUE(up()) << "it connects when nothing is refused";
            if constexpr (awaited)
                if (stream_ended) {
                    stream_ended = false;
                    qb::io::async::coro_scheduler().spawn(drain(this));
                }
        }
        Told after;
        subscribe(after, {"after"});
        EXPECT_TRUE(until([&] { return after.times != 0; }));
        EXPECT_TRUE(after.ok) << after.error;
        server.publish("after", "heard");
        EXPECT_TRUE(until([&] { return !got.empty() && got.back() == "heard"; }));
        EXPECT_EQ(consumer.pending_reply_count(), 0u);
        if (!::testing::Test::HasFailure())
            consumer.await();
        consumer.disconnect();
        settle();
    }
};

template <typename Consumer>
class RefusedConsumer : public RefusedLoop {};
using Consumers = ::testing::Types<CbConsumer, CoConsumer>;
TYPED_TEST_SUITE(RefusedConsumer, Consumers);

// A subscription is told once, on a consumer that is ready or connecting, and those around it keep their confirmations.
TYPED_TEST(RefusedConsumer, IsToldOnceOfEachSubscription) {
    for (bool const held : {false, true})
        for (bool const leaves : {false, true}) {
            each_refused(std::string{held ? "held" : "ready"} + (leaves ? ", unsubscribed" : ", subscribed"), [&](int nth) {
                Feed<TypeParam> f;
                Told            before, told, behind;
                if (!held) {
                    ASSERT_TRUE(f.up());
                } else
                    f.consumer.connect([](bool) {}, f.server.uri());
                f.subscribe(before, {"x", "y"});
                refuse(nth);
                try {
                    if (leaves)
                        f.consumer.unsubscribe([&](auto &&reply) { tell(told, reply, [](auto const &) { return true; }); },
                                               std::vector<std::string>{"x", "a name longer than a small string holds"});
                    else
                        f.subscribe(told, {"a", "a name longer than a small string holds", "b"});
                } catch (std::bad_alloc const &) {
                    ++told.threw;
                }
                (void) f.until([&] { return told.times + told.threw != 0 && before.times != 0; });
                counting = false;
                f.subscribe(behind, {"z"});
                (void) f.until([&] { return behind.times != 0; });
                f.settle();
                EXPECT_EQ(told.times + told.threw, 1) << told.times << " told, " << told.threw << " thrown";
                EXPECT_EQ(before.times, 1);
                EXPECT_EQ(behind.times, 1);
                EXPECT_TRUE(told.threw || told.ok || !told.error.empty());
                if (behind.ok) { // the server knows what the consumer was told
                    auto const &channels = f.server.links.back()->channels;
                    EXPECT_TRUE(channels.contains("z"));
                    EXPECT_EQ(channels.contains("b"), !leaves && !told.threw);
                }
                if (!refused) {
                    EXPECT_TRUE(before.ok && told.ok && behind.ok) << before.error << told.error << behind.error;
                }
                if (f.consumer.state() == State::ready) { // it waits for as many confirmations as the server has names
                    Told none;
                    f.consumer.unsubscribe([&](auto &&reply) { tell(none, reply, [](auto const &) { return true; }); });
                    EXPECT_TRUE(f.until([&] { return none.times != 0; }));
                    EXPECT_TRUE(none.ok) << none.error;
                    EXPECT_TRUE(f.server.links.back()->channels.empty());
                }
                if constexpr (Feed<TypeParam>::awaited)
                    qb::io::async::coro_scheduler().spawn(Feed<TypeParam>::drain(&f));
                f.goes_on();
            });
        }
}

// A connect is told once, and what a coroutine had not received of the connection before is received, or told lost.
TYPED_TEST(RefusedConsumer, AConnectIsToldAndTheUnreadStay) {
    each_refused("connect", [&](int nth) {
        Feed<TypeParam> f;
        Told            told, connected;
        ASSERT_TRUE(f.up());
        f.subscribe(told, {"news"});
        ASSERT_TRUE(f.until([&] { return told.times != 0; }));
        for (int i = 0; i < 3; ++i)
            f.server.publish("news", std::string(100, 'm') + std::to_string(i));
        ASSERT_TRUE(f.until([&] { return f.consumer.stats().messages_received == 3; }));
        f.consumer.disconnect();
        f.settle();
        refuse(nth);
        try {
            f.consumer.connect([&](bool ok) { ++connected.times, connected.ok = ok; }, f.server.uri());
        } catch (std::bad_alloc const &) {
            ++connected.threw;
        }
        (void) f.until([&] { return connected.times + connected.threw != 0; });
        counting = false;
        f.settle();
        EXPECT_EQ(connected.times + connected.threw, 1);
        EXPECT_EQ(connected.ok, f.consumer.state() == State::ready);
        if constexpr (Feed<TypeParam>::awaited)
            qb::io::async::coro_scheduler().spawn(Feed<TypeParam>::drain(&f));
        if (!refused) {
            EXPECT_TRUE(connected.ok);
        }
        f.goes_on();
        EXPECT_EQ(f.got.size() + f.lost(), 4u) << f.got.size() << " given, " << f.lost() << " told lost"; // the three, and "heard"
    });
}

// Each message published is given, or counted among the lost ones the stream tells; the one behind is not lost with it.
TYPED_TEST(RefusedConsumer, EveryMessageIsGivenOrToldLost) {
    each_refused("messages", [&](int nth) {
        Feed<TypeParam> f;
        Told            told;
        if constexpr (Feed<TypeParam>::awaited)
            qb::io::async::coro_scheduler().spawn(Feed<TypeParam>::drain(&f));
        ASSERT_TRUE(f.up());
        f.subscribe(told, {"news"});
        ASSERT_TRUE(f.until([&] { return told.times != 0; }));
        for (int i = 0; i < 4; ++i)
            f.server.publish("news", std::string(static_cast<std::size_t>(i) * 100, 'm') + std::to_string(i));
        refuse(nth);
        (void) f.until([&] { return f.got.size() + f.lost() >= 4 || f.losses != 0; }, 200ms);
        counting = false;
        if (f.losses == 0) {
            f.server.publish("news", "last"); // brings the marker of what was lost
            EXPECT_TRUE(f.until([&] { return !f.got.empty() && f.got.back() == "last"; }));
            EXPECT_EQ(f.got.size() + f.lost(), 5u) << f.got.size() << " given, " << f.lost() << " told lost";
            EXPECT_EQ(f.consumer.stats().messages_received, 5u);
            EXPECT_EQ(f.consumer.stats().messages_dropped, f.lost());
        } else if constexpr (Feed<TypeParam>::awaited) {
            // The link was lost and the stream ended: what it had dropped with no message behind is told before its end.
            EXPECT_TRUE(f.until([&] { return f.stream_ended; }));
            EXPECT_EQ(f.got.size() + f.lost(), f.consumer.stats().messages_received) << f.got.size() << " given, " << f.lost() << " told lost";
            EXPECT_EQ(f.consumer.stats().messages_dropped, f.lost());
        }
        if (!refused) {
            EXPECT_EQ(f.got.size(), 5u);
        }
        f.goes_on();
    });
}

// A link lost: the consumer is ready again with every subscription the server had confirmed, and tells the gap; or it is down,
// says so, and its stream ends.
TYPED_TEST(RefusedConsumer, ALinkLostIsReplayedOrEnds) {
    each_refused("a link lost", [&](int nth) {
        Feed<TypeParam> f;
        Told            told;
        if constexpr (Feed<TypeParam>::awaited)
            qb::io::async::coro_scheduler().spawn(Feed<TypeParam>::drain(&f));
        f.consumer.enable_auto_reconnect(quick());
        ASSERT_TRUE(f.up());
        f.subscribe(told, {"news", "a name longer than a small string holds"});
        ASSERT_TRUE(f.until([&] { return told.times != 0; }));
        f.server.drop();
        refuse(nth);
        (void) f.until([&] { return f.losses != 0 && (f.consumer.state() == State::ready || f.consumer.state() == State::down); });
        (void) f.until([&] { return f.consumer.state() == State::down || !f.gaps.empty(); });
        counting = false;
        f.settle();
        if (f.consumer.state() == State::ready) {
            EXPECT_EQ(f.server.links.back()->channels.size(), 2u);
            f.server.publish("news", "again");
            EXPECT_TRUE(f.until([&] { return !f.got.empty(); }));
            ASSERT_FALSE(f.gaps.empty()) << "what was published meanwhile is lost: the stream says so";
            EXPECT_EQ(f.gaps.front().reason, qb::io::gap_reason::reconnect);
        } else {
            EXPECT_EQ(f.consumer.state(), State::down);
            EXPECT_EQ(f.downs, 1);
            if constexpr (Feed<TypeParam>::awaited) {
                EXPECT_TRUE(f.stream_ended);
            }
        }
        if (!refused) {
            EXPECT_EQ(f.consumer.state(), State::ready);
        }
        f.goes_on();
    });
}

} // namespace refused_allocations_test
