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
 * @file variadic-commands.cpp
 * @brief Every variadic command, callback and coroutine, from every kind of text, and written after a wait (Huly QB-1284).
 *
 * System tier: a loopback socket and no redis daemon. The test is the server: it reads each command off the wire and
 * refuses it, which ends the command.
 *
 * What is proved:
 *   - each variadic command compiles in both forms from a string literal, a `const char *`, a `std::string`, a
 *     `std::string_view` and an integer, and the coroutine form writes the words the callback form writes;
 *   - an awaitable keeps its text: awaited after the caller's own text has changed, a command writes the text it was
 *     given, for every command, for the raw `command()` of the client, of its two views and of a handshake, and for a
 *     view inside a pair, a tuple, an optional or a container.
 */

#include <gtest/gtest.h>
#include <algorithm>
#include <chrono>
#include <cstddef>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>
#include <qb/io/async.h>
#include <qb/io/async/coroutine.h>
#include <qb/io/tcp/listener.h>
#include <qb/io/tcp/socket.h>
#include <qbm/redis/redis.h>

using namespace std::chrono_literals;

namespace variadic_commands_test {

using Client = qb::redis::tcp::client;
using Words  = std::vector<std::string>;

template <typename Pred>
bool
run_until(Pred &&pred, std::chrono::milliseconds timeout = 10000ms) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (!pred() && std::chrono::steady_clock::now() < deadline)
        qb::io::async::run(EVRUN_NOWAIT);
    return pred();
}

/// A server of one connection: it keeps each command it reads and refuses it.
struct Server {
    qb::io::tcp::listener listener;
    qb::io::tcp::socket   peer;
    std::string           buffer;
    std::vector<Words>    commands;
    bool                  accepted = false;

    Server() {
        EXPECT_EQ(listener.listen_v4(0, "127.0.0.1"), qb::io::SocketStatus::Done);
        listener.set_nonblocking(true);
    }

    [[nodiscard]] qb::io::uri
    uri() const {
        return qb::io::uri{"tcp://127.0.0.1:" + std::to_string(listener.local_endpoint().port())};
    }

    /// The next whole command of `buffer`, taken out of it; empty when none is whole.
    Words
    next() {
        Words       words;
        std::size_t pos  = 0;
        const auto  line = [&]() -> std::optional<std::size_t> { // the number after the type byte
            const auto end = buffer.find("\r\n", pos);
            if (end == std::string::npos)
                return std::nullopt;
            const auto n = std::stoul(buffer.substr(pos + 1, end - pos - 1));
            pos          = end + 2;
            return n;
        };
        const auto count = line();
        for (std::size_t i = 0; count && i < *count; ++i) {
            const auto size = line();
            if (!size || buffer.size() < pos + *size + 2)
                return {};
            words.push_back(buffer.substr(pos, *size));
            pos += *size + 2;
        }
        buffer.erase(0, count ? pos : 0);
        return words;
    }

    void
    turn() {
        if (!accepted) {
            accepted = listener.accept(peer) == qb::io::SocketStatus::Done;
            if (!accepted)
                return;
            peer.set_nonblocking(true);
        }
        char bytes[4096];
        for (int n; (n = peer.read(bytes, sizeof(bytes))) > 0;)
            buffer.append(bytes, static_cast<std::size_t>(n));
        static const std::string refusal = "-ERR not here\r\n";
        for (Words words = next(); !words.empty(); words = next()) {
            commands.push_back(std::move(words));
            EXPECT_EQ(peer.write(refusal.data(), refusal.size()), static_cast<int>(refusal.size()));
        }
    }
};

/// One variadic command: the words before its text on the wire, its call -- the text, then the callback if any -- and
/// the words behind.
template <typename Call>
struct Row {
    Words before;
    Call  call;
    Words after{};
};
template <typename Call>
Row(Words, Call) -> Row<Call>;
template <typename Call>
Row(Words, Call, Words) -> Row<Call>;

/// The commands of `commands/` that take a pack, each once.
template <typename Visit>
void
every_variadic_command(Visit &&visit) {
    // clang-format off
    visit(Row{{"ACL", "SETUSER", "k"}, [](auto &c, auto &&t, auto... f) -> decltype(auto) { return c.acl_setuser(std::move(f)..., "k", std::forward<decltype(t)>(t)); }});
    visit(Row{{"CLUSTER", "ADDSLOTS"}, [](auto &c, auto &&t, auto... f) -> decltype(auto) { return c.cluster_addslots(std::move(f)..., std::forward<decltype(t)>(t)); }});
    visit(Row{{"CLUSTER", "DELSLOTS"}, [](auto &c, auto &&t, auto... f) -> decltype(auto) { return c.cluster_delslots(std::move(f)..., std::forward<decltype(t)>(t)); }});
    visit(Row{{"FUNCTION", "LOAD"}, [](auto &c, auto &&t, auto... f) -> decltype(auto) { return c.function_load(std::move(f)..., "code", std::forward<decltype(t)>(t)); }, {"code"}});
    visit(Row{{"GEOADD", "k"}, [](auto &c, auto &&t, auto... f) -> decltype(auto) { return c.geoadd(std::move(f)..., "k", std::forward<decltype(t)>(t)); }});
    visit(Row{{"GEOHASH", "k"}, [](auto &c, auto &&t, auto... f) -> decltype(auto) { return c.geohash(std::move(f)..., "k", std::forward<decltype(t)>(t)); }});
    visit(Row{{"GEOPOS", "k"}, [](auto &c, auto &&t, auto... f) -> decltype(auto) { return c.geopos(std::move(f)..., "k", std::forward<decltype(t)>(t)); }});
    visit(Row{{"HDEL", "k"}, [](auto &c, auto &&t, auto... f) -> decltype(auto) { return c.hdel(std::move(f)..., "k", std::forward<decltype(t)>(t)); }});
    visit(Row{{"HMGET", "k"}, [](auto &c, auto &&t, auto... f) -> decltype(auto) { return c.hmget(std::move(f)..., "k", std::forward<decltype(t)>(t)); }});
    visit(Row{{"HMSET", "k"}, [](auto &c, auto &&t, auto... f) -> decltype(auto) { return c.hmset(std::move(f)..., "k", std::forward<decltype(t)>(t)); }});
    visit(Row{{"PFADD", "k"}, [](auto &c, auto &&t, auto... f) -> decltype(auto) { return c.pfadd(std::move(f)..., "k", std::forward<decltype(t)>(t)); }});
    visit(Row{{"PFCOUNT"}, [](auto &c, auto &&t, auto... f) -> decltype(auto) { return c.pfcount(std::move(f)..., std::forward<decltype(t)>(t)); }});
    visit(Row{{"PFMERGE", "k"}, [](auto &c, auto &&t, auto... f) -> decltype(auto) { return c.pfmerge(std::move(f)..., "k", std::forward<decltype(t)>(t)); }});
    visit(Row{{"DEL"}, [](auto &c, auto &&t, auto... f) -> decltype(auto) { return c.del(std::move(f)..., std::forward<decltype(t)>(t)); }});
    visit(Row{{"EXISTS"}, [](auto &c, auto &&t, auto... f) -> decltype(auto) { return c.exists(std::move(f)..., std::forward<decltype(t)>(t)); }});
    visit(Row{{"TOUCH"}, [](auto &c, auto &&t, auto... f) -> decltype(auto) { return c.touch(std::move(f)..., std::forward<decltype(t)>(t)); }});
    visit(Row{{"UNLINK"}, [](auto &c, auto &&t, auto... f) -> decltype(auto) { return c.unlink(std::move(f)..., std::forward<decltype(t)>(t)); }});
    visit(Row{{"LPUSH", "k"}, [](auto &c, auto &&t, auto... f) -> decltype(auto) { return c.lpush(std::move(f)..., "k", std::forward<decltype(t)>(t)); }});
    visit(Row{{"LPUSHX", "k"}, [](auto &c, auto &&t, auto... f) -> decltype(auto) { return c.lpushx(std::move(f)..., "k", std::forward<decltype(t)>(t)); }});
    visit(Row{{"RPUSH", "k"}, [](auto &c, auto &&t, auto... f) -> decltype(auto) { return c.rpush(std::move(f)..., "k", std::forward<decltype(t)>(t)); }});
    visit(Row{{"RPUSHX", "k"}, [](auto &c, auto &&t, auto... f) -> decltype(auto) { return c.rpushx(std::move(f)..., "k", std::forward<decltype(t)>(t)); }});
    visit(Row{{"MODULE", "LOAD", "k"}, [](auto &c, auto &&t, auto... f) -> decltype(auto) { return c.module_load(std::move(f)..., "k", std::forward<decltype(t)>(t)); }});
    visit(Row{{"SCRIPT", "EXISTS"}, [](auto &c, auto &&t, auto... f) -> decltype(auto) { return c.script_exists(std::move(f)..., std::forward<decltype(t)>(t)); }});
    visit(Row{{"SADD", "k"}, [](auto &c, auto &&t, auto... f) -> decltype(auto) { return c.sadd(std::move(f)..., "k", std::forward<decltype(t)>(t)); }});
    visit(Row{{"SMISMEMBER", "k"}, [](auto &c, auto &&t, auto... f) -> decltype(auto) { return c.smismember(std::move(f)..., "k", std::forward<decltype(t)>(t)); }});
    visit(Row{{"SREM", "k"}, [](auto &c, auto &&t, auto... f) -> decltype(auto) { return c.srem(std::move(f)..., "k", std::forward<decltype(t)>(t)); }});
    visit(Row{{"XACK", "k", "g"}, [](auto &c, auto &&t, auto... f) -> decltype(auto) { return c.xack(std::move(f)..., "k", "g", std::forward<decltype(t)>(t)); }});
    visit(Row{{"XDEL", "k"}, [](auto &c, auto &&t, auto... f) -> decltype(auto) { return c.xdel(std::move(f)..., "k", std::forward<decltype(t)>(t)); }});
    // clang-format on
}

Words
frame(Words before, std::string text, Words const &after) {
    before.push_back(std::move(text));
    before.insert(before.end(), after.begin(), after.end());
    return before;
}

class VariadicCommands : public ::testing::Test {
protected:
    void
    SetUp() override {
        qb::io::async::init();
        bool up = false;
        client.connect([&](bool ok) { up = ok; }, server.uri());
        ASSERT_TRUE(run_until([&] {
            server.turn();
            return up && server.accepted;
        }));
    }

    void
    TearDown() override {
        client.disconnect();
        qb::io::async::run_for(5ms);
        qb::io::async::listener::current.reset_coro_scheduler();
        qb::io::async::listener::current.clear();
    }

    /// Run until every command written in either form has ended; the server's record is then what was written, in order.
    std::vector<Words>
    written() {
        EXPECT_TRUE(run_until([&] {
            server.turn();
            return ended == submitted;
        })) << ended
            << " of " << submitted;
        return std::exchange(server.commands, {});
    }

    /// The callback of the callback form.
    [[nodiscard]] auto
    done() {
        ++submitted;
        return [this](auto &&reply) {
            EXPECT_EQ(reply.error(), "ERR not here");
            ++ended;
        };
    }

    /// The coroutine form: `make` gives the awaitable, `between` runs before it is awaited.
    template <typename Make, typename Between>
    void
    await(Make make, Between between) {
        ++submitted;
        qb::io::async::coro_scheduler().spawn([this, make, between]() -> qb::io::async::task<void> {
            auto command = make();
            between();
            const auto reply = co_await command;
            EXPECT_EQ(reply.error(), "ERR not here");
            ++ended;
        });
    }

    Server      server;
    Client      client;
    std::size_t submitted = 0;
    std::size_t ended     = 0;
};

/// The caller's text, which goes on to say something else at the same address.
struct Text {
    std::string characters = "the text that was given";
    void
    change() {
        std::fill(characters.begin(), characters.end(), '#');
    }
    void
    restore() {
        characters.assign("the text that was given"); // in place: a view of it is still one
    }
};
const std::string given = "the text that was given";

} // namespace variadic_commands_test

using namespace variadic_commands_test;

TEST_F(VariadicCommands, BothFormsWriteTheSameWordsFromEveryKindOfText) {
    std::size_t count = 0;
    every_variadic_command([&](auto row) {
        SCOPED_TRACE(::testing::PrintToString(row.before));
        const std::string string{"1-0"};
        const auto        both = [&](std::string const &word, auto &&text) {
            row.call(client, std::forward<decltype(text)>(text), done());
            await([&] { return row.call(client, std::forward<decltype(text)>(text)); }, [] {});
            const Words expected = frame(row.before, word, row.after);
            EXPECT_EQ(written(), (std::vector<Words>{expected, expected}));
        };
        both("1-0", "1-0");
        both("1-0", string.c_str());
        both("1-0", string);
        both("1-0", std::string{"1-0"});
        both("1-0", std::string_view{string});
        both("7", 7);
        both("7", std::uint64_t{7});
        ++count;
    });
    EXPECT_EQ(count, 28u);
}

TEST_F(VariadicCommands, ACommandAwaitedLaterWritesTheTextItWasGiven) {
    every_variadic_command([&](auto row) {
        SCOPED_TRACE(::testing::PrintToString(row.before));
        const Words expected = frame(row.before, given, row.after);
        for (const bool view : {true, false}) {
            Text text;
            if (view)
                await([&] { return row.call(client, std::string_view{text.characters}); }, [&] { text.change(); });
            else
                await([&] { return row.call(client, text.characters.c_str()); }, [&] { text.change(); });
            EXPECT_EQ(written(), (std::vector<Words>{expected})) << (view ? "from a string_view" : "from a C string");
        }
    });
}

TEST_F(VariadicCommands, TextInsideAnotherArgumentIsKeptToo) {
    Text                   text;
    const std::string_view view{text.characters};
    const auto             change = [&] {
        text.change();
    };
    const auto expect = [&](Words const &words) {
        EXPECT_EQ(written(), (std::vector<Words>{words}));
        text.restore();
    };
    await([&] { return client.hmset("k", std::pair{"f", view}); }, change);
    expect({"HMSET", "k", "f", given});
    await([&] { return client.hmset("k", std::tuple{view, 1, std::string{"s"}}); }, change);
    expect({"HMSET", "k", given, "1", "s"});
    await([&] { return client.del(std::optional{view}, std::optional<std::string_view>{}); }, change);
    expect({"DEL", given});
    await([&] { return client.del(std::vector{view, std::string_view{"b"}}); }, change);
    expect({"DEL", given, "b"});
    await([&] { return client.hmset("k", std::map<std::string_view, std::string_view>{{"f", view}}); }, change);
    expect({"HMSET", "k", "f", given});
    await([&] { return client.del(std::vector{std::vector{view}}); }, change);
    expect({"DEL", given});
}

TEST_F(VariadicCommands, TheRawCommandKeepsItsText) {
    Text       text;
    const auto change = [&] {
        text.change();
    };
    const auto expect = [&] {
        EXPECT_EQ(written(), (std::vector<Words>{{"ECHO", given, "7", "tail"}}));
        text.restore();
    };
    const auto raw = [&](auto &target) {
        return [&] {
            return target.template command<std::string>("ECHO", std::string_view{text.characters}, 7, "tail");
        };
    };
    await(raw(client), change);
    expect();
    auto retrying = client.retrying();
    await(raw(retrying), change);
    expect();
    qb::redis::node_pool<Client> nodes;
    auto                         following = client.following_redirects(nodes);
    await(raw(following), change);
    expect();
}

TEST_F(VariadicCommands, AHandshakesRawCommandKeepsItsText) {
    Text   text;
    Server second;
    Client other;
    bool   ended_ = false;
    other.set_handshake([&](auto &handshake) -> qb::io::async::task<bool> {
        auto command = handshake.template command<std::string>("ECHO", std::string_view{text.characters});
        text.change();
        (void) co_await command;
        co_return true;
    });
    other.connect([&](bool) { ended_ = true; }, second.uri());
    ASSERT_TRUE(run_until([&] {
        second.turn();
        return ended_;
    }));
    EXPECT_EQ(second.commands, (std::vector<Words>{{"ECHO", given}}));
    other.disconnect();
}

TEST_F(VariadicCommands, AReferenceIsReadWhenTheCommandIsWritten) {
    // std::ref() says so: what the command keeps is the reference, as std::make_tuple() gives it.
    std::string text = "before";
    await([&] { return client.command<std::string>("ECHO", std::ref(text)); }, [&] { text = "after"; });
    EXPECT_EQ(written(), (std::vector<Words>{{"ECHO", "after"}}));
}
