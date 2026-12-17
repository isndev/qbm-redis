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
 * @file qbm/redis/tests/unit/parser/resp-buffer.cpp
 * @brief Unit tests for the RESP buffer primitives: the owning ring buffer
 *        @ref qb::redis::parser::InputBuffer and the non-owning cursor
 *        @ref qb::redis::parser::ViewBuffer.
 *
 * Split out of the legacy `test-parser-units.cpp` (InputBuffer/ViewBuffer
 * fixtures) and joined by the overflow-safety regression that lived in
 * `test-parser.cpp` (ViewBufferBounds.HugeLengthDoesNotOverflow).
 *
 * Pure logic, no daemon, no event loop, no RESOURCE_LOCK.
 *
 * @author qb - C++ Actor Framework
 * @copyright Copyright (c) 2011-2026 qb - isndev (cpp.actor)
 * Licensed under the Apache License, Version 2.0 (http://www.apache.org/licenses/LICENSE-2.0)
 * @ingroup Redis
 */

#include <gtest/gtest.h>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include <qbm/redis/parser/buffer.h>

using namespace qb::redis::parser;

// Convert a std::string into a span<const char> for InputBuffer::append.
static std::span<const char>
as_span(const std::string &s) {
    return std::span<const char>(s.data(), s.size());
}

// ============================================================================
// InputBuffer — the owning ring buffer (previously 0% directly tested)
// ============================================================================

class InputBufferTest : public ::testing::Test {};

TEST_F(InputBufferTest, BasicAppendSizeReadConsume) {
    InputBuffer buf;
    EXPECT_TRUE(buf.empty());
    EXPECT_EQ(buf.size(), 0u);

    std::string data = "hello";
    EXPECT_TRUE(buf.append(as_span(data)));
    EXPECT_FALSE(buf.empty());
    EXPECT_EQ(buf.size(), 5u);

    auto span = buf.readable_span();
    ASSERT_EQ(span.size(), 5u);
    EXPECT_EQ(std::string(span.data(), span.size()), "hello");

    buf.consume(3);
    EXPECT_EQ(buf.size(), 2u);
    auto span2 = buf.readable_span();
    EXPECT_EQ(std::string(span2.data(), span2.size()), "lo");

    buf.consume(2);
    EXPECT_TRUE(buf.empty());
    EXPECT_EQ(buf.size(), 0u);
}

TEST_F(InputBufferTest, AppendEmptyIsNoOp) {
    InputBuffer buf;
    std::string empty;
    EXPECT_TRUE(buf.append(as_span(empty)));
    EXPECT_TRUE(buf.empty());
    EXPECT_EQ(buf.size(), 0u);
}

TEST_F(InputBufferTest, FindCrlfExtractLineAndBytes) {
    InputBuffer buf;
    std::string data = "foo\r\nbar";
    EXPECT_TRUE(buf.append(as_span(data)));

    auto crlf = buf.find_crlf();
    ASSERT_TRUE(crlf.has_value());
    EXPECT_EQ(*crlf, 3u); // CR is at offset 3

    auto line = buf.extract_line();
    ASSERT_TRUE(line.has_value());
    EXPECT_EQ(*line, "foo");
    // line + CRLF consumed, "bar" remains
    EXPECT_EQ(buf.size(), 3u);

    auto bytes = buf.extract_bytes(3);
    ASSERT_TRUE(bytes.has_value());
    EXPECT_EQ(*bytes, "bar");
    EXPECT_TRUE(buf.empty());

    // extract_bytes asking for more than available -> nullopt
    EXPECT_FALSE(buf.extract_bytes(1).has_value());
}

TEST_F(InputBufferTest, FindCrlfNoneWhenLoneCr) {
    // A bare CR with no following LF is not a CRLF; find_crlf must not match.
    InputBuffer buf;
    std::string data = "abc\rdef";
    EXPECT_TRUE(buf.append(as_span(data)));
    EXPECT_FALSE(buf.find_crlf().has_value());
    EXPECT_FALSE(buf.extract_line().has_value());
}

TEST_F(InputBufferTest, PeekBounds) {
    InputBuffer buf;
    std::string data = "AB";
    EXPECT_TRUE(buf.append(as_span(data)));

    auto p0 = buf.peek(0);
    ASSERT_TRUE(p0.has_value());
    EXPECT_EQ(*p0, 'A');

    auto p1 = buf.peek(1);
    ASSERT_TRUE(p1.has_value());
    EXPECT_EQ(*p1, 'B');

    EXPECT_FALSE(buf.peek(2).has_value());          // offset == size()
    EXPECT_FALSE(buf.peek(buf.size()).has_value()); // explicit size()
}

// An append the storage's tail cannot take moves the unread bytes to the front, in place, when they and the append
// fill at most half the storage: the bytes stay one run, readable_span() shows all of them and readable_span_second()
// none, the storage keeps its capacity.
TEST_F(InputBufferTest, AnAppendPastTheTailMovesTheUnreadBytesToTheFront) {
    InputBuffer buf(16);
    ASSERT_EQ(buf.capacity(), 16u);

    std::string first = "ABCDEFGHIJ"; // write_pos -> 10
    EXPECT_TRUE(buf.append(as_span(first)));
    buf.consume(9); // read_pos -> 9, "J" remains
    EXPECT_EQ(buf.size(), 1u);

    // 6 more bytes: the tail (6 bytes, one kept free) cannot take them; "J", them and the free byte fill 8 of 16, so
    // "J" moves to the front and "KLMNOP" follows it.
    std::string second = "KLMNOP";
    EXPECT_TRUE(buf.append(as_span(second)));
    EXPECT_EQ(buf.size(), 7u); // "JKLMNOP"
    EXPECT_EQ(buf.capacity(), 16u);

    auto s1 = buf.readable_span();
    EXPECT_TRUE(buf.readable_span_second().empty()); // one run, always
    EXPECT_EQ(std::string(s1.data(), s1.size()), "JKLMNOP");

    ASSERT_TRUE(buf.peek(0).has_value());
    EXPECT_EQ(*buf.peek(0), 'J');
    ASSERT_TRUE(buf.peek(6).has_value());
    EXPECT_EQ(*buf.peek(6), 'P');
}

// extract_line after the unread bytes moved to the front recovers the line.
TEST_F(InputBufferTest, ExtractLineAfterTheUnreadBytesMoved) {
    InputBuffer buf(8);
    std::string first = "ABCDE";
    EXPECT_TRUE(buf.append(as_span(first)));
    buf.consume(4); // "E" remains, read_pos near the end

    std::string second = "F\r\nGI";
    EXPECT_TRUE(buf.append(as_span(second)));
    EXPECT_TRUE(buf.readable_span_second().empty());

    auto line = buf.extract_line();
    ASSERT_TRUE(line.has_value());
    EXPECT_EQ(*line, "EF");
    auto rest = buf.extract_bytes(2);
    ASSERT_TRUE(rest.has_value());
    EXPECT_EQ(*rest, "GI");
}

// compact() keeps the one run: the bytes are where readable_span() said, moved to the front if they were not there.
TEST_F(InputBufferTest, CompactKeepsTheOneRun) {
    InputBuffer buf(8);
    std::string first = "ABCDE";
    EXPECT_TRUE(buf.append(as_span(first)));
    buf.consume(4);
    std::string second = "FGHI";
    EXPECT_TRUE(buf.append(as_span(second)));

    buf.compact();

    EXPECT_TRUE(buf.readable_span_second().empty());
    auto span = buf.readable_span();
    ASSERT_EQ(span.size(), 5u);
    EXPECT_EQ(std::string(span.data(), span.size()), "EFGHI");
}

TEST_F(InputBufferTest, CompactContiguousWithOffset) {
    InputBuffer buf(64);
    std::string data = "hello world";
    EXPECT_TRUE(buf.append(as_span(data)));
    buf.consume(6); // read_pos -> 6, "world" remains, contiguous but offset

    EXPECT_TRUE(buf.readable_span_second().empty());
    buf.compact();

    auto span = buf.readable_span();
    ASSERT_EQ(span.size(), 5u);
    EXPECT_EQ(std::string(span.data(), span.size()), "world");
}

TEST_F(InputBufferTest, GrowOnLargeAppendDataIntact) {
    InputBuffer  buf(16);
    const size_t before = buf.capacity();
    EXPECT_EQ(before, 16u);

    std::string big(100, 'z');
    EXPECT_TRUE(buf.append(as_span(big)));
    EXPECT_GE(buf.capacity(), 100u); // grew
    EXPECT_EQ(buf.size(), 100u);

    auto        span = buf.readable_span();
    auto        s2   = buf.readable_span_second();
    std::string got(span.data(), span.size());
    got.append(s2.data(), s2.size());
    EXPECT_EQ(got, big);
}

// A buffer that fills exactly to a sub-capacity boundary must NOT look empty:
// this is the regression for the ring sentinel slot (write_pos==read_pos trap).
TEST_F(InputBufferTest, FullThenDrainNotMistakenEmpty) {
    InputBuffer buf(8);
    // Fill up to one byte below capacity (sentinel slot reserved).
    std::string data(7, 'q');
    EXPECT_TRUE(buf.append(as_span(data)));
    EXPECT_FALSE(buf.empty());
    EXPECT_EQ(buf.size(), 7u);

    // Drain fully and confirm it now reads empty (not stuck non-empty).
    auto all = buf.extract_bytes(7);
    ASSERT_TRUE(all.has_value());
    EXPECT_EQ(*all, data);
    EXPECT_TRUE(buf.empty());
    EXPECT_EQ(buf.size(), 0u);
}

// A legal append may land exactly on the physical end even with free space
// before the read cursor. Its write cursor must wrap before the final consume.
TEST_F(InputBufferTest, AppendEndingAtPhysicalEndRemainsDrainable) {
    InputBuffer       buf(8);
    const std::string first = "ABCDEFG";
    ASSERT_TRUE(buf.append(as_span(first)));
    buf.consume(6); // "G" remains at index 6, write cursor at 7
    const std::string tail = "H";
    ASSERT_TRUE(buf.append(as_span(tail))); // lands at index 7
    EXPECT_EQ(buf.size(), 2u);

    auto all = buf.extract_bytes(2);
    ASSERT_TRUE(all.has_value());
    EXPECT_EQ(*all, "GH");
    EXPECT_TRUE(buf.empty());
}

// Appending exactly the physical capacity must reserve a sentinel byte; otherwise
// consume() wraps the read cursor to zero while the write cursor stays at capacity.
TEST_F(InputBufferTest, ExactCapacityAppendRemainsDrainable) {
    for (size_t cap : {size_t{8}, InputBuffer::DEFAULT_CAPACITY}) {
        SCOPED_TRACE(cap);
        InputBuffer buf(cap);
        std::string data(cap, 'q');
        ASSERT_TRUE(buf.append(as_span(data)));
        EXPECT_GT(buf.capacity(), cap);
        EXPECT_EQ(buf.size(), cap);

        auto all = buf.extract_bytes(cap);
        ASSERT_TRUE(all.has_value());
        EXPECT_EQ(*all, data);
        EXPECT_TRUE(buf.empty());
        EXPECT_EQ(buf.size(), 0u);
    }
}

TEST_F(InputBufferTest, FragmentedExactCapacityAppendRemainsDrainable) {
    InputBuffer       buf(8);
    const std::string first(3, 'a');
    const std::string second(5, 'b');
    ASSERT_TRUE(buf.append(as_span(first)));
    ASSERT_TRUE(buf.append(as_span(second)));
    EXPECT_EQ(buf.size(), 8u);

    auto all = buf.extract_bytes(8);
    ASSERT_TRUE(all.has_value());
    EXPECT_EQ(*all, first + second);
    EXPECT_TRUE(buf.empty());
}

TEST_F(InputBufferTest, ZeroInitialCapacityStillKeepsSentinel) {
    InputBuffer       buf(0);
    const std::string data = "x";
    ASSERT_TRUE(buf.append(as_span(data)));
    auto all = buf.extract_bytes(1);
    ASSERT_TRUE(all.has_value());
    EXPECT_EQ(*all, data);
    EXPECT_TRUE(buf.empty());
}

// The other way to reach zero storage (Huly QB-631): the source of a move. The defaulted move
// left its cursors over storage it no longer owned -- size() reported phantom bytes, and the
// next append wrote through a null pointer, or, once that was guarded, doubled a zero capacity
// forever. A moved-from buffer is an empty ring: it drains nothing and grows on its next append.
TEST_F(InputBufferTest, MovedFromBufferIsAnEmptyRingThatGrowsAgain) {
    const std::string pending = "pending";
    for (const bool by_assignment : {false, true}) {
        SCOPED_TRACE(by_assignment);
        InputBuffer source(8);
        ASSERT_TRUE(source.append(as_span(pending)));
        std::optional<InputBuffer> target;
        if (by_assignment) {
            target.emplace();
            *target = std::move(source);
        } else {
            target.emplace(std::move(source));
        }

        // The moved-from state is the subject of this test.
        EXPECT_TRUE(source.empty());
        EXPECT_EQ(source.size(), 0u);
        EXPECT_TRUE(source.readable_span().empty());
        EXPECT_FALSE(source.peek().has_value());
        source.consume(1);
        for (const std::string data : {"x", "hello world"}) {
            ASSERT_TRUE(source.append(as_span(data)));
            auto drained = source.extract_bytes(data.size());
            ASSERT_TRUE(drained.has_value());
            EXPECT_EQ(*drained, data);
            EXPECT_TRUE(source.empty());
        }

        auto moved = target->extract_bytes(pending.size());
        ASSERT_TRUE(moved.has_value());
        EXPECT_EQ(*moved, pending);
    }
}

TEST_F(InputBufferTest, ResetKeepsCapacity) {
    InputBuffer buf(128);
    std::string data = "payload";
    EXPECT_TRUE(buf.append(as_span(data)));
    const size_t cap = buf.capacity();

    buf.reset();
    EXPECT_TRUE(buf.empty());
    EXPECT_EQ(buf.size(), 0u);
    EXPECT_EQ(buf.capacity(), cap); // storage retained
}

// The storage is not filled with zeros, and no byte of it is read before it was written: the readable range is what
// append() wrote, through a growth, the storage given back and grown again, and a slide. Each stage reads back the
// pattern it wrote, byte for byte.
TEST_F(InputBufferTest, TheReadableRangeIsWhatWasWritten) {
    auto pattern = [](size_t n, int seed) {
        std::string bytes(n, '\0');
        for (size_t i = 0; i < n; ++i)
            bytes[i] = static_cast<char>((i * 31 + static_cast<size_t>(seed)) % 251);
        return bytes;
    };
    auto as_string = [](std::span<const char> view) {
        return std::string(view.data(), view.size());
    };
    InputBuffer buf;
    const auto  first = pattern(40000, 1); // grows past the default
    ASSERT_TRUE(buf.append(as_span(first)));
    EXPECT_GT(buf.capacity(), InputBuffer::DEFAULT_CAPACITY);
    EXPECT_EQ(as_string(buf.readable_span()), first);
    buf.consume(first.size()); // empty: the storage is given back
    EXPECT_EQ(buf.capacity(), InputBuffer::DEFAULT_CAPACITY);
    const auto second = pattern(50000, 2); // grows again from the default
    ASSERT_TRUE(buf.append(as_span(second)));
    EXPECT_EQ(as_string(buf.readable_span()), second);
    const size_t capacity = buf.capacity();
    const auto   more     = pattern(45000, 3); // fits behind: written where nothing was before
    ASSERT_TRUE(buf.append(as_span(more)));
    EXPECT_EQ(as_string(buf.readable_span()), second + more);
    buf.consume(second.size() + more.size() - 10); // ten bytes left near the end of the storage
    const auto last = pattern(6000, 4);            // the tail cannot take it; the ten bytes slide to the front
    ASSERT_TRUE(buf.append(as_span(last)));
    EXPECT_EQ(buf.capacity(), capacity) << "the ten bytes and the read fill less than half: a slide, no growth";
    EXPECT_EQ(as_string(buf.readable_span()), more.substr(more.size() - 10) + last);
}

// An emptied buffer gives storage larger than DEFAULT_CAPACITY back, whichever call empties it: consume() of every
// byte, reset(), compact() on a buffer that never held a byte. Storage at the default or under it stays.
TEST_F(InputBufferTest, AnEmptiedBufferGivesStorageLargerThanTheDefaultBack) {
    const size_t large = 4 * InputBuffer::DEFAULT_CAPACITY;
    std::string  data(100, 'q');
    {
        InputBuffer buf(large);
        ASSERT_TRUE(buf.append(as_span(data)));
        buf.consume(99);
        EXPECT_EQ(buf.capacity(), large) << "one byte still waits";
        buf.consume(1);
        EXPECT_EQ(buf.capacity(), InputBuffer::DEFAULT_CAPACITY);
    }
    {
        InputBuffer buf(large);
        ASSERT_TRUE(buf.append(as_span(data)));
        buf.reset();
        EXPECT_EQ(buf.capacity(), InputBuffer::DEFAULT_CAPACITY);
    }
    {
        InputBuffer buf(large);
        ASSERT_TRUE(buf.append(as_span(data)));
        buf.compact();
        EXPECT_EQ(buf.capacity(), large) << "compact() of a buffer that holds bytes moves them, nothing else";
        buf.consume(50);
        buf.compact();
        EXPECT_EQ(buf.capacity(), large);
        EXPECT_EQ(buf.size(), 50u);
    }
    {
        InputBuffer buf(large);
        buf.compact();
        EXPECT_EQ(buf.capacity(), InputBuffer::DEFAULT_CAPACITY);
    }
}

// ============================================================================
// ViewBuffer — the non-owning cursor
// ============================================================================

class ViewBufferTest : public ::testing::Test {};

TEST_F(ViewBufferTest, LineViewBytesViewCursorAccessors) {
    std::string data = "ab\r\ncd";
    ViewBuffer  vb(as_span(data));

    EXPECT_EQ(vb.size(), 6u);
    EXPECT_EQ(vb.remaining(), 6u);
    EXPECT_EQ(vb.position(), 0u);
    EXPECT_FALSE(vb.empty());

    auto line = vb.extract_line_view();
    ASSERT_TRUE(line.has_value());
    EXPECT_EQ(*line, "ab");
    EXPECT_EQ(vb.position(), 4u); // "ab" + CRLF consumed
    EXPECT_EQ(vb.remaining(), 2u);

    auto cur = vb.current();
    EXPECT_EQ(std::string(cur.data(), cur.size()), "cd");

    auto bytes = vb.extract_bytes_view(2);
    ASSERT_TRUE(bytes.has_value());
    EXPECT_EQ(*bytes, "cd");
    EXPECT_TRUE(vb.empty());
    EXPECT_EQ(vb.remaining(), 0u);

    // extract_bytes_view past the end -> nullopt
    EXPECT_FALSE(vb.extract_bytes_view(1).has_value());
}

// extract_line_view returns a view that ALIASES the underlying memory (zero-copy),
// not a copy. Mutating the source must be visible through the returned view.
TEST_F(ViewBufferTest, LineViewIsZeroCopyAlias) {
    std::string data = "abc\r\n";
    ViewBuffer  vb(as_span(data));
    auto        line = vb.extract_line_view();
    ASSERT_TRUE(line.has_value());
    ASSERT_EQ(line->size(), 3u);
    EXPECT_EQ(line->data(), data.data()); // aliases the source buffer
}

TEST_F(ViewBufferTest, SkipCrlfBranches) {
    {
        std::string data = "\r\nX";
        ViewBuffer  vb(as_span(data));
        EXPECT_TRUE(vb.skip_crlf());
        EXPECT_EQ(vb.position(), 2u);
    }
    {
        std::string data = "XY"; // two bytes but not CRLF
        ViewBuffer  vb(as_span(data));
        EXPECT_FALSE(vb.skip_crlf());
        EXPECT_EQ(vb.position(), 0u); // unchanged on failure
    }
    {
        std::string data = "\r"; // only one byte
        ViewBuffer  vb(as_span(data));
        EXPECT_FALSE(vb.skip_crlf());
        EXPECT_EQ(vb.position(), 0u);
    }
}

TEST_F(ViewBufferTest, FindCrlfNoneFound) {
    std::string data = "abc";
    ViewBuffer  vb(as_span(data));
    EXPECT_FALSE(vb.find_crlf().has_value());
}

TEST_F(ViewBufferTest, GetAndCurrentViews) {
    std::string data = "abcdef";
    ViewBuffer  vb(as_span(data));

    auto g = vb.get(3);
    ASSERT_EQ(g.size(), 3u);
    EXPECT_EQ(std::string(g.data(), g.size()), "abc");
    EXPECT_EQ(vb.position(), 0u); // get() does not consume

    vb.consume(2);
    auto cur = vb.current();
    EXPECT_EQ(std::string(cur.data(), cur.size()), "cdef");

    // get() past the end yields an empty span.
    EXPECT_TRUE(vb.get(100).empty());
}

TEST_F(ViewBufferTest, ResetRebinds) {
    std::string first = "first\r\n";
    ViewBuffer  vb(as_span(first));
    auto        l1 = vb.extract_line_view();
    ASSERT_TRUE(l1.has_value());
    EXPECT_EQ(*l1, "first");
    EXPECT_TRUE(vb.empty());

    std::string second = "second\r\n";
    vb.reset(as_span(second));
    EXPECT_EQ(vb.position(), 0u);
    EXPECT_EQ(vb.size(), second.size());
    auto l2 = vb.extract_line_view();
    ASSERT_TRUE(l2.has_value());
    EXPECT_EQ(*l2, "second");
}

// Length bounds must be overflow-safe: a server-sized length near SIZE_MAX must
// be rejected, not wrap past the `_position + n > size` guard into an
// out-of-bounds span/view. The wrap only triggers when _position > 0, so we
// consume first. (Promoted from test-parser.cpp ViewBufferBounds.)
TEST_F(ViewBufferTest, HugeLengthDoesNotOverflow) {
    const char data[] = "hello";
    ViewBuffer vb(std::span<const char>(data, 5));
    vb.consume(3);                               // _position = 3, "lo" (2 bytes) remain
    const size_t huge = static_cast<size_t>(-1); // _position(3) + huge wraps past SIZE_MAX

    EXPECT_TRUE(vb.get(huge).empty());
    EXPECT_FALSE(vb.extract_bytes_view(huge).has_value());
    EXPECT_FALSE(vb.peek(huge).has_value());

    // Valid bounds still resolve against the 2 remaining bytes.
    EXPECT_EQ(vb.get(2).size(), 2u);
    ASSERT_TRUE(vb.peek(0).has_value());
    EXPECT_EQ(*vb.peek(0), 'l');
    EXPECT_FALSE(vb.peek(2).has_value()); // only 2 remain

    // Skipping has the same saturation contract as the view accessors. These
    // explicit cursor oracles also distinguish a wrapped-back cursor from end.
    struct SkipCase {
        size_t start;
        size_t bytes;
        size_t expected;
    };
    const SkipCase cases[] = {{0, 0, 0}, {0, huge, 5}, {3, 0, 3}, {3, 1, 4}, {3, 2, 5}, {3, 3, 5}, {3, huge, 5}};
    for (const auto &c : cases) {
        SCOPED_TRACE(::testing::Message() << "start=" << c.start << " bytes=" << c.bytes);
        ViewBuffer cursor(std::span<const char>(data, 5));
        cursor.consume(c.start);
        cursor.consume(c.bytes);
        EXPECT_EQ(cursor.position(), c.expected);
        EXPECT_GE(cursor.position(), c.start);
        EXPECT_EQ(cursor.empty(), c.expected == 5);
    }
}
