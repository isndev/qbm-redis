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
 * @brief The module's headers compile after platform headers whose macros are plain words in capitals (Huly QB-1284).
 *
 * A program includes what it needs in the order it likes. `<objc/objc.h>` defines `YES` and `NO`, `<apache2/httpd.h>`
 * `DONE`, `<protocols/talkd.h>` `FAILED`: an identifier of ours spelled so stops that program's build. The case is the
 * compilation of this file; the macros are defined before the module's headers, by the platform or here.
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

#include <qbm/redis/redis.h>

#if !defined(YES) || !defined(NO) || !defined(DONE) || !defined(FAILED)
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

} // namespace
