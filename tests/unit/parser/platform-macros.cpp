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
 * @file qbm/redis/tests/unit/parser/platform-macros.cpp
 * @brief The module's headers compile after platform headers whose macros are plain words (Huly QB-1284, QB-1404).
 *
 * A program includes what it needs in the order it likes. `<objc/objc.h>` defines `YES` and `NO`, `<apache2/httpd.h>`
 * `DONE`, `<protocols/talkd.h>` `FAILED`: an identifier of ours spelled so stops that program's build. `<sys/param.h>`
 * defines `setbit(a, i)`, the name of a command. The case is the compilation of this file; the macros are defined before
 * the module's headers, by the platform or here.
 *
 * @author qb - C++ Actor Framework
 * @copyright Copyright (c) 2011-2026 qb - isndev (cpp.actor)
 * Licensed under the Apache License, Version 2.0 (http://www.apache.org/licenses/LICENSE-2.0)
 * @ingroup Redis
 */

#include <gtest/gtest.h>
#if defined(__APPLE__)
#include <objc/runtime.h> // YES and NO, as every Objective-C++ file has them
#endif
#if __has_include(<sys/param.h>)
#include <sys/param.h> // setbit(a, i)
#endif

// The spellings are the platforms': a number, an expression, never a name of ours. `FAILED` is a number in talkd.h and takes
// an argument in winerror.h, so it is only asked whether it is defined still.
#if !defined(YES)
#define YES ((signed char) 1)
#endif
#if !defined(NO)
#define NO ((signed char) 0)
#endif
#if !defined(DONE)
#define DONE -2
#endif
#if !defined(FAILED)
#define FAILED 2
#endif
#if !defined(setbit)
#define setbit(a, i) ((a)[(i) / 8] |= 1 << ((i) % 8))
#endif

#include <qbm/redis/redis.h>

#if !defined(YES) || !defined(NO) || !defined(DONE) || !defined(FAILED) || !defined(setbit)
#error "a header of the module takes a macro away from the program that includes it"
#endif

namespace {

// Every probe and every decode the renamed statuses go through: a value, a part of one, an error.
TEST(PlatformMacros, TheHeadersCompileAfterThemAndTheParserAnswers) {
    qb::redis::parser::RespParser parser;
    ASSERT_TRUE(parser.feed(std::string_view(":7\r\n*2\r\n:1\r\n")));
    EXPECT_TRUE(parser.has_complete_value());
    const auto first = parser.parse();
    ASSERT_TRUE(first.has_value());
    EXPECT_FALSE(parser.has_complete_value());
    ASSERT_TRUE(parser.feed(std::string_view(":x\r\n")));
    EXPECT_TRUE(parser.has_complete_value());
    EXPECT_FALSE(parser.parse().has_value());

    EXPECT_NE(static_cast<int>(YES), static_cast<int>(NO));
}

// A program that has the macro calls the command with its name in parentheses: no argument list follows the name.
TEST(PlatformMacros, SetbitIsCalledUnderTheMacroOfItsName) {
    qb::redis::tcp::client client;
    auto                   refused = false;
    (client.setbit)([&refused](qb::redis::Reply<long long> &&reply) { refused = !reply.ok(); }, "key", 7, true);
    static_assert(requires { (client.setbit)("key", 7, true); });
    qb::io::async::run(EVRUN_NOWAIT); // a client that never connected refuses its commands on the next pass
    EXPECT_TRUE(refused);
}

} // namespace
