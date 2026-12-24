/**
 * @file unit/parser/resp-split-reply.cpp
 * @brief Incremental RESP decoding, retained children and line search budgets.
 *
 * What the cases count, with no clock:
 *   - Element constructions. A replaced global `operator new` counts the allocations of exactly `sizeof(Value)`
 *     bytes: one per element the parser builds (`std::make_unique<Value>`), plus one for the vector `parse_all()`
 *     returns. A reply of E elements costs exactly E + 1 at every read size, whatever the standard library: no vector
 *     of children takes sizeof(Value) bytes here -- an aggregate decoded whole reserves its declared count (each
 *     checked not to be that size), one its reads continue takes room for the children the bytes can hold (room_for
 *     in parser.h), never grown one push at a time. The count is checked after every read, so a read that decodes
 *     again what an earlier read decoded fails at that read.
 *   - Bytes read again. A case writes into the bytes the parser holds -- its own, non-const storage, which
 *     `unparsed_data()` shows -- what would change the answer of a decode that read them again: a CRLF inside a line
 *     an earlier read searched, another digit in a bulk's length line an earlier read decoded, an invalid type byte
 *     over elements an earlier read built. The answer stays the one the bytes gave when they arrived.
 *   - Copies of a bulk payload: the allocations at least as large as the payload, one -- the value's own string.
 *   - An allocation that fails. The same `operator new` throws `std::bad_alloc` at the n-th allocation a case arms:
 *     after the exception, the next calls hand out exactly the replies the buffered bytes hold.
 * The replaced `operator new` is compiled out where a sanitizer's runtime defines it (see QB_TEST_TSAN_ACTIVE):
 * the counting cases skip there by name, the others run.
 *
 * The rest holds the parser's contract between reads: several replies in one read come out in order, a whole reply
 * then a partial one gives the first at once and the second when it completes, `reset()` forgets a partial reply,
 * `state()` says what the next byte continues, the three limits refuse at the length line, and every chunking of
 * a corpus -- each RESP2 and RESP3 type, nested, the limits' edges, the malformed shapes resp-codec.cpp holds --
 * gives the values and the errors that one read of the whole gives (Huly QB-1284).
 *
 * qb - C++ Actor Framework
 * Copyright (C) 2011-2026 isndev. All rights reserved.
 * Licensed under the Apache License, Version 2.0.
 */

#include <algorithm>
#include <atomic>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

#ifdef _MSC_VER
#include <malloc.h> // _aligned_malloc / _aligned_free
#endif

#include <gtest/gtest.h>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <sys/mman.h>
#endif

#include <qbm/redis/parser/parser.h>

#include "shared/resp_corpus.h"

using namespace qb::redis::parser;

namespace {
std::atomic<bool>        g_counting{false};
std::atomic<std::size_t> g_value_sized{0}; // allocations of exactly sizeof(Value) bytes
std::atomic<std::size_t> g_at_least{0};    // allocations of at least g_at_least_size bytes
std::atomic<std::size_t> g_at_least_size{~std::size_t{0}};
std::atomic<long>        g_throw_at{0}; // the n-th allocation from now throws std::bad_alloc; 0: none
std::atomic<std::size_t> g_live{0};     // bytes the non-aligned forms hold now (0 where the replacement is compiled out)

/// Counts from its construction to its destruction.
struct CountScope {
    explicit CountScope(std::size_t at_least = ~std::size_t{0}) {
        g_value_sized.store(0, std::memory_order_relaxed);
        g_at_least.store(0, std::memory_order_relaxed);
        g_at_least_size.store(at_least, std::memory_order_relaxed);
        g_counting.store(true, std::memory_order_relaxed);
    }
    ~CountScope() {
        g_counting.store(false, std::memory_order_relaxed);
    }
    CountScope(const CountScope &)            = delete;
    CountScope &operator=(const CountScope &) = delete;
    [[nodiscard]] static std::size_t
    value_sized() {
        return g_value_sized.load(std::memory_order_relaxed);
    }
    [[nodiscard]] static std::size_t
    at_least() {
        return g_at_least.load(std::memory_order_relaxed);
    }
};
} // namespace

// The replacement is the one resp-aggregate-reserve.cpp carries, for the same reasons: ThreadSanitizer's and
// MemorySanitizer's runtimes (and clang's DataFlowSanitizer and LeakSanitizer alone) define every form strongly,
// so a definition here does not link on Linux; and the set must be complete, every allocating form paired with
// its own release.
#if defined(__has_feature)
#if __has_feature(thread_sanitizer) || __has_feature(memory_sanitizer)
#define QB_TEST_TSAN_ACTIVE 1
#endif
#endif
#if defined(__clang__) && defined(__has_feature)
#if __has_feature(dataflow_sanitizer) \
    || (__has_feature(leak_sanitizer) && !__has_feature(address_sanitizer) && !__has_feature(hwaddress_sanitizer))
#define QB_TEST_TSAN_ACTIVE 1
#endif
#endif
#if defined(__SANITIZE_THREAD__) // GCC spelling
#define QB_TEST_TSAN_ACTIVE 1
#endif
#ifndef QB_TEST_TSAN_ACTIVE
#define QB_TEST_TSAN_ACTIVE 0
#endif

#if !QB_TEST_TSAN_ACTIVE
namespace {
inline void
note_allocation(std::size_t n) noexcept {
    if (!g_counting.load(std::memory_order_relaxed))
        return;
    if (n == sizeof(Value))
        g_value_sized.fetch_add(1, std::memory_order_relaxed);
    if (n >= g_at_least_size.load(std::memory_order_relaxed))
        g_at_least.fetch_add(1, std::memory_order_relaxed);
}

// A size header before each block (16 bytes, the default new alignment) gives what a block holds when it is released.
inline void *
counted_alloc_nothrow(std::size_t n) noexcept {
    note_allocation(n);
    auto *block = static_cast<std::size_t *>(std::malloc(n + 16));
    if (!block)
        return nullptr;
    *block = n;
    g_live.fetch_add(n, std::memory_order_relaxed);
    return reinterpret_cast<char *>(block) + 16;
}

inline void
counted_free(void *p) noexcept {
    if (!p)
        return;
    auto *block = reinterpret_cast<std::size_t *>(static_cast<char *>(p) - 16);
    g_live.fetch_sub(*block, std::memory_order_relaxed);
    std::free(block);
}

inline void *
counted_alloc(std::size_t n) {
    if (g_throw_at.load(std::memory_order_relaxed) > 0 && g_throw_at.fetch_sub(1, std::memory_order_relaxed) == 1)
        throw std::bad_alloc(); // the allocation a case made fail
    void *p = counted_alloc_nothrow(n);
    if (!p)
        throw std::bad_alloc();
    return p;
}

inline void *
aligned_storage_alloc(std::size_t align, std::size_t size) noexcept {
#ifdef _MSC_VER
    return _aligned_malloc(size, align);
#else
    return std::aligned_alloc(align, size);
#endif
}

inline void
aligned_storage_free(void *p) noexcept {
#ifdef _MSC_VER
    _aligned_free(p);
#else
    std::free(p);
#endif
}

inline void *
counted_alloc_aligned_nothrow(std::size_t n, std::align_val_t a) noexcept {
    const std::size_t align = static_cast<std::size_t>(a);
    const std::size_t size  = ((n ? n : 1) + align - 1) / align * align;
    note_allocation(n);
    return aligned_storage_alloc(align, size);
}

inline void *
counted_alloc_aligned(std::size_t n, std::align_val_t a) {
    if (g_throw_at.load(std::memory_order_relaxed) > 0 && g_throw_at.fetch_sub(1, std::memory_order_relaxed) == 1)
        throw std::bad_alloc(); // the allocation a case made fail
    void *p = counted_alloc_aligned_nothrow(n, a);
    if (!p)
        throw std::bad_alloc();
    return p;
}
} // namespace

void *
operator new(std::size_t n) {
    return counted_alloc(n);
}
void *
operator new[](std::size_t n) {
    return counted_alloc(n);
}
void *
operator new(std::size_t n, const std::nothrow_t &) noexcept {
    return counted_alloc_nothrow(n);
}
void *
operator new[](std::size_t n, const std::nothrow_t &) noexcept {
    return counted_alloc_nothrow(n);
}
void *
operator new(std::size_t n, std::align_val_t a) {
    return counted_alloc_aligned(n, a);
}
void *
operator new[](std::size_t n, std::align_val_t a) {
    return counted_alloc_aligned(n, a);
}
void *
operator new(std::size_t n, std::align_val_t a, const std::nothrow_t &) noexcept {
    return counted_alloc_aligned_nothrow(n, a);
}
void *
operator new[](std::size_t n, std::align_val_t a, const std::nothrow_t &) noexcept {
    return counted_alloc_aligned_nothrow(n, a);
}
void
operator delete(void *p) noexcept {
    counted_free(p);
}
void
operator delete[](void *p) noexcept {
    counted_free(p);
}
void
operator delete(void *p, std::size_t) noexcept {
    counted_free(p);
}
void
operator delete[](void *p, std::size_t) noexcept {
    counted_free(p);
}
void
operator delete(void *p, const std::nothrow_t &) noexcept {
    counted_free(p);
}
void
operator delete[](void *p, const std::nothrow_t &) noexcept {
    counted_free(p);
}
void
operator delete(void *p, std::align_val_t) noexcept {
    aligned_storage_free(p);
}
void
operator delete[](void *p, std::align_val_t) noexcept {
    aligned_storage_free(p);
}
void
operator delete(void *p, std::size_t, std::align_val_t) noexcept {
    aligned_storage_free(p);
}
void
operator delete[](void *p, std::size_t, std::align_val_t) noexcept {
    aligned_storage_free(p);
}
void
operator delete(void *p, std::align_val_t, const std::nothrow_t &) noexcept {
    aligned_storage_free(p);
}
void
operator delete[](void *p, std::align_val_t, const std::nothrow_t &) noexcept {
    aligned_storage_free(p);
}
#endif // !QB_TEST_TSAN_ACTIVE

namespace {

/// Whether the replaced operator new sees this binary's allocations (it does not where a sanitizer owns them).
bool
counter_is_live() {
    static volatile std::size_t opaque = sizeof(Value); // opaque, or the pair below is elided at -O2
    const std::size_t           n      = opaque;
    CountScope                  scope;
    auto                       *p = static_cast<char *>(::operator new(n));
    p[0]                          = 'x';
    volatile char sink            = p[0];
    (void) sink;
    const bool seen = CountScope::value_sized() == 1;
    ::operator delete(p);
    return seen;
}

// MSVC's debug STL (`_ITERATOR_DEBUG_LEVEL` above 0) gives every container and string a block of its own bookkeeping,
// allocated by its construction and by each of its moves -- moves the standard makes noexcept. Two kinds of case hold
// for a release STL only, and MSVC's Release builds and every g++ and clang build run them. A case that makes the n-th
// allocation of a decode fail: failed there, the allocation terminates inside the library, whatever the parser does
// about it (a case whose failure lands in InputBuffer's own storage, which no container's bookkeeping touches, runs
// there too). A case whose bound on a count of allocations is closer than the blocks the debug STL adds to the paths it
// compares: the count no longer tells the property from its defect (a case whose defect costs more than those blocks
// bounds it so, and runs there too).
constexpr bool STL_ALLOCATES_ITS_OWN =
#if defined(_ITERATOR_DEBUG_LEVEL) && _ITERATOR_DEBUG_LEVEL > 0
    true;
#else
    false;
#endif
constexpr const char *FAILURE_IN_THE_STL =
    "MSVC's debug STL allocates its bookkeeping in noexcept moves: a failure made there terminates in the library";
constexpr const char *COUNT_OF_THE_STL =
    "MSVC's debug STL allocates its bookkeeping in each container's construction and move: the counts this case "
    "compares differ by fewer allocations than those it adds";

// ---------------------------------------------------------------------------------------------------------------
// A value written out whole, the order of an aggregate's children included: two values print the same when they
// are the same reply.
// ---------------------------------------------------------------------------------------------------------------

std::string dump(const Value &value);

std::string
dump_children(const std::vector<std::unique_ptr<Value>> &children) {
    std::string out = std::to_string(children.size()) + "[";
    for (const auto &child : children)
        out += (child ? dump(*child) : std::string("<null>")) + ",";
    return out + "]";
}

std::string
dump_entries(const Map &map) {
    std::string out = std::to_string(map.size()) + "{";
    for (const auto &[key, val] : map.entries)
        out += (key ? dump(*key) : std::string("<null>")) + "=>" + (val ? dump(*val) : std::string("<null>")) + ",";
    return out + "}";
}

std::string
dump(const Value &value) {
    if (value.is_null())
        return "_";
    if (value.is_simple_string())
        return "+" + value.as_simple_string().value;
    if (value.is_simple_error())
        return "-" + value.as_simple_error().prefix + "|" + value.as_simple_error().message;
    if (value.is_integer())
        return ":" + std::to_string(value.as_integer().value);
    if (value.is_bulk_string())
        return "$" + std::to_string(value.as_bulk_string().value.size()) + ":" + value.as_bulk_string().value;
    if (value.is_array())
        return "*" + dump_children(value.as_array().elements);
    if (value.is_boolean())
        return value.as_boolean().value ? "#t" : "#f";
    if (value.is_double()) {
        const double d = value.as_double().value;
        if (std::isnan(d))
            return ",nan";
        char buffer[64];
        auto [end, ec] = std::to_chars(buffer, buffer + sizeof(buffer), d);
        return "," + (ec == std::errc{} ? std::string(buffer, end) : std::string("?"));
    }
    if (value.is_big_number())
        return std::string("(") + (value.as_big_number().negative ? "neg:" : "") + value.as_big_number().value;
    if (std::holds_alternative<BulkError>(value))
        return "!" + value.as_bulk_error().prefix + "|" + value.as_bulk_error().message;
    if (std::holds_alternative<VerbatimString>(value))
        return "=" + std::string(value.as_verbatim_string().encoding_view()) + ":" + value.as_verbatim_string().value;
    if (value.is_map())
        return "%" + dump_entries(value.as_map());
    if (value.is_attribute()) {
        const auto &attribute = value.as_attribute();
        return "|" + dump_entries(attribute.data) + "->" + (attribute.value ? dump(*attribute.value) : std::string("<none>"));
    }
    if (value.is_set())
        return "~" + dump_children(value.as_set().elements);
    if (value.is_push())
        return ">" + dump_children(value.as_push().elements);
    return "<unknown>";
}

/// The bytes of `wire` in reads of `read_size` bytes (0: one read of the whole).
std::vector<std::string_view>
reads_of(std::string_view wire, std::size_t read_size) {
    std::vector<std::string_view> reads;
    if (read_size == 0)
        read_size = wire.size();
    for (std::size_t at = 0; at < wire.size(); at += read_size)
        reads.push_back(wire.substr(at, std::min(read_size, wire.size() - at)));
    return reads;
}

/// Writes `bytes` at `offset` into the bytes the parser holds (its own, non-const storage).
void
overwrite_held_bytes(RespParser &parser, std::size_t offset, std::string_view bytes) {
    const auto held = parser.unparsed_data();
    ASSERT_LE(offset + bytes.size(), held.size()) << "the bytes to overwrite are not held";
    std::copy(bytes.begin(), bytes.end(), const_cast<char *>(held.data()) + offset);
}

// ---------------------------------------------------------------------------------------------------------------
// One reply of each aggregate kind, larger than 64 KiB so that every read size below splits it.
// ---------------------------------------------------------------------------------------------------------------

struct Shape {
    std::string              name;
    std::string              wire;
    std::size_t              elements; ///< every value below the top level, at any nesting: one std::make_unique<Value> each
    std::vector<std::size_t> counts;   ///< the aggregates' declared counts, to check no reserve has sizeof(Value) bytes
};

std::string
integers(std::size_t count) {
    std::string out;
    for (std::size_t i = 0; i < count; ++i)
        out += ":" + std::to_string(i) + "\r\n";
    return out;
}

Shape
flat(std::string name, char type, std::size_t count) {
    return Shape{std::move(name), std::string(1, type) + std::to_string(count) + "\r\n" + integers(count), count, {count}};
}

Shape
map_shape(std::size_t pairs) {
    std::string wire = "%" + std::to_string(pairs) + "\r\n";
    for (std::size_t i = 0; i < pairs; ++i)
        wire += "+k" + std::to_string(i) + "\r\n:" + std::to_string(i) + "\r\n";
    return Shape{"map", std::move(wire), 2 * pairs, {pairs}};
}

/// An attribute of `pairs` entries decorating an array of `count` integers.
Shape
attribute_shape(std::size_t pairs, std::size_t count) {
    std::string wire = "|" + std::to_string(pairs) + "\r\n";
    for (std::size_t i = 0; i < pairs; ++i)
        wire += "+a" + std::to_string(i) + "\r\n$2\r\nv" + std::to_string(i % 10) + "\r\n";
    wire += "*" + std::to_string(count) + "\r\n" + integers(count);
    return Shape{"attribute", std::move(wire), 2 * pairs + 1 + count, {pairs, count}};
}

/// An array of `a` maps, each of `b` keys whose values are arrays of `c` integers.
Shape
nested_shape(std::size_t a, std::size_t b, std::size_t c) {
    std::string wire = "*" + std::to_string(a) + "\r\n";
    for (std::size_t i = 0; i < a; ++i) {
        wire += "%" + std::to_string(b) + "\r\n";
        for (std::size_t j = 0; j < b; ++j)
            wire += "+k" + std::to_string(j) + "\r\n*" + std::to_string(c) + "\r\n" + integers(c);
    }
    return Shape{"array_of_maps_of_arrays", std::move(wire), a * (1 + 2 * b + b * c), {a, b, c}};
}

const std::vector<Shape> &
shapes() {
    static const std::vector<Shape> all = {
        flat("array", type_id::ARRAY, 10000), flat("set", type_id::SET, 10000), flat("push", type_id::PUSH, 10000), map_shape(5000),
        attribute_shape(2500, 5000),          nested_shape(35, 10, 40),
    };
    return all;
}

/// Each shape decoded whole, once for every case that compares with it; null if it does not decode.
const Value *
whole_value(std::size_t shape_index) {
    static const std::vector<std::optional<Value>> values = [] {
        std::vector<std::optional<Value>> all;
        for (const auto &shape : shapes()) {
            auto decoded = parse(shape.wire);
            all.emplace_back();
            if (decoded.has_value())
                all.back().emplace(std::move(*decoded));
        }
        return all;
    }();
    return values[shape_index] ? &*values[shape_index] : nullptr;
}

enum class Drive { parse_all, parse_each, has_complete_value_then_parse_all };

const char *
drive_name(Drive drive) {
    switch (drive) {
        case Drive::parse_all:
            return "parse_all";
        case Drive::parse_each:
            return "parse";
        default:
            return "has_complete_value_then_parse_all";
    }
}

// The cases below skip where the count sees nothing. Compiled into this binary, the replacement sees it: a build that
// loses it fails here, by name, and does not skip them.
TEST(AllocationCount, SeesThisBinaryWhereverItIsCompiled) {
    EXPECT_EQ(counter_is_live(), QB_TEST_TSAN_ACTIVE == 0);
}

// ---------------------------------------------------------------------------------------------------------------
// Each element is built once, whatever the size of the reads.
// ---------------------------------------------------------------------------------------------------------------

class EachElementIsBuiltOnce : public ::testing::TestWithParam<std::tuple<std::size_t, std::size_t, Drive>> {};

TEST_P(EachElementIsBuiltOnce, AtEveryReadSize) {
    if (!counter_is_live()) {
        GTEST_SKIP() << "the operator new replacement does not see this binary's allocations (a sanitizer's runtime "
                        "defines operator new)";
    }
    const auto &[shape_index, read_size, drive] = GetParam();
    const Shape &shape                          = shapes()[shape_index];
    ASSERT_GT(shape.wire.size(), std::size_t{65536}) << "a 64 KiB read must split the reply";
    for (const std::size_t count : shape.counts) {
        // A reserve of `count` slots (8 or 16 bytes each) the size of a Value would be counted as an element.
        ASSERT_NE(count * sizeof(std::unique_ptr<Value>), sizeof(Value));
        ASSERT_NE(count * 2 * sizeof(std::unique_ptr<Value>), sizeof(Value));
    }

    const Value *whole = whole_value(shape_index);
    ASSERT_NE(whole, nullptr) << shape.name << " does not decode";

    // One element per std::make_unique<Value>; parse_all() also allocates the vector it returns (one Value).
    const std::size_t  budget = shape.elements + (drive == Drive::parse_each ? 0 : 1);
    const auto         reads  = reads_of(shape.wire, read_size);
    RespParser         parser;
    std::vector<Value> delivered;
    delivered.reserve(2); // allocated before the count starts: the count is the parser's alone
    std::size_t built = 0;
    {
        CountScope scope;
        for (std::size_t r = 0; r < reads.size(); ++r) {
            ASSERT_TRUE(parser.feed(reads[r]));
            if (drive == Drive::parse_each) {
                for (auto value = parser.parse(); value.has_value(); value = parser.parse())
                    delivered.push_back(std::move(*value));
            } else {
                if (drive == Drive::has_complete_value_then_parse_all)
                    (void) parser.has_complete_value();
                for (auto &value : parser.parse_all())
                    delivered.push_back(std::move(value));
            }
            built = CountScope::value_sized();
            ASSERT_LE(built, budget) << shape.name << ", reads of " << read_size << " bytes, " << drive_name(drive) << ": read " << r + 1
                                     << " of " << reads.size() << " built " << built << " elements; the reply has " << shape.elements
                                     << " -- an earlier read's elements were decoded again";
        }
    }
    ASSERT_FALSE(parser.has_error());
    EXPECT_EQ(built, budget) << shape.name << ": each element built once";
    ASSERT_EQ(delivered.size(), 1u);
    EXPECT_TRUE(static_cast<const ValueBase &>(delivered.front()) == static_cast<const ValueBase &>(*whole))
        << shape.name << ": the reply read in pieces differs from the reply read whole\nin pieces: " << dump(delivered.front()).substr(0, 400)
        << "\nwhole:     " << dump(*whole).substr(0, 400);
    EXPECT_TRUE(parser.unparsed_data().empty());
    EXPECT_EQ(parser.state(), State::READY);
}

/// A case's name: the shape, the read size, how the reads are decoded.
std::string
read_size_case_name(const ::testing::TestParamInfo<std::tuple<std::size_t, std::size_t, Drive>> &info) {
    const auto &[shape_index, read_size, drive] = info.param;
    return shapes()[shape_index].name + "_" + (read_size == 0 ? std::string("whole") : "reads_of_" + std::to_string(read_size)) + "_"
           + drive_name(drive);
}

INSTANTIATE_TEST_SUITE_P(ReadSizes, EachElementIsBuiltOnce,
                         ::testing::Combine(::testing::Range(std::size_t{0}, std::size_t{6}),
                                            ::testing::Values(std::size_t{1}, std::size_t{7}, std::size_t{1448}, std::size_t{65536},
                                                              std::size_t{0}),
                                            ::testing::Values(Drive::parse_all, Drive::parse_each, Drive::has_complete_value_then_parse_all)),
                         read_size_case_name);

// ---------------------------------------------------------------------------------------------------------------
// The bytes an earlier read decoded or searched are not read again.
// ---------------------------------------------------------------------------------------------------------------

// A standalone line and a line inside an aggregate both retain the first search point.
TEST(BytesAReadDecoded, ALineIsSearchedForItsEndOnlyInBytesNoReadSearched) {
    for (const std::string_view prefix : {std::string_view(""), std::string_view("*2\r\n:1\r\n")}) {
        for (const char type : {type_id::SIMPLE_STRING, type_id::SIMPLE_ERROR}) {
            SCOPED_TRACE(std::string(prefix) + type);
            const std::string line(1000, 'a');
            RespParser        parser;
            ASSERT_TRUE(parser.feed(std::string(prefix) + type + line));
            EXPECT_TRUE(parser.parse_all().empty());
            // A CRLF written into the part of the line the reads searched: a search that starts again from the
            // line's first byte ends the line there.
            overwrite_held_bytes(parser, prefix.size() + 101, "\r\n");
            ASSERT_TRUE(parser.feed("z\r\n"));
            auto values = parser.parse_all();
            ASSERT_FALSE(parser.has_error()) << "the bytes after the written CRLF were decoded as a reply";
            ASSERT_EQ(values.size(), 1u);
            std::string expected_line = line + "z";
            expected_line.replace(100, 2, "\r\n");
            const Value *got = &values.front();
            if (!prefix.empty()) {
                ASSERT_TRUE(got->is_array());
                ASSERT_EQ(got->as_array().size(), 2u);
                EXPECT_EQ(dump(*got->as_array()[0]), ":1");
                got = got->as_array()[1];
            }
            if (type == type_id::SIMPLE_STRING) {
                EXPECT_EQ(dump(*got), "+" + expected_line);
            } else {
                EXPECT_EQ(dump(*got), "-" + expected_line + "|");
            }
        }
    }
}

// After each unsuccessful search plant a delimiter among the candidates already tested.
// Delivery must copy the complete payload, including every planted delimiter.
TEST(BytesAReadDecoded, ALineKeepsItsFirstSearchPoint) {
    for (const std::size_t read : {std::size_t{1}, std::size_t{7}, std::size_t{100}})
        for (const int ask : {0, 1, 2}) {
            SCOPED_TRACE(read);
            SCOPED_TRACE(ask == 0 ? "not asked" : ask == 1 ? "asked first" : "asked alone");
            const std::string  wire = "+" + std::string(3000, 'a') + "\r\n";
            std::string        held = wire; // the bytes as the parser holds them, the CRLFs written included
            RespParser         parser;
            std::vector<Value> values;
            std::size_t        fed = 0, writes = 0;
            while (fed < wire.size() && values.empty()) {
                const std::size_t n = std::min(read, wire.size() - fed);
                ASSERT_TRUE(parser.feed(std::string_view(wire).substr(fed, n)));
                fed += n;
                const bool whole = ask == 0 || parser.has_complete_value();
                if (ask != 0) {
                    EXPECT_EQ(whole, fed == wire.size());
                }
                if (ask != 2 || whole) {
                    for (auto &value : parser.parse_all())
                        values.push_back(std::move(value));
                }
                const std::size_t searched = parser.unparsed_data().size(); // the next read searches from its last byte on
                if (values.empty() && searched >= 4) {
                    const std::size_t at = 1 + (writes++ * 7) % (searched - 3); // after the type byte, before the last two
                    overwrite_held_bytes(parser, at, "\r\n");
                    held.replace(at, 2, "\r\n");
                }
            }
            ASSERT_FALSE(parser.has_error()) << "a written CRLF was found: the line was searched again from its start";
            ASSERT_EQ(values.size(), 1u);
            EXPECT_GT(writes, 0u);
            EXPECT_EQ(dump(values.front()), "+" + held.substr(1, held.size() - 3));
        }
}

// The scalar pre-check in 3.3.0 never owns a string, including a big number or
// a malformed line's diagnostic. The same calls must still work with allocation disabled.
TEST(AllocationFailure, ScalarProbesDoNotAllocate) {
    if (!counter_is_live() || STL_ALLOCATES_ITS_OWN) {
        GTEST_SKIP() << "requires observable allocations without iterator bookkeeping";
    }
    for (const std::string_view wire :
         {"-ERR a long message that exceeds inline storage\r\n", "(12345678901234567890123456789012345\r\n",
          "(1234567890123456789012345678901234x\r\n", ",1.5junk that exceeds inline storage\r\n", "#x\r\n", "_xx", "#t!!",
          ":-09223372036854775808\r\n"}) {
        SCOPED_TRACE(wire);
        const auto expected = parse(wire);
        RespParser parser;
        ASSERT_TRUE(parser.feed(wire));
        bool answered = false;
        g_throw_at.store(1);
        try {
            answered = parser.has_complete_value();
        } catch (const std::bad_alloc &) {
        }
        g_throw_at.store(0);
        ASSERT_TRUE(answered);
        EXPECT_EQ(parser.is_complete(), expected.has_value());
        const auto result = parser.parse();
        ASSERT_EQ(result.has_value(), expected.has_value());
        if (result) {
            EXPECT_EQ(dump(*result), dump(*expected));
        } else {
            EXPECT_EQ(result.error().code(), expected.error().code());
            EXPECT_EQ(result.error().message(), expected.error().message());
        }
    }
}

// 3.3.0 returns the same value and consumes the entire line in each schedule.
// Exercise the same wire sizes, cut rounding and calling paths as the work measurements.
TEST(BytesAReadDecoded, WholeAndSplitLineSchedules) {
    const std::string wires[] = {
        "+\r\n",
        "+OK\r\n",
        ":1234567\r\n",
        "-ERR hi\r\n",
        "$-1\r\n",
        ":-9223372036854775808\r\n",
        "+" + std::string(61, 'a') + "\r\n",
        "+" + std::string(1021, 'a') + "\r\n"
    };
    for (const auto &wire : wires) {
        const auto expected = parse(wire);
        ASSERT_TRUE(expected.has_value());
        const std::size_t chunks[] = {1, 2, 3, 4, 5, 8, 16, wire.size()};
        for (const auto k : chunks) {
            if (k > wire.size())
                continue;
            for (const bool up : {false, true}) {
                if (up && wire.size() % k == 0)
                    continue;
                for (const char drive : {'S', 'A', 'Q'}) {
                    RespParser  parser;
                    std::size_t start = 0;
                    for (std::size_t j = 1; j <= k; ++j) {
                        const auto end = (wire.size() * j + (up ? k - 1 : 0)) / k;
                        ASSERT_TRUE(parser.feed(std::string_view(wire).substr(start, end - start)));
                        start = end;
                        if (drive == 'A') {
                            auto result = parser.parse_all();
                            ASSERT_EQ(result.size(), j == k ? 1u : 0u);
                            if (j == k) {
                                EXPECT_EQ(dump(result.front()), dump(*expected));
                            }
                        } else {
                            if (drive == 'Q') {
                                const bool answer = parser.has_complete_value();
                                ASSERT_EQ(answer, j == k);
                                if (!answer)
                                    continue;
                            }
                            const auto result = parser.parse();
                            ASSERT_EQ(result.has_value(), j == k);
                            if (j == k) {
                                EXPECT_EQ(dump(*result), dump(*expected));
                            } else {
                                EXPECT_EQ(result.error().code(), ParseErrorCode::INCOMPLETE_DATA);
                            }
                        }
                    }
                    EXPECT_TRUE(parser.unparsed_data().empty());
                }
            }
        }
    }
}

// 3.3.0 exposes only five bytes before coalescing this wrapped bulk. parse() delivers x.
// The contiguous input buffer makes all seven bytes available to the probe as well.
TEST(StateBetweenReads, BulkCrossingTheInitialCapacity) {
    RespParser parser;
    ASSERT_TRUE(parser.feed("+" + std::string(16376, 'a') + "\r\n$1"));
    ASSERT_TRUE(parser.parse().has_value());
    ASSERT_TRUE(parser.feed("\r\nx\r\n"));
    EXPECT_EQ(parser.unparsed_data().size(), 7u);
    EXPECT_TRUE(parser.has_complete_value());
    const auto value = parser.parse();
    ASSERT_TRUE(value.has_value());
    EXPECT_EQ(value->as_bulk_string().value, "x");
}

// In 3.3.0 both declarations in each pair are incomplete. Today the second
// cannot fit in the input buffer even if it is the only buffered reply.
TEST(StateBetweenReads, PayloadRoomIsRelativeToItsReply) {
    for (const bool nested : {false, true}) {
        for (const bool over : {false, true}) {
            const auto length = (nested ? 536870893 : 536870897) + (over ? 1 : 0);
            const auto wire   = std::string(nested ? "*1\r\n$" : "$") + std::to_string(length) + "\r\n";
            RespParser parser;
            ASSERT_TRUE(parser.feed("+ok\r\n" + wire));
            ASSERT_EQ(parser.parse_all().size(), 1u);
            EXPECT_EQ(parser.has_error(), over);
            const auto result = parse(wire);
            ASSERT_FALSE(result.has_value());
            EXPECT_EQ(result.error().code(), over ? ParseErrorCode::BUFFER_OVERFLOW : ParseErrorCode::INCOMPLETE_DATA);
        }
    }
}

// 3.3.0 remains READY throughout. The streaming state now tracks the child
// from its type byte, including when the preceding read ends at the parent header.
TEST(StateBetweenReads, FirstByteOfAChildSelectsItsState) {
    for (const char type : {'+', '*', ':'}) {
        RespParser parser;
        ASSERT_TRUE(parser.feed("*1\r\n"));
        ASSERT_FALSE(parser.parse().has_value());
        EXPECT_EQ(parser.state(), State::PARSING_AGGREGATE);
        ASSERT_TRUE(parser.feed(std::string_view(&type, 1)));
        ASSERT_FALSE(parser.has_complete_value());
        EXPECT_EQ(parser.state(), type == '*' ? State::PARSING_LENGTH : State::PARSING_SIMPLE);
        ASSERT_TRUE(parser.feed("0\r\n"));
        ASSERT_TRUE(parser.parse().has_value());
    }
}

// 3.3.0 returns zero, but starts each search over. With bytewise input there is at most
// one new CR candidate per read. Before every advancing search replace the last tested
// pair with CRLF. A forward scan starting at ANY older candidate must hit it. Restore
// the digits before conversion. Exercise each path alone so neither can mask the other.
TEST(BytesAReadDecoded, BytewiseIntegerChecksOnlyTheNewCandidate) {
    for (const bool probe : {false, true}) {
        SCOPED_TRACE(probe);
        RespParser        parser;
        const std::string wire = ":" + std::string(1021, '0') + "\r\n";
        for (std::size_t i = 0; i < wire.size() - 1; ++i) {
            ASSERT_TRUE(parser.feed(std::string_view(wire).substr(i, 1)));
            if (i >= 3)
                overwrite_held_bytes(parser, i - 2, "\r\n");
            if (probe) {
                ASSERT_FALSE(parser.has_complete_value()) << i;
            } else {
                const auto result = parser.parse();
                ASSERT_FALSE(result.has_value()) << i;
                ASSERT_EQ(result.error().code(), ParseErrorCode::INCOMPLETE_DATA) << i;
            }
            if (i >= 3)
                overwrite_held_bytes(parser, i - 2, "00");
        }
        ASSERT_TRUE(parser.feed("\n"));
        if (probe) {
            ASSERT_TRUE(parser.has_complete_value());
        }
        const auto result = parser.parse();
        ASSERT_TRUE(result.has_value());
        EXPECT_EQ(result->as_integer().value, 0);
        EXPECT_TRUE(parser.unparsed_data().empty());
    }
}

// 3.3.0 converts INT64_MIN once at delivery. Change the digits after the probe to
// distinguish delivering its conversion from running the converter a second time.
TEST(BytesAReadDecoded, ProbeKeepsTheConvertedIntegerAcrossAMove) {
    RespParser parser;
    for (std::string_view part : {":-92233", "72036854", "775808\r\n"}) {
        ASSERT_TRUE(parser.feed(part));
        EXPECT_EQ(parser.has_complete_value(), part.back() == '\n');
    }
    ASSERT_TRUE(parser.is_complete());
    overwrite_held_bytes(parser, 2, "1");
    RespParser next(std::move(parser));
    const auto result = next.parse();
    ASSERT_TRUE(result.has_value());
    EXPECT_EQ(result->as_integer().value, std::numeric_limits<std::int64_t>::min());
    ASSERT_TRUE(next.feed(":x\r\n"));
    ASSERT_TRUE(next.has_complete_value());
    const auto invalid = next.parse();
    ASSERT_FALSE(invalid.has_value());
    EXPECT_EQ(invalid.error().code(), ParseErrorCode::INVALID_INTEGER);
}

// 3.3.0 finds INVALID_INTEGER on the LF and leaves all five bytes. Its probe
// only checks framing. Even a diagnostic longer than inline storage waits for parse().
TEST(BytesAReadDecoded, InvalidIntegerKeepsItsEndAndDefersItsMessage) {
    for (const std::string digits : {"x0", "x0000000000000000000000000000000000000000"}) {
        for (const bool three : {false, true}) {
            RespParser parser;
            if (three) {
                ASSERT_TRUE(parser.feed(":"));
                ASSERT_FALSE(parser.has_complete_value());
                ASSERT_TRUE(parser.feed(digits));
            } else {
                ASSERT_TRUE(parser.feed(":" + digits));
            }
            ASSERT_FALSE(parser.has_complete_value());
            ASSERT_TRUE(parser.feed("\r\n"));
            std::size_t allocations = 0;
            {
                CountScope count(1);
                EXPECT_TRUE(parser.has_complete_value());
                EXPECT_TRUE(parser.has_complete_value());
                allocations = CountScope::at_least();
            }
            if (!STL_ALLOCATES_ITS_OWN) {
                EXPECT_EQ(allocations, 0u);
            }
            EXPECT_TRUE(parser.is_ready());
            // Only a second search can stop at the new delimiter. The error quotes
            // the entire span up to the original one.
            overwrite_held_bytes(parser, 1, "\r\n");
            const auto result = parser.parse();
            ASSERT_FALSE(result.has_value());
            EXPECT_EQ(result.error().code(), ParseErrorCode::INVALID_INTEGER);
            EXPECT_EQ(result.error().message(), "Invalid integer: \r\n" + digits.substr(2));
            EXPECT_EQ(parser.unparsed_data().size(), digits.size() + 3);
        }
    }
}

// 3.3.0 delivers abc and returns the same short lines with whole, two and three feeds.
TEST(BytesAReadDecoded, FirstHoldRetainsTheStatusSearch) {
    for (const bool probe : {false, true}) {
        RespParser parser;
        ASSERT_TRUE(parser.feed("+abc"));
        if (probe) {
            ASSERT_FALSE(parser.has_complete_value());
        } else {
            ASSERT_FALSE(parser.parse().has_value());
        }
        overwrite_held_bytes(parser, 1, "\r\n");
        ASSERT_TRUE(parser.feed("\r\n"));
        if (probe) {
            ASSERT_TRUE(parser.has_complete_value());
        }
        const auto result = parser.parse();
        ASSERT_TRUE(result.has_value());
        EXPECT_EQ(result->as_simple_string().value, "\r\nc");
        EXPECT_TRUE(parser.unparsed_data().empty());
    }
}

// As in 3.3.0 a probe of a split status does not allocate its string. Fail the
// ownership allocation on delivery. Both values must remain available for retry.
TEST(AllocationFailure, SplitStatusThrowsOnDelivery) {
    if (!counter_is_live() || STL_ALLOCATES_ITS_OWN) {
        GTEST_SKIP() << "requires observable allocations without iterator bookkeeping";
    }
    for (bool batch : {false, true}) {
        RespParser        parser;
        const std::string text(23, 'x');
        ASSERT_TRUE(parser.feed("+"));
        ASSERT_FALSE(parser.has_complete_value());
        ASSERT_TRUE(parser.feed(text));
        ASSERT_FALSE(parser.has_complete_value());
        ASSERT_TRUE(parser.feed("\r\n:7\r\n"));
        bool answered = false, threw = false;
        g_throw_at.store(1);
        try {
            answered = parser.has_complete_value();
            if (batch)
                (void) parser.parse_all();
            else
                (void) parser.parse();
        } catch (const std::bad_alloc &) {
            threw = true;
        }
        g_throw_at.store(0);
        ASSERT_TRUE(answered);
        ASSERT_TRUE(threw);
        EXPECT_TRUE(parser.is_ready());
        EXPECT_EQ(parser.unparsed_data().size(), 30u);
        auto values = parser.parse_all();
        ASSERT_EQ(values.size(), 2u);
        EXPECT_EQ(dump(values[0]), "+" + text);
        EXPECT_EQ(dump(values[1]), ":7");
    }
}

// 3.3.0 spends three allocations on *1 split after the header, two whole.
// Start with an unprimed frame stack, excluding construction of the input buffer.
TEST(HeldMemory, FirstHeaderSplitOnAFreshParser) {
    if (!counter_is_live() || STL_ALLOCATES_ITS_OWN) {
        GTEST_SKIP() << "requires observable allocations without iterator bookkeeping";
    }
    for (const bool split : {false, true}) {
        RespParser parser;
        CountScope count(1);
        if (split) {
            ASSERT_TRUE(parser.feed("*1\r\n"));
            const auto partial = parser.parse();
            ASSERT_FALSE(partial.has_value());
            ASSERT_EQ(partial.error().code(), ParseErrorCode::INCOMPLETE_DATA);
        }
        ASSERT_TRUE(parser.feed(split ? "+\r\n" : "*1\r\n+\r\n"));
        const auto result = parser.parse();
        const auto calls  = CountScope::at_least();
        ASSERT_TRUE(result.has_value());
        EXPECT_LE(calls, split ? 3u : 2u);
        EXPECT_EQ(dump(*result), "*1[+,]");
    }
}

// 3.3.0 also returns incomplete after 8193 children. Observe the 8192-slot
// increase on the third child read with exact-reserve libraries.
TEST(HeldMemory, GrowthPastTheByteEstimate) {
    RespParser  parser;
    std::string block;
    for (int i = 0; i < 4096; ++i)
        block += "+\r\n";
    ASSERT_TRUE(parser.feed("*16385\r\n"));
    ASSERT_FALSE(parser.parse().has_value());
    for (int i = 0; i < 2; ++i) {
        ASSERT_TRUE(parser.feed(block));
        const auto part = parser.parse();
        ASSERT_FALSE(part.has_value());
        ASSERT_EQ(part.error().code(), ParseErrorCode::INCOMPLETE_DATA);
    }
    ASSERT_TRUE(parser.feed("+\r\n"));
    using Slots = std::vector<std::unique_ptr<Value>>;
    Slots slots;
    slots.reserve(8192);
    const auto before = slots.capacity();
    slots.reserve(16384);
    const bool exact = before == 8192 && slots.capacity() == 16384;
    const auto live  = counter_is_live();
    CountScope count(16384 * sizeof(Slots::value_type));
    const auto result = parser.parse();
    const auto large  = CountScope::at_least();
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error().code(), ParseErrorCode::INCOMPLETE_DATA);
    if (live && exact && !STL_ALLOCATES_ITS_OWN) {
        EXPECT_EQ(large, 1u);
    }
}

// In 3.3.0 both schedules return 4097 children and use ordinary vector growth
// past 4096. Model that growth with the local library. A resumed vector now
// requests only one more slot at 4096, just as a full two-slot vector owing one does.
TEST(HeldMemory, WholeAndResumedArrayCapacity) {
    for (const std::size_t count : {std::size_t{3}, std::size_t{4097}}) {
        const auto  header = "*" + std::to_string(count) + "\r\n";
        std::string children;
        for (std::size_t i = 0; i < count; ++i)
            children += "+\r\n";
        for (const bool split : {false, true}) {
            RespParser parser;
            if (split) {
                ASSERT_TRUE(parser.feed(header));
                ASSERT_FALSE(parser.parse().has_value());
                if (count == 3) {
                    ASSERT_TRUE(parser.feed("+\r\n+\r\n"));
                    ASSERT_FALSE(parser.parse().has_value());
                    ASSERT_TRUE(parser.feed("+\r\n"));
                } else {
                    ASSERT_TRUE(parser.feed(children));
                }
            } else {
                ASSERT_TRUE(parser.feed(header + children));
            }
            const auto result = parser.parse();
            ASSERT_TRUE(result.has_value());
            const auto &slots = result->as_array().elements;
            EXPECT_EQ(slots.size(), count);
            std::vector<std::unique_ptr<Value>> model;
            model.reserve(split ? count - 1 : std::min(count, MAX_AGGREGATE_RESERVE));
            for (std::size_t i = 0; i < count; ++i) {
                if (split && i == count - 1)
                    model.reserve(count);
                model.push_back(nullptr);
            }
            EXPECT_EQ(slots.capacity(), model.capacity());
        }
    }
}

// In 3.3.0 only the batch faults. Its probe says false on the negative length.
// A target type deduces the member specialization in both versions.
TEST(StateBetweenReads, InvalidLengthAndIncompleteTail) {
    ParseResult<Value> (RespParser::*single)() = &RespParser::parse;
    RespParser parser;
    ASSERT_TRUE(parser.feed("%-7\r\n"));
    EXPECT_TRUE(parser.has_complete_value());
    EXPECT_TRUE(parser.is_ready());
    const auto result = (parser.*single)();
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error().code(), ParseErrorCode::INVALID_LENGTH);
    EXPECT_TRUE(parser.is_ready());
    EXPECT_TRUE(parser.parse_all().empty());
    EXPECT_TRUE(parser.has_error());
    parser.reset();
    ASSERT_TRUE(parser.feed("+\r\n+"));
    auto batch = parser.parse_all();
    ASSERT_EQ(batch.size(), 1u);
    EXPECT_EQ(parser.unparsed_data().size(), 1u);
    EXPECT_EQ(parser.unparsed_data()[0], '+');
}

// A line alone has_complete_value() found the end of is decoded up to that end: the call that hands it out does not
// search it again. A CRLF written into the line between the question and parse() -- which a second search would end
// it at -- is taken as the line's bytes. A status and an error line, whole, cut in two reads and in three (the
// question asked at each, the CRLF written past where the second read's search stopped).
TEST(BytesAReadDecoded, ALineTheQuestionEndedIsNotSearchedAgain) {
    for (const std::string wire : {"+abcdefgh\r\n", "-ERR abcdefgh\r\n"}) {
        for (const std::vector<std::size_t> &cuts : {std::vector<std::size_t>{}, {4}, {4, 7}}) {
            SCOPED_TRACE(wire.substr(0, wire.size() - 2) + " in " + std::to_string(cuts.size() + 1) + " read(s)");
            RespParser  parser;
            std::size_t fed = 0;
            for (const std::size_t cut : cuts) {
                ASSERT_TRUE(parser.feed(std::string_view(wire).substr(fed, cut - fed)));
                fed = cut;
                ASSERT_FALSE(parser.has_complete_value());
            }
            ASSERT_TRUE(parser.feed(std::string_view(wire).substr(fed)));
            ASSERT_TRUE(parser.has_complete_value());
            std::string held = wire;
            overwrite_held_bytes(parser, 7, "\r\n");
            held.replace(7, 2, "\r\n");
            const auto value = parser.parse();
            ASSERT_TRUE(value.has_value()) << "the line was searched again and ended at the written CRLF";
            const std::string line     = held.substr(1, held.size() - 3); // the line as the parser held it
            const Value       expected = wire[0] == '+' ? Value(SimpleString{line}) : Value(SimpleError{line.substr(0, 3), line.substr(4)});
            EXPECT_EQ(dump(*value), dump(expected));
            EXPECT_TRUE(parser.unparsed_data().empty());
            EXPECT_FALSE(parser.has_error());
        }
    }
}

TEST(BytesAReadDecoded, ElementsAreNotDecodedAgain) {
    RespParser parser;
    ASSERT_TRUE(parser.feed("*3\r\n:1\r\n$2\r\nab\r\n"));
    EXPECT_TRUE(parser.parse_all().empty());
    // Invalid type bytes over the two elements built: a decode from the reply's first byte faults on them.
    overwrite_held_bytes(parser, 4, std::string(12, '@'));
    ASSERT_TRUE(parser.feed(":3\r\n"));
    auto values = parser.parse_all();
    ASSERT_FALSE(parser.has_error()) << "the elements the first read built were decoded again";
    ASSERT_EQ(values.size(), 1u);
    EXPECT_EQ(dump(values.front()), "*3[:1,$2:ab,:3,]");
}

// A bulk payload split at every position of its length line, its payload and its CRLF: one value, its bytes
// copied once into the value's own string, and the length line read once.
TEST(BytesAReadDecoded, ABulkSplitAtEveryPositionIsCopiedOnceAndItsLengthReadOnce) {
    const std::string payload = std::string("ERR ") + std::string(196, 'p');
    struct Kind {
        char        type;
        std::string body;
        std::string expected;
    };
    const Kind kinds[] = {
        {type_id::BULK_STRING, payload, "$200:" + payload},
        {type_id::BULK_ERROR, payload, "!ERR|" + payload.substr(4)},
        {type_id::VERBATIM_STRING, "txt:" + payload.substr(4), "=txt:" + payload.substr(4)},
    };
    const bool counting = counter_is_live();
    for (const auto &kind : kinds) {
        const std::string header = std::string(1, kind.type) + std::to_string(kind.body.size()) + "\r\n";
        const std::string wire   = header + kind.body + "\r\n";
        for (std::size_t split = 1; split < wire.size(); ++split) {
            SCOPED_TRACE(std::string(1, kind.type) + " split at " + std::to_string(split));
            RespParser  parser;
            std::size_t copies = 0;
            {
                CountScope scope(150); // the value's string is the only allocation this large
                ASSERT_TRUE(parser.feed(std::string_view(wire).substr(0, split)));
                ASSERT_TRUE(parser.parse_all().empty());
                ASSERT_FALSE(parser.has_error());
                if (split >= header.size()) // the length line is decoded: a second decode of it would read 9
                    overwrite_held_bytes(parser, 1, "9");
                ASSERT_TRUE(parser.feed(std::string_view(wire).substr(split)));
                auto values = parser.parse_all();
                copies      = CountScope::at_least(); // before this case allocates anything of its own
                ASSERT_FALSE(parser.has_error());
                ASSERT_EQ(values.size(), 1u) << "the length line was decoded again";
                EXPECT_EQ(dump(values.front()), kind.expected);
            }
            if (counting) {
                EXPECT_EQ(copies, 1u) << "the payload's bytes are copied once, into the value's string";
            }
        }
    }
}

// ---------------------------------------------------------------------------------------------------------------
// An allocation that fails inside a decode: the exception leaves the parser in a state it could have been in without
// it. The bytes are all still buffered, so the next calls hand out exactly the replies they hold, in order: never
// another value, never a fault, never a reply lost.
// ---------------------------------------------------------------------------------------------------------------

TEST(AllocationFailure, LeavesTheNextCallsTheRepliesTheBytesHold) {
    if (!counter_is_live()) {
        GTEST_SKIP() << "the operator new replacement does not see this binary's allocations (a sanitizer's runtime "
                        "defines operator new): no allocation can be made to fail";
    }
    if (STL_ALLOCATES_ITS_OWN) {
        GTEST_SKIP() << FAILURE_IN_THE_STL;
    }
    // A nested reply, alone and between two others in the same bytes.
    const std::string nested    = "*3\r\n*2\r\n:1\r\n:2\r\n%1\r\n+k\r\n*2\r\n:3\r\n$3\r\nabc\r\n$5\r\nhello\r\n";
    const std::string streams[] = {nested, "+a\r\n" + nested + ":7\r\n"};
    std::size_t       thrown = 0, failed = 0;
    // Per drive: the runs where an allocation failed, and among them a fault, a reply lost, another value.
    std::size_t by_drive[3][4] = {};
    for (const auto &wire : streams) {
        std::vector<std::string> expected;
        {
            RespParser parser;
            ASSERT_TRUE(parser.feed(wire));
            for (const auto &value : parser.parse_all())
                expected.push_back(dump(value));
        }
        for (const Drive drive : {Drive::parse_all, Drive::parse_each, Drive::has_complete_value_then_parse_all}) {
            for (int phase = 0; phase < 2; ++phase) { // the failure in the first call, or in the call that continues
                for (std::size_t split = 1; split < wire.size(); ++split) {
                    for (long n = 1; n <= 24; ++n) { // the n-th allocation of that call fails
                        RespParser               parser;
                        std::vector<std::string> got;
                        bool                     threw = false;
                        auto                     call  = [&](bool arm) {
                            g_throw_at.store(arm ? n : 0, std::memory_order_relaxed);
                            try {
                                if (drive == Drive::parse_each) {
                                    for (auto value = parser.parse(); value.has_value(); value = parser.parse()) {
                                        g_throw_at.store(0, std::memory_order_relaxed);
                                        got.push_back(dump(*value));
                                        g_throw_at.store(arm ? n : 0, std::memory_order_relaxed);
                                    }
                                } else {
                                    if (drive == Drive::has_complete_value_then_parse_all)
                                        (void) parser.has_complete_value();
                                    auto values = parser.parse_all();
                                    g_throw_at.store(0, std::memory_order_relaxed);
                                    for (const auto &value : values)
                                        got.push_back(dump(value));
                                }
                            } catch (const std::bad_alloc &) {
                                threw = true;
                            }
                            g_throw_at.store(0, std::memory_order_relaxed);
                        };
                        ASSERT_TRUE(parser.feed(std::string_view(wire).substr(0, split)));
                        call(phase == 0);
                        call(false); // the same bytes again, as a caller that retries: what the failure kept is read
                        ASSERT_TRUE(parser.feed(std::string_view(wire).substr(split)));
                        call(phase == 1);
                        call(false); // every byte is buffered now, nothing armed
                        if (!threw)
                            continue;
                        ++thrown;
                        auto &counts = by_drive[static_cast<int>(drive)];
                        ++counts[0];
                        if (!parser.has_error() && got == expected)
                            continue;
                        ++counts[parser.has_error() ? 1 : got.size() < expected.size() ? 2 : 3];
                        if (++failed <= 5) {
                            ADD_FAILURE() << drive_name(drive) << ", " << wire.size() << "-byte stream, first read " << split
                                          << " bytes, allocation " << n << " of the " << (phase == 0 ? "first" : "continuing")
                                          << " call failed; then " << (parser.has_error() ? "the parser faulted, " : "") << got.size()
                                          << " value(s), " << expected.size() << " expected"
                                          << (got.size() == expected.size() ? ", not the ones the bytes hold" : "");
                        }
                    }
                }
            }
        }
    }
    for (const Drive drive : {Drive::parse_all, Drive::parse_each, Drive::has_complete_value_then_parse_all}) {
        const auto &counts = by_drive[static_cast<int>(drive)];
        std::printf("[ failures ] %s: %zu runs where an allocation failed; then %zu faulted, %zu lost a reply, %zu handed out "
                    "another value\n",
                    drive_name(drive), counts[0], counts[1], counts[2], counts[3]);
    }
    EXPECT_GT(thrown, 0u) << "no allocation was made to fail: the case proves nothing";
    EXPECT_EQ(failed, 0u);
}

// A faulted parser stays faulted through an exception: a protocol error keeps nothing of the reply, so no handler that
// forgets a partial reply runs on a faulted parser. RESP2, an aggregate an earlier read opened, then a RESP3 type:
// parse_all() faults; the n-th allocation of the next parse_all() then fails.
TEST(AllocationFailure, AFaultedParserStaysFaultedThroughAnException) {
    if (!counter_is_live()) {
        GTEST_SKIP() << "the operator new replacement does not see this binary's allocations (a sanitizer's runtime "
                        "defines operator new): no allocation can be made to fail";
    }
    if (STL_ALLOCATES_ITS_OWN) {
        GTEST_SKIP() << FAILURE_IN_THE_STL;
    }
    ParserConfig resp2;
    resp2.protocol_version = ProtocolVersion::RESP2;
    std::size_t thrown     = 0;
    for (long n = 1; n <= 16; ++n) {
        RespParser parser(resp2);
        ASSERT_TRUE(parser.feed("*2\r\n:1\r\n"));
        ASSERT_TRUE(parser.parse_all().empty());
        ASSERT_TRUE(parser.feed("%1\r\n"));
        ASSERT_TRUE(parser.parse_all().empty());
        ASSERT_TRUE(parser.has_error());
        g_throw_at.store(n, std::memory_order_relaxed);
        try {
            (void) parser.parse_all();
        } catch (const std::bad_alloc &) {
            ++thrown;
        }
        g_throw_at.store(0, std::memory_order_relaxed);
        EXPECT_TRUE(parser.has_error()) << "allocation " << n;
        EXPECT_FALSE(parser.feed(":1\r\n")) << "allocation " << n;
        const auto answer = parser.parse();
        ASSERT_FALSE(answer.has_value());
        EXPECT_EQ(answer.error().message(), "Parser in error state") << "allocation " << n;
    }
    EXPECT_GT(thrown, 0u) << "no allocation was made to fail: the case proves nothing";
}

// What a reply holds between two reads follows the bytes that arrived, not the counts they declared: 64 nested
// aggregates each declaring a million children, with one child each or none, hold a small multiple of their input.
TEST(HeldMemory, FollowsTheBytesThatArrivedNotTheCountsTheyDeclare) {
    if (!counter_is_live()) {
        GTEST_SKIP() << "the operator new replacement does not see this binary's allocations (a sanitizer's runtime "
                        "defines operator new): nothing can be counted";
    }
    const std::pair<const char *, std::string> shapes[] = {
        {"arrays of a million, one element each", "*1000000\r\n:1\r\n"},
        {"maps of half a million, one entry each", "%500000\r\n:1\r\n:1\r\n"},
        {"arrays of a million, no element", "*1000000\r\n"},
    };
    ParserConfig config;
    config.max_nesting_depth = 64;
    for (const auto &[name, level] : shapes) {
        SCOPED_TRACE(name);
        std::string input;
        for (int depth = 0; depth < 64; ++depth)
            input += level;
        RespParser parser(config);
        ASSERT_TRUE(parser.feed(input));
        const std::size_t before = g_live.load(std::memory_order_relaxed);
        ASSERT_TRUE(parser.parse_all().empty());
        ASSERT_FALSE(parser.has_error());
        ASSERT_EQ(parser.state(), State::PARSING_AGGREGATE);
        const std::size_t held = g_live.load(std::memory_order_relaxed) - before;
        std::printf("[ held     ] %s: %zu bytes of input hold %zu bytes\n", name, input.size(), held);
        EXPECT_LE(held, 32 * input.size());
    }
}

// Allocations made to receive an array of `count` integers in the given reads (all of them, or those of at least
// `at_least` bytes), parse_all() after each read; the reply must come out whole.
std::size_t
allocations_to_receive(std::size_t count, const std::vector<std::size_t> &cuts, std::size_t at_least = 1) {
    std::string wire = "*" + std::to_string(count) + "\r\n";
    for (std::size_t i = 0; i < count; ++i)
        wire += ":1\r\n";
    RespParser  parser;
    std::size_t values = 0, from = 0, counted = 0;
    {
        CountScope scope(at_least);
        for (std::size_t cut : cuts) {
            EXPECT_TRUE(parser.feed(std::string_view(wire).substr(from, std::min(cut, wire.size()) - from)));
            values += parser.parse_all().size();
            from = std::min(cut, wire.size());
        }
        counted = CountScope::at_least();
    }
    EXPECT_EQ(from, wire.size());
    EXPECT_EQ(values, 1u);
    return counted;
}

std::vector<std::size_t>
cuts_every(std::size_t bytes, std::size_t total) {
    std::vector<std::size_t> cuts;
    for (std::size_t at = bytes; at < total + bytes; at += bytes)
        cuts.push_back(at);
    return cuts;
}

// A hold moves the children it keeps: an array of 20 000 split after 10 000 children makes no allocation of 10 000
// pointers or more that the array read whole does not make (the vector grown for 10 000 is moved, not copied).
TEST(HeldMemory, AHoldMovesTheChildrenItKeeps) {
    if (!counter_is_live()) {
        GTEST_SKIP() << "the operator new replacement does not see this binary's allocations (a sanitizer's runtime "
                        "defines operator new): nothing can be counted";
    }
    const std::size_t pointers = 10000 * sizeof(std::unique_ptr<Value>);
    const std::size_t whole    = allocations_to_receive(20000, {~std::size_t{0}}, pointers);
    const std::size_t split    = allocations_to_receive(20000, {std::size_t{8} + 4 * 10000, ~std::size_t{0}}, pointers);
    std::printf("[ moves    ] allocations of at least 10 000 pointers: whole %zu, split after 10 000 children %zu\n", whole, split);
    EXPECT_EQ(split, whole);
}

// What a reply costs to receive grows with it: at equal read size, twice the children take at most twice the
// allocations, plus 64, in 1 448-byte reads and one element a read.
TEST(HeldMemory, TwiceTheChildrenTakeAtMostTwiceTheAllocations) {
    if (!counter_is_live()) {
        GTEST_SKIP() << "the operator new replacement does not see this binary's allocations (a sanitizer's runtime "
                        "defines operator new): nothing can be counted";
    }
    for (const std::size_t count : {10000, 20000}) {
        const std::size_t total = 3 + std::to_string(count).size() + 4 * count;
        const std::size_t once  = allocations_to_receive(count, cuts_every(1448, total));
        const std::size_t twice = allocations_to_receive(2 * count, cuts_every(1448, total + 4 * count));
        std::printf("[ moves    ] 1 448-byte reads: %zu children %zu allocations, %zu children %zu\n", count, once, 2 * count, twice);
        EXPECT_LE(twice, 2 * once + 64);
    }
    for (const std::size_t count : {5000, 10000}) {
        std::vector<std::size_t> one_a_read{3 + std::to_string(count).size()};
        std::vector<std::size_t> one_a_read_twice{3 + std::to_string(2 * count).size()};
        for (std::size_t i = 1; i <= count; ++i)
            one_a_read.push_back(one_a_read.front() + 4 * i);
        for (std::size_t i = 1; i <= 2 * count; ++i)
            one_a_read_twice.push_back(one_a_read_twice.front() + 4 * i);
        const std::size_t once  = allocations_to_receive(count, one_a_read);
        const std::size_t twice = allocations_to_receive(2 * count, one_a_read_twice);
        std::printf("[ moves    ] one element a read: %zu children %zu allocations, %zu children %zu\n", count, once, 2 * count, twice);
        EXPECT_LE(twice, 2 * once + 64);
    }
}

// Bytes moved while they wait, InputBuffer driven as the client drives it: each read appended, then every reply the
// buffered bytes complete consumed (parse_all()'s consumption). A move in place keeps the capacity; a growth copies.
struct Moves {
    std::size_t fed = 0, in_place = 0, moved_twice = 0, grown = 0, allocations = 0;
};

Moves
deliver(const std::string &wire, const std::vector<std::size_t> &reply_ends, std::size_t read) {
    InputBuffer               buffer;
    std::vector<std::uint8_t> moves(wire.size(), 0);
    Moves                     count;
    std::size_t               consumed = 0, next = 0;
    CountScope                scope(1);
    while (count.fed < wire.size()) {
        const std::size_t n        = std::min(read, wire.size() - count.fed);
        const auto        before   = buffer.readable_span();
        const std::size_t capacity = buffer.capacity();
        EXPECT_TRUE(buffer.append(std::span<const char>(wire.data() + count.fed, n)));
        if (!before.empty() && buffer.readable_span().data() != before.data()) {
            if (buffer.capacity() == capacity) {
                count.in_place += before.size();
                for (std::size_t i = consumed; i < consumed + before.size(); ++i)
                    count.moved_twice += ++moves[i] > 1;
            } else {
                count.grown += before.size();
            }
        }
        count.fed += n;
        std::size_t upto = consumed;
        while (next < reply_ends.size() && reply_ends[next] <= count.fed)
            upto = reply_ends[next++];
        buffer.consume(upto - consumed);
        consumed = upto;
    }
    count.allocations = CountScope::at_least();
    return count;
}

// A byte that waits for the rest of its reply is moved in place at most once: a slide takes the unread bytes -- the
// incomplete reply's, every complete one consumed -- to the front, and the next one needs the read cursor moved, which
// only that reply's consumption does: until then a read that does not fit grows the storage. A pipeline of 6 000 small
// replies in 1 448-byte reads, and a reply of 200 000 bytes behind a small one in the same reads: no byte moved twice
// in place, the bytes moved in place at most the bytes fed, the pipeline's moves allocate nothing, the large reply's
// growths copy less than twice its size.
TEST(HeldMemory, AWaitingByteIsMovedInPlaceAtMostOnce) {
    std::string              pipeline;
    std::vector<std::size_t> pipeline_ends;
    for (int i = 0; i < 6000; ++i) {
        pipeline += i % 3 ? ":" + std::to_string(i) + "\r\n" : "+OK\r\n";
        pipeline_ends.push_back(pipeline.size());
    }
    const Moves small = deliver(pipeline, pipeline_ends, 1448);
    std::printf("[ moves    ] pipeline: %zu bytes fed, %zu moved in place, %zu by growth, %zu allocations\n", small.fed, small.in_place,
                small.grown, small.allocations);
    EXPECT_EQ(small.moved_twice, 0u);
    EXPECT_GT(small.in_place, 0u) << "the pipeline must make the buffer move its bytes";
    EXPECT_LE(small.in_place, small.fed);
    if (counter_is_live()) {
        EXPECT_EQ(small.allocations, 0u) << "a move in place allocates nothing";
    }

    const std::string large = "+OK\r\n$200000\r\n" + std::string(200000, 'x') + "\r\n";
    const Moves       big   = deliver(large, {5, large.size()}, 1448);
    std::printf("[ moves    ] large reply: %zu bytes fed, %zu moved in place, %zu by growth\n", big.fed, big.in_place, big.grown);
    EXPECT_EQ(big.moved_twice, 0u);
    EXPECT_LE(big.in_place, big.fed);
    EXPECT_LT(big.grown, 2 * large.size());
}

// The storage is decided by the appends only. A 4 MiB bulk in 1 448-byte reads, then 2 000 small replies, then a 20 KB
// bulk in 1 448-byte reads -- through parse(), through parse_all(), and through parse_all() with a compact() after each
// read that gave a value. The call that consumes the 4 MiB reply frees nothing: its storage is still held after it,
// and after ten small reads, each a decision whose measure keeps seven eighths of the last; the need staying low,
// the storage comes down in steps to the default, held after the 2 000 small replies with no more than 1 KiB
// besides, every value destroyed, and after the 20 KB reply at most twice what it needed.
TEST(HeldMemory, ALargeReplysStorageStaysTenReadsThenComesDownInSteps) {
    if (!counter_is_live()) {
        GTEST_SKIP() << "the operator new replacement does not see this binary's allocations (a sanitizer's runtime "
                        "defines operator new): nothing can be counted";
    }
    const std::string large   = "$4194304\r\n" + std::string(4194304, 'x') + "\r\n";
    const std::string twenty  = "$20000\r\n" + std::string(20000, 'y') + "\r\n";
    const char       *modes[] = {"parse()", "parse_all()", "parse_all() then compact()"};
    for (int mode = 0; mode < 3; ++mode) {
        SCOPED_TRACE(modes[mode]);
        const std::size_t before = g_live.load(std::memory_order_relaxed);
        std::size_t       held[5]{};
        {
            RespParser  parser;
            std::size_t values = 0;
            auto        read   = [&](std::string_view bytes) {
                ASSERT_TRUE(parser.feed(bytes));
                if (mode == 0) {
                    for (auto value = parser.parse(); value.has_value(); value = parser.parse())
                        ++values;
                } else {
                    const std::size_t out = parser.parse_all().size();
                    values += out;
                    if (mode == 2 && out != 0)
                        parser.compact();
                }
            };
            for (std::size_t at = 0; at < large.size(); at += 1448)
                read(std::string_view(large).substr(at, 1448));
            held[0] = g_live.load(std::memory_order_relaxed) - before;
            read(":0\r\n");
            held[1] = g_live.load(std::memory_order_relaxed) - before;
            for (int i = 1; i < 10; ++i)
                read(":" + std::to_string(i) + "\r\n");
            held[2] = g_live.load(std::memory_order_relaxed) - before;
            for (int i = 10; i < 2000; ++i)
                read(":" + std::to_string(i) + "\r\n");
            held[3] = g_live.load(std::memory_order_relaxed) - before;
            for (std::size_t at = 0; at < twenty.size(); at += 1448)
                read(std::string_view(twenty).substr(at, 1448));
            held[4] = g_live.load(std::memory_order_relaxed) - before;
            EXPECT_EQ(values, 2002u);
        }
        std::printf("[ held     ] %s: after the 4 MiB reply %zu, the 1st small read %zu, the 10th %zu, 2 000 small %zu, "
                    "the 20 KB reply %zu bytes\n",
                    modes[mode], held[0], held[1], held[2], held[3], held[4]);
        EXPECT_GT(held[0], large.size()) << "the call that consumed the reply freed its storage";
        EXPECT_GT(held[1], large.size()) << "the first read decided on the 4 MiB the buffer held before it";
        EXPECT_GT(held[2], large.size()) << "ten decisions keep a storage grown for one reply";
        EXPECT_LE(held[3], InputBuffer::DEFAULT_CAPACITY + 1024);
        EXPECT_LE(held[4], 2 * (twenty.size() + 1448 + 1) + 1024);
    }
}

// A view of the buffered bytes outlives the call that consumes the last of them: a 600 000-byte bulk fed in 1 448-byte
// reads, the view of the whole reply taken before the call that hands it out -- parse(), parse_all(), and on
// InputBuffer consume(), reset(), extract_bytes() of every byte -- then read whole: the same bytes.
TEST(HeldMemory, AViewOutlivesTheCallThatEmptiesTheBuffer) {
    const std::string reply = "$600000\r\n" + std::string(600000, 'v') + "\r\n";
    for (int mode = 0; mode < 2; ++mode) {
        SCOPED_TRACE(mode == 0 ? "parse()" : "parse_all()");
        RespParser parser;
        for (std::size_t at = 0; at + 1448 < reply.size(); at += 1448) {
            ASSERT_TRUE(parser.feed(std::string_view(reply).substr(at, 1448)));
            ASSERT_FALSE(parser.parse().has_value());
        }
        ASSERT_TRUE(parser.feed(std::string_view(reply).substr(reply.size() - reply.size() % 1448)));
        const auto view = parser.unparsed_data();
        ASSERT_EQ(view.size(), reply.size());
        if (mode == 0) {
            ASSERT_TRUE(parser.parse().has_value());
        } else {
            ASSERT_EQ(parser.parse_all().size(), 1u);
        }
        EXPECT_TRUE(parser.unparsed_data().empty());
        EXPECT_EQ(std::string_view(view.data(), view.size()), reply);
    }
    const char *calls[] = {"consume()", "reset()", "extract_bytes()"};
    for (int call = 0; call < 3; ++call) {
        SCOPED_TRACE(calls[call]);
        InputBuffer buffer;
        for (std::size_t at = 0; at < reply.size(); at += 1448)
            ASSERT_TRUE(buffer.append(std::span<const char>(reply.data() + at, std::min<std::size_t>(1448, reply.size() - at))));
        const auto view = buffer.readable_span();
        ASSERT_GT(buffer.capacity(), InputBuffer::DEFAULT_CAPACITY);
        if (call == 0) {
            buffer.consume(buffer.size());
        } else if (call == 1) {
            buffer.reset();
        } else {
            ASSERT_TRUE(buffer.extract_bytes(buffer.size()).has_value());
        }
        EXPECT_TRUE(buffer.empty());
        EXPECT_EQ(std::string_view(view.data(), view.size()), reply);
    }
}

// The storage InputBuffer decides for a stream, driven as parse_all() drives it: each read appended (the first of
// `first` bytes, the others of `read`), then every reply the buffered bytes complete consumed. Allocations counted
// from the reply `count_from` on; the storage after each reply listed in `points`.
struct Decided {
    std::size_t              allocations = 0;
    std::vector<std::size_t> storage;
};

Decided
decide(const std::string &wire, const std::vector<std::size_t> &reply_ends, std::size_t first, std::size_t read, std::size_t count_from,
       const std::vector<std::size_t> &points) {
    InputBuffer               buffer;
    Decided                   out;
    std::optional<CountScope> scope;
    std::size_t               fed = 0, consumed = 0, next = 0, point = 0;
    out.storage.reserve(points.size());
    while (fed < wire.size()) {
        const std::size_t n = std::min(fed == 0 ? first : read, wire.size() - fed);
        EXPECT_TRUE(buffer.append(std::span<const char>(wire.data() + fed, n)));
        fed += n;
        while (next < reply_ends.size() && reply_ends[next] <= fed) {
            buffer.consume(reply_ends[next] - consumed);
            consumed = reply_ends[next++];
            if (next == count_from)
                scope.emplace(1);
            while (point < points.size() && points[point] == next) {
                out.storage.push_back(buffer.capacity());
                ++point;
            }
        }
    }
    if (scope)
        out.allocations = CountScope::at_least();
    return out;
}

std::string
bulk_of(std::size_t payload) {
    return "$" + std::to_string(payload) + "\r\n" + std::string(payload, 'b') + "\r\n";
}

// A stream of one shape reaches a storage and keeps it: replies of 17 000, 30 000 and 60 000 bytes, in reads of one
// reply's size, or in 1 448-byte reads, the buffer emptied at each reply (each reply fed on its own) or never in
// between (one stream whose first read is half a reply, so that every read ends inside one): from the 100th reply to
// the 300th the buffer allocates nothing (the last of the growths comes at the 51st reply).
TEST(HeldMemory, AStreamOfOneShapeKeepsItsStorage) {
    if (!counter_is_live()) {
        GTEST_SKIP() << "the operator new replacement does not see this binary's allocations (a sanitizer's runtime "
                        "defines operator new): nothing can be counted";
    }
    for (const std::size_t payload : {17000, 30000, 60000}) {
        const std::string reply = bulk_of(payload);
        for (const bool emptied : {true, false}) {
            for (const std::size_t read : {reply.size(), std::size_t{1448}}) {
                SCOPED_TRACE(std::to_string(payload) + (emptied ? " emptied " : " never emptied ") + std::to_string(read));
                std::size_t allocations = 0;
                if (emptied) {
                    InputBuffer buffer;
                    for (int r = 0; r < 300; ++r) {
                        std::optional<CountScope> scope;
                        if (r >= 100)
                            scope.emplace(1);
                        for (std::size_t at = 0; at < reply.size(); at += read)
                            EXPECT_TRUE(buffer.append(std::span<const char>(reply.data() + at, std::min(read, reply.size() - at))));
                        buffer.consume(buffer.size());
                        if (scope)
                            allocations += CountScope::at_least();
                    }
                } else {
                    std::string              wire;
                    std::vector<std::size_t> ends;
                    for (int r = 0; r < 300; ++r) {
                        wire += reply;
                        ends.push_back(wire.size());
                    }
                    wire += "$9"; // the last read ends inside a reply too
                    allocations = decide(wire, ends, reply.size() / 2 + 3, read, 100, {}).allocations;
                }
                std::printf("[ storage  ] %zu-byte replies, %s, %zu-byte reads: %zu allocations from the 100th reply\n", payload,
                            emptied ? "emptied at each" : "never emptied", read, allocations);
                EXPECT_EQ(allocations, 0u);
            }
        }
    }
}

// A storage far above what the stream needs goes: after a 4 MiB reply, 20 000-byte replies or 1 000-byte replies back
// to back in 1 448-byte reads, the buffer never empty. A decision comes at each pass of the storage's tail, and the
// measure keeps seven eighths of itself at each: the storage comes down in steps, and by the 5 000th 20 KB reply and
// the 55 000th 1 KB reply it is at most four times one reply and one read, and then it stays.
TEST(HeldMemory, AStorageFarAboveTheStreamGoesOnAStreamThatNeverEmpties) {
    if (!counter_is_live()) {
        GTEST_SKIP() << "the operator new replacement does not see this binary's allocations (a sanitizer's runtime "
                        "defines operator new): nothing can be counted";
    }
    for (const std::size_t payload : {20000, 1000}) {
        const std::size_t        count = payload == 20000 ? 6000 : 60000, at = payload == 20000 ? 5000 : 55000;
        std::string              wire = bulk_of(4194304);
        std::vector<std::size_t> ends{wire.size()};
        for (std::size_t r = 0; r < count; ++r) {
            wire += bulk_of(payload + r % 7);
            ends.push_back(wire.size());
        }
        wire += "$9";
        const Decided got = decide(wire, ends, 1448, 1448, at + 1, {1, at + 1, count + 1});
        ASSERT_EQ(got.storage.size(), 3u);
        std::printf("[ storage  ] 4 MiB, then %zu-byte replies: storage after the 4 MiB reply %zu, after reply %zu %zu, "
                    "after the last %zu; %zu allocations from reply %zu\n",
                    payload, got.storage[0], at, got.storage[1], got.storage[2], got.allocations, at);
        EXPECT_GT(got.storage[0], std::size_t{4194304});
        const std::size_t bound = 4 * (payload + 6 + 16 + 1448 + 1);
        EXPECT_LE(got.storage[1], std::max(bound, InputBuffer::DEFAULT_CAPACITY));
        EXPECT_LE(got.storage[2], std::max(bound, InputBuffer::DEFAULT_CAPACITY));
        EXPECT_LE(got.allocations, 2u) << "once replaced, the storage stays";
    }
}

// A large reply among small ones finds its storage: a 64 KiB reply after every k small replies of 100 bytes, each reply
// fed on its own (the buffer emptied at each), in 1 448-byte reads or in 65 536-byte reads -- the size the module's
// client hands the parser from a TCP read. Every read into an empty buffer above the default is a decision, and the
// measure keeps seven eighths of itself at each: for k = 1, 3 and 9 the buffer allocates nothing from the 20th period
// to the 220th.
TEST(HeldMemory, ALargeReplyAmongSmallOnesFindsItsStorage) {
    if (!counter_is_live()) {
        GTEST_SKIP() << "the operator new replacement does not see this binary's allocations (a sanitizer's runtime "
                        "defines operator new): nothing can be counted";
    }
    const std::string large = bulk_of(65536), small = bulk_of(93);
    for (const std::size_t k : {1, 3, 9}) {
        for (const std::size_t read : {std::size_t{1448}, std::size_t{65536}}) {
            SCOPED_TRACE("k " + std::to_string(k) + ", reads of " + std::to_string(read));
            InputBuffer buffer;
            std::size_t allocations = 0;
            for (int period = 0; period < 220; ++period) {
                std::optional<CountScope> scope;
                if (period >= 20)
                    scope.emplace(1);
                for (std::size_t r = 0; r <= k; ++r) {
                    const std::string &reply = r == k ? large : small;
                    for (std::size_t at = 0; at < reply.size(); at += read)
                        EXPECT_TRUE(buffer.append(std::span<const char>(reply.data() + at, std::min(read, reply.size() - at))));
                    buffer.consume(buffer.size());
                }
                if (scope)
                    allocations += CountScope::at_least();
            }
            std::printf("[ storage  ] a 64 KiB reply after every %zu small ones, %zu-byte reads: %zu allocations in 200 periods\n", k, read,
                        allocations);
            EXPECT_EQ(allocations, 0u);
        }
    }
}

// A need that stays low gets the default storage back, in steps, and not at once: a 4 MiB reply in 1 448-byte reads,
// then small replies each in its own read (each a decision). After the 10th the storage is still the one the 4 MiB reply
// grew; by the 50th it is the default.
TEST(HeldMemory, ANeedThatStaysLowGetsTheDefaultBackInSteps) {
    const std::string large = bulk_of(4194304);
    InputBuffer       buffer;
    for (std::size_t at = 0; at < large.size(); at += 1448)
        ASSERT_TRUE(buffer.append(std::span<const char>(large.data() + at, std::min<std::size_t>(1448, large.size() - at))));
    buffer.consume(buffer.size());
    const std::size_t grown = buffer.capacity();
    ASSERT_GT(grown, large.size());
    const std::string small = ":12345\r\n";
    std::size_t       steps = 0, at_default = 0;
    std::size_t       storage = grown;
    for (std::size_t i = 1; i <= 50; ++i) {
        ASSERT_TRUE(buffer.append(small));
        buffer.consume(buffer.size());
        if (i == 10) {
            EXPECT_EQ(buffer.capacity(), grown) << "ten decisions keep a storage grown for one reply";
        }
        if (buffer.capacity() != storage) {
            ++steps;
            storage = buffer.capacity();
            if (storage == InputBuffer::DEFAULT_CAPACITY && at_default == 0)
                at_default = i;
        }
    }
    std::printf("[ storage  ] after a 4 MiB reply, small replies: the default at the %zuth, in %zu steps\n", at_default, steps);
    EXPECT_EQ(buffer.capacity(), InputBuffer::DEFAULT_CAPACITY);
    EXPECT_GT(steps, 1u) << "in steps";
}

// The replacement by a smaller storage is an economy: when its allocation fails, the buffer keeps its storage and the
// append goes on in it. A storage grown to eight times the default, emptied, then fed small appends each consumed with
// the next allocation set to fail: the append whose decision replaces it fails that allocation, the storage stays, and
// the bytes are appended all the same. Then a parser whose 1 MiB reply grew its storage, fed small replies with the
// next allocation set to fail: the read whose decision replaces the storage fails it, the storage stays, and that
// read's reply, and every other, is decoded.
TEST(AllocationFailure, AFailedReplacementKeepsTheStorage) {
    if (!counter_is_live()) {
        GTEST_SKIP() << "the operator new replacement does not see this binary's allocations (a sanitizer's runtime "
                        "defines operator new): no allocation can be made to fail";
    }
    {
        InputBuffer buffer;
        ASSERT_TRUE(buffer.append(std::string(4 * InputBuffer::DEFAULT_CAPACITY - 1, 'g'))); // with the free byte: 4 x
        ASSERT_EQ(buffer.capacity(), 8 * InputBuffer::DEFAULT_CAPACITY);
        buffer.consume(buffer.size());
        const std::string bytes  = "+OK\r\n";
        bool              failed = false;
        for (int i = 0; i < 64 && !failed; ++i) {
            g_throw_at.store(1, std::memory_order_relaxed);
            ASSERT_TRUE(buffer.append(bytes));
            failed = g_throw_at.exchange(0, std::memory_order_relaxed) == 0; // the decision tried to replace it
            EXPECT_EQ(buffer.capacity(), 8 * InputBuffer::DEFAULT_CAPACITY);
            EXPECT_EQ(std::string(buffer.readable_span().data(), buffer.size()), bytes);
            buffer.consume(buffer.size());
        }
        EXPECT_TRUE(failed) << "no append decided to replace the storage";
    }
    {
        RespParser parser;
        ASSERT_TRUE(parser.feed(bulk_of(1 << 20)));
        ASSERT_TRUE(parser.parse().has_value());
        int failed = 0;
        for (int i = 0; i < 100; ++i) {
            const std::string reply = ":" + std::to_string(i) + "\r\n";
            g_throw_at.store(1, std::memory_order_relaxed);
            const bool fed  = parser.feed(reply); // a decision that replaces the storage fails its allocation
            const long left = g_throw_at.exchange(0, std::memory_order_relaxed);
            ASSERT_TRUE(fed);
            failed += left == 0;
            const auto value = parser.parse();
            ASSERT_TRUE(value.has_value());
            EXPECT_EQ(dump(*value), ":" + std::to_string(i));
        }
        EXPECT_GT(failed, 0) << "no read replaced the storage";
    }
}

// Bytes a RespParser moves while they wait, read from the outside: before and after every call, where the unparsed
// bytes are; a byte still unparsed whose address changed was moved -- slid to the front or copied by a growth. The
// storage is followed by the live heap bytes (the replies here allocate nothing that outlives a call): where a read
// grew it, it is held against twice (the bytes waiting + the read) + the default, and the bytes waiting, the read and
// the free byte must not have fit in the storage before it; the allocations feed() makes are counted.
struct Moved {
    std::size_t fed = 0, moved = 0, moved_by_a_parse = 0, storage_past_bound = 0, grown_while_fitting = 0, allocations = 0;
};

Moved
drive(const std::vector<std::string> &reads, bool parse_all) {
    RespParser        parser;
    Moved             count;
    const std::size_t start = g_live.load(std::memory_order_relaxed);
    for (const auto &read : reads) {
        const auto        before      = parser.unparsed_data();
        const std::size_t live_before = g_live.load(std::memory_order_relaxed);
        {
            CountScope scope(1);
            EXPECT_TRUE(parser.feed(read));
            count.allocations += CountScope::at_least();
        }
        count.fed += read.size();
        if (!before.empty() && parser.unparsed_data().data() != before.data())
            count.moved += before.size();
        const std::size_t live = g_live.load(std::memory_order_relaxed);
        if (live > live_before) {
            const std::size_t storage = live - start + InputBuffer::DEFAULT_CAPACITY;
            const std::size_t bound   = 2 * (before.size() + read.size()) + InputBuffer::DEFAULT_CAPACITY;
            count.storage_past_bound  = std::max(count.storage_past_bound, storage > bound ? storage - bound : 0);
            count.grown_while_fitting += before.size() + read.size() + 1 <= live_before - start + InputBuffer::DEFAULT_CAPACITY;
        }
        const auto held = parser.unparsed_data();
        if (parse_all) {
            (void) parser.parse_all();
        } else {
            (void) parser.parse();
        }
        const std::size_t consumed = held.size() - parser.unparsed_data().size();
        const auto        after    = parser.unparsed_data();
        if (!after.empty() && after.data() != held.data() + consumed) {
            count.moved += after.size();
            count.moved_by_a_parse += after.size();
        }
    }
    return count;
}

// A waiting byte is moved a bounded number of times when the parser is driven as the module's client drives it, one
// read then parse_all(): what is left is an incomplete reply, taken back to the start once at most, and a growth leaves
// as much room behind the bytes it copied as it copied, so the bytes moved stay under twice the bytes fed. No parse() or
// parse_all() moves a byte; a read that fits in the storage with the bytes waiting never grows it, and what a read
// grows stays under twice (the bytes waiting + the read) + the default. Driven one parse() a read, complete replies stay
// buffered and every read that does not fit behind them takes them all back to the start: what they cost is printed,
// with no bound, and the storage stays the default for a consumer that keeps about 16 KiB buffered -- no allocation.
// The shapes: a backlog of 16 100 bytes of small replies in one read with a 100 000-byte bulk behind it in 7-byte reads;
// that consumer, one reply in and one out a read; 300 bulks of 1 to 40 000 bytes in reads of 1 to 2 048 (seeded).
TEST(HeldMemory, AWaitingByteIsMovedABoundedNumberOfTimes) {
    std::string backlog;
    while (backlog.size() < 16100)
        backlog += ":1234\r\n";
    const std::string        bulk = "$100000\r\n" + std::string(100000, 'z') + "\r\n";
    std::vector<std::string> sevens{backlog};
    for (std::size_t at = 0; at < bulk.size(); at += 7)
        sevens.push_back(bulk.substr(at, 7));
    std::vector<std::string> steady{backlog.substr(0, 16384 - 7 - 8 - (16384 - 7 - 8) % 7)};
    for (int i = 0; i < 20000; ++i)
        steady.push_back(":1234\r\n");
    std::vector<std::string> bulks;
    {
        std::mt19937 rng(20261217);
        std::string  wire;
        for (int i = 0; i < 300; ++i)
            wire += bulk_of(std::uniform_int_distribution<std::size_t>(1, 40000)(rng));
        for (std::size_t at = 0; at < wire.size();) {
            const std::size_t n = std::min(std::uniform_int_distribution<std::size_t>(1, 2048)(rng), wire.size() - at);
            bulks.push_back(wire.substr(at, n));
            at += n;
        }
    }
    struct Run {
        const char *name;
        bool        parse_all;
        Moved       count;
    };
    const Run runs[] = {
        {"backlog and a bulk, parse_all() a read", true, drive(sevens, true)},
        {"a consumer keeping 16 KiB, parse_all() a read", true, drive(steady, true)},
        {"300 bulks, parse_all() a read", true, drive(bulks, true)},
        {"backlog and a bulk, one parse() a read", false, drive(sevens, false)},
        {"a consumer keeping 16 KiB, one parse() a read", false, drive(steady, false)},
    };
    for (const auto &[name, parse_all, count] : runs) {
        std::printf("[ moves    ] %s: %zu bytes fed, %zu moved (%.2f x), %zu allocations%s\n", name, count.fed, count.moved,
                    double(count.moved) / double(count.fed), count.allocations, counter_is_live() ? "" : " (storage not counted)");
        if (parse_all) {
            EXPECT_LE(count.moved, 2 * count.fed) << name;
        }
        EXPECT_EQ(count.moved_by_a_parse, 0u) << name;
        if (counter_is_live()) {
            EXPECT_EQ(count.storage_past_bound, 0u) << name;
            EXPECT_EQ(count.grown_while_fitting, 0u) << name << ": a read that fit in the storage grew it";
        }
    }
    if (counter_is_live()) {
        EXPECT_EQ(runs[4].count.allocations, 0u) << runs[4].name << ": the storage is the default from the first read on";
    }
}

// What a kept frame does with the vector of children it takes: a reserve more than twice what it holds is replaced by
// one for what arrived, one at most twice is moved as it is. 30 children of a *61 (61 > 60) are held in less memory
// than 30 of a *60 (60 = 2 x 30, kept).
TEST(HeldMemory, AReserveMoreThanTwiceWhatItHoldsIsReplaced) {
    if (!counter_is_live()) {
        GTEST_SKIP() << "the operator new replacement does not see this binary's allocations (a sanitizer's runtime "
                        "defines operator new): nothing can be counted";
    }
    auto held = [](std::size_t declared) {
        std::string input = "*" + std::to_string(declared) + "\r\n";
        for (int i = 0; i < 30; ++i)
            input += ":1\r\n";
        RespParser parser;
        EXPECT_TRUE(parser.feed(input));
        const std::size_t before = g_live.load(std::memory_order_relaxed);
        EXPECT_TRUE(parser.parse_all().empty());
        return g_live.load(std::memory_order_relaxed) - before;
    };
    const std::size_t replaced = held(61), kept = held(60);
    std::printf("[ held     ] 30 children of *61 hold %zu bytes, of *60 %zu\n", replaced, kept);
    EXPECT_LT(replaced, kept);
}

/// The children an aggregate value holds room for, and holds.
std::pair<std::size_t, std::size_t>
children_room(const Value &value) {
    if (value.is_map())
        return {value.as_map().entries.capacity(), value.as_map().entries.size()};
    if (value.is_array())
        return {value.as_array().elements.capacity(), value.as_array().elements.size()};
    if (value.is_attribute())
        return {value.as_attribute().data.entries.capacity(), value.as_attribute().data.entries.size()};
    return {0, 0};
}

/// The allocations one reply makes through the given reads, parse_all() after each; the value it gives, through `out`.
std::size_t
allocations_of_reply(RespParser &parser, const std::vector<std::string> &reads, std::optional<Value> &out) {
    std::vector<Value> values;
    values.reserve(2); // allocated before the count starts: the count is the parser's alone
    std::size_t counted = 0;
    {
        CountScope scope(1);
        for (const auto &read : reads) {
            EXPECT_TRUE(parser.feed(read));
            for (auto &value : parser.parse_all())
                values.push_back(std::move(value));
        }
        counted = CountScope::at_least();
    }
    EXPECT_FALSE(parser.has_error());
    EXPECT_EQ(values.size(), 1u);
    if (!values.empty())
        out.emplace(std::move(values.front()));
    return counted;
}

// A separate case covers a fresh parser. Here the last 100 of 200 calls measure warmed storage.
// Each split below can reserve once for the second read. With one child per read, growth is geometric
// until the remaining count is smaller than the current size.
TEST(HeldMemory, WarmedHeaderSplitCostsAtMostOneExtraBlock) {
    if (!counter_is_live()) {
        GTEST_SKIP() << "the operator new replacement does not see this binary's allocations (a sanitizer's runtime "
                        "defines operator new): nothing can be counted";
    }
    if (STL_ALLOCATES_ITS_OWN) {
        GTEST_SKIP() << COUNT_OF_THE_STL;
    }
    struct Shape {
        std::string              name;
        std::size_t              count;
        std::string              header;
        std::vector<std::string> children; ///< the wire of each child, a map's keys and values each one
    };
    std::vector<Shape> shapes;
    for (const bool bulks : {false, true}) {
        auto child = [bulks](std::size_t i) {
            return bulks ? "$8\r\nvalue" + std::to_string(100 + i % 900) + "\r\n" : ":" + std::to_string(i) + "\r\n";
        };
        for (const std::size_t count : {3, 20, 100, 1000}) {
            Shape shape{"*" + std::to_string(count) + (bulks ? " of bulks" : " of integers"), count, "*" + std::to_string(count) + "\r\n", {}};
            for (std::size_t i = 0; i < count; ++i)
                shape.children.push_back(child(i));
            shapes.push_back(std::move(shape));
        }
        for (const char type : {type_id::MAP, type_id::ATTRIBUTE}) {
            Shape map{std::string(1, type) + (bulks ? "4 of keys and bulks" : "4 of keys and integers"), 4, std::string(1, type) + "4\r\n", {}};
            for (std::size_t i = 0; i < 4; ++i) {
                map.children.push_back("+k" + std::to_string(i) + "\r\n");
                map.children.push_back(child(i));
            }
            if (type == type_id::ATTRIBUTE)
                map.children.push_back("+decorated\r\n");
            shapes.push_back(std::move(map));
        }
    }
    for (const auto &shape : shapes) {
        SCOPED_TRACE(shape.name);
        std::string all;
        for (const auto &child : shape.children)
            all += child;
        const std::vector<std::string> whole{shape.header + all}, split{shape.header, all};
        std::vector<std::string>       one_a_read{shape.header};
        one_a_read.insert(one_a_read.end(), shape.children.begin(), shape.children.end());
        std::size_t                     most[3]{}, room[3]{};
        const std::vector<std::string> *ways[3] = {&whole, &split, &one_a_read};
        for (int way = 0; way < 3; ++way) {
            RespParser parser;
            for (int reply = 0; reply < 200; ++reply) {
                std::optional<Value> value;
                const std::size_t    allocations = allocations_of_reply(parser, *ways[way], value);
                ASSERT_TRUE(value.has_value());
                if (reply >= 100) {
                    most[way] = std::max(most[way], allocations);
                    room[way] = std::max(room[way], children_room(*value).first);
                }
            }
        }
        std::printf("[ allocs   ] %-22s whole %4zu, header then children %4zu, children one a read %4zu allocations; room for %zu, "
                    "%zu, %zu children\n",
                    shape.name.c_str(), most[0], most[1], most[2], room[0], room[1], room[2]);
        EXPECT_LE(most[1], most[0] + 1) << "the read after the header grew the children's vector";
        std::size_t bits = 0;
        for (std::size_t n = shape.count; n != 0; n >>= 1)
            ++bits;
        EXPECT_LE(most[2], most[0] + 2 + bits) << "children one a read: too many vector allocations";
        for (int way = 1; way < 3; ++way) {
            EXPECT_LE(room[way], shape.count) << "room past the declared count";
        }
    }
}

// The first reserve after a header alone estimates how many more children can fit in the
// remaining bytes. This request is capped at MAX_AGGREGATE_RESERVE. Later requests can
// exceed the estimate when doubling a full vector.
TEST(HeldMemory, AResumedAggregateReservesForTheBytesThatArrivedNotForItsCount) {
    if (!counter_is_live()) {
        GTEST_SKIP() << "the operator new replacement does not see this binary's allocations (a sanitizer's runtime "
                        "defines operator new): nothing can be counted";
    }
    if (STL_ALLOCATES_ITS_OWN) {
        GTEST_SKIP() << COUNT_OF_THE_STL;
    }
    const std::string bulk = bulk_of(30000);
    struct Read {
        const char *name;
        std::string header, read;
        std::size_t children, after_first, payload; ///< after_first: the bytes after the first child (a map: entry)
        bool        entries = false;                ///< a map's: room per entry, two children of three bytes at least
    };
    const Read reads[] = {
        {"a million declared, one child", "*1000000\r\n", ":1\r\n", 1, 0, 0},
        {"a thousand declared, five children", "*1000\r\n", ":1\r\n:2\r\n:3\r\n:4\r\n:5\r\n", 5, 16, 0},
        {"a hundred thousand declared, one child then a 30 000-byte bulk", "*100000\r\n", "+\r\n" + bulk, 2, bulk.size(), 30000},
        {"a map of 500 declared, five entries", "%500\r\n", "+k\r\n:1\r\n+k\r\n:2\r\n+k\r\n:3\r\n+k\r\n:4\r\n+k\r\n:5\r\n", 10, 32, 0, true},
    };
    for (const auto &r : reads) {
        SCOPED_TRACE(r.name);
        RespParser parser;
        ASSERT_TRUE(parser.feed(r.header));
        ASSERT_TRUE(parser.parse_all().empty());
        ASSERT_TRUE(parser.feed(r.read));
        const std::size_t before      = g_live.load(std::memory_order_relaxed);
        std::size_t       allocations = 0;
        {
            CountScope scope(1);
            ASSERT_TRUE(parser.parse_all().empty());
            allocations = CountScope::at_least();
        }
        const std::size_t held = g_live.load(std::memory_order_relaxed) - before;
        ASSERT_EQ(parser.state(), State::PARSING_AGGREGATE);
        std::size_t payload = 0; // what this standard library allocates for a string of the payload's bytes
        if (r.payload != 0) {
            const std::size_t          live = g_live.load(std::memory_order_relaxed);
            std::optional<std::string> copy(std::in_place, std::string_view(bulk).substr(bulk.size() - 2 - r.payload, r.payload));
            payload = g_live.load(std::memory_order_relaxed) - live;
        }
        const std::size_t room = std::min(1 + r.after_first / (r.entries ? 6 : 3), MAX_AGGREGATE_RESERVE);
        std::size_t       room_bytes; // what this standard library allocates for that room (MSVC adds to a large block)
        {
            const std::size_t                                                      live = g_live.load(std::memory_order_relaxed);
            std::vector<std::unique_ptr<Value>>                                    children;
            std::vector<std::pair<std::unique_ptr<Value>, std::unique_ptr<Value>>> pairs;
            if (r.entries) {
                pairs.reserve(room);
            } else {
                children.reserve(room);
            }
            room_bytes = g_live.load(std::memory_order_relaxed) - live;
        }
        const std::size_t bound = r.children * sizeof(Value) + payload + room_bytes;
        std::printf("[ held     ] %s: %zu bytes held after the read (at most %zu), %zu allocations\n", r.name, held, bound, allocations);
        EXPECT_LE(held, bound);
        EXPECT_LE(allocations, r.children + (r.payload ? 1 : 0) + 1) << "the children's room in one block";
    }
}

// ---------------------------------------------------------------------------------------------------------------
// The contract between reads.
// ---------------------------------------------------------------------------------------------------------------

TEST(RepliesInOrder, SeveralRepliesInOneReadAndOneLeftIncomplete) {
    RespParser parser;
    ASSERT_TRUE(parser.feed("+a\r\n:1\r\n*2\r\n:1\r\n"));
    auto first = parser.parse_all();
    ASSERT_EQ(first.size(), 2u);
    EXPECT_EQ(dump(first[0]), "+a");
    EXPECT_EQ(dump(first[1]), ":1");
    ASSERT_TRUE(parser.feed(":2\r\n"));
    auto second = parser.parse_all();
    ASSERT_EQ(second.size(), 1u);
    EXPECT_EQ(dump(second[0]), "*2[:1,:2,]");
}

TEST(RepliesInOrder, AResumedReplyThenAWholeOneThenAPartialOneInTheSameRead) {
    RespParser parser;
    ASSERT_TRUE(parser.feed("*3\r\n:1\r\n"));
    EXPECT_TRUE(parser.parse_all().empty());
    ASSERT_TRUE(parser.feed(":2\r\n:3\r\n+next\r\n$5\r\nab"));
    auto second = parser.parse_all();
    ASSERT_EQ(second.size(), 2u) << "the reply after the resumed one, whole in the same read, is delivered with it";
    EXPECT_EQ(dump(second[0]), "*3[:1,:2,:3,]");
    EXPECT_EQ(dump(second[1]), "+next");
    ASSERT_TRUE(parser.feed("cde\r\n"));
    auto third = parser.parse_all();
    ASSERT_EQ(third.size(), 1u);
    EXPECT_EQ(dump(third[0]), "$5:abcde");
}

TEST(RepliesInOrder, ResetForgetsAPartialReply) {
    for (const std::string_view partial :
         {std::string_view("*3\r\n:1\r\n"), std::string_view("%2\r\n+k\r\n"), std::string_view("$10\r\nabc"), std::string_view("+abc"),
          std::string_view("*2\r\n*2\r\n:1\r\n$4\r\nab")}) {
        SCOPED_TRACE(partial);
        RespParser parser;
        ASSERT_TRUE(parser.feed(partial));
        EXPECT_TRUE(parser.parse_all().empty());
        parser.reset();
        EXPECT_TRUE(parser.unparsed_data().empty());
        EXPECT_EQ(parser.state(), State::READY);
        // The next reply arrives in two reads too: what it opens must be all the parser holds.
        ASSERT_TRUE(parser.feed("*2\r\n:9\r\n"));
        EXPECT_TRUE(parser.parse_all().empty());
        ASSERT_TRUE(parser.feed(":8\r\n"));
        auto values = parser.parse_all();
        ASSERT_FALSE(parser.has_error());
        ASSERT_EQ(values.size(), 1u);
        EXPECT_EQ(dump(values.front()), "*2[:9,:8,]");
    }
}

// A standalone probe retains the end, and for a valid integer its number. Compare a direct
// decode with probes repeated at every cut, including the edge of the signed range.
TEST(StateBetweenReads, TheQuestionOnALineAloneAnswersAsTheDecodeAlone) {
    const std::string lines[] = {
        "+OK\r\n",
        "+\r\n",
        "-ERR wrong type\r\n",
        ":0\r\n",
        ":-12\r\n",
        ":+7\r\n",
        ":999999999999999999\r\n",
        ":-999999999999999999\r\n",
        ":9223372036854775807\r\n",
        ":-9223372036854775808\r\n",
        ":9223372036854775808\r\n",
        ":9999999999999999999\r\n",
        ":-9999999999999999999\r\n",
        ":\r\n",
        ":-\r\n",
        ":+\r\n",
        ":12a\r\n",
        ":1 2\r\n"
    };
    for (const auto &wire : lines) {
        SCOPED_TRACE(wire);
        RespParser alone;
        ASSERT_TRUE(alone.feed(wire));
        const auto expected = alone.parse();
        for (std::size_t first = 1; first <= wire.size(); ++first) {
            for (std::size_t second = first; second <= wire.size(); ++second) {
                SCOPED_TRACE(std::to_string(first) + " then " + std::to_string(second) + " bytes");
                RespParser  asked;
                std::size_t fed = 0;
                for (const std::size_t to : {first, second, wire.size()}) {
                    if (to == fed)
                        continue;
                    ASSERT_TRUE(asked.feed(std::string_view(wire).substr(fed, to - fed)));
                    fed = to;
                    if (fed < wire.size()) {
                        EXPECT_FALSE(asked.has_complete_value());
                        EXPECT_EQ(asked.state(), State::PARSING_SIMPLE);
                    }
                }
                EXPECT_TRUE(asked.has_complete_value());
                EXPECT_EQ(asked.state(), expected.has_value() ? State::COMPLETE : State::READY);
                EXPECT_EQ(asked.is_complete(), expected.has_value());
                EXPECT_TRUE(asked.has_complete_value()) << "asked twice";
                const auto got = asked.parse();
                ASSERT_EQ(got.has_value(), expected.has_value());
                if (got.has_value()) {
                    EXPECT_EQ(dump(*got), dump(*expected));
                } else {
                    EXPECT_EQ(got.error().code(), expected.error().code());
                    EXPECT_EQ(got.error().message(), expected.error().message());
                }
                EXPECT_EQ(asked.state(), State::READY);
                EXPECT_EQ(asked.unparsed_data().size(), alone.unparsed_data().size());
                EXPECT_FALSE(asked.has_error());
            }
        }
    }
}

TEST(StateBetweenReads, SaysWhatTheNextByteContinues) {
    struct Case {
        std::string_view bytes;
        State            state;
    };
    const Case cases[] = {
        {"", State::READY},
        {"+OK", State::PARSING_SIMPLE},
        {"#", State::PARSING_SIMPLE},
        {"$5", State::PARSING_LENGTH},
        {"$5\r\nhel", State::PARSING_BULK},
        {"$5\r\nhello", State::PARSING_BULK},
        {"*2", State::PARSING_LENGTH},
        {"*2\r\n:1\r\n", State::PARSING_AGGREGATE},
        {"*2\r\n:1\r\n:2", State::PARSING_SIMPLE},
        {"%1\r\n+k\r\n$3\r\nab", State::PARSING_BULK},
        {"*1\r\n~2", State::PARSING_LENGTH},
        {"!5", State::PARSING_LENGTH},
        {"=9", State::PARSING_LENGTH},
        {"%1", State::PARSING_LENGTH},
        {"|1", State::PARSING_LENGTH},
        {">2", State::PARSING_LENGTH},
        {"*2\r\n:1\r\n!5", State::PARSING_LENGTH},
        {"*2\r\n:1\r\n=9", State::PARSING_LENGTH},
        {"*2\r\n:1\r\n%1", State::PARSING_LENGTH},
        {"*2\r\n:1\r\n|1", State::PARSING_LENGTH},
        {"*2\r\n:1\r\n>2", State::PARSING_LENGTH},
        {"*2\r\n:1\r\n$3", State::PARSING_LENGTH},
    };
    for (const auto &c : cases) {
        SCOPED_TRACE(c.bytes);
        RespParser parser;
        ASSERT_TRUE(parser.feed(c.bytes));
        EXPECT_TRUE(parser.parse_all().empty());
        EXPECT_EQ(parser.state(), c.state);
        EXPECT_EQ(parser.is_parsing(), c.state != State::READY);
        EXPECT_EQ(parser.is_ready(), c.state == State::READY);
        EXPECT_FALSE(parser.is_complete());
        const auto held = parser.unparsed_data();
        EXPECT_EQ(std::string_view(held.data(), held.size()), c.bytes) << "the partial reply's bytes are held, once";
    }
}

// has_complete_value() moves, frees and writes no buffered byte: a view unparsed_data() gave stays valid across it, and
// unparsed_data() shows every buffered byte. A reply -- a value, a malformed line, two replies, an aggregate -- fed
// alone after a value parse_all() handed out, and one that ends at the last bytes of the 16 KiB storage behind a
// value parse() handed out: asked three times, the answer is true, the view and its bytes are unchanged, and the next
// parse() gives what the reply read whole gives.
TEST(StateBetweenReads, HasCompleteValueMovesNoByte) {
    for (const std::string reply : {":12345\r\n", ":12ab\r\n", "+OK\r\n:1\r\n", "*1\r\n:1\r\n"}) {
        RespParser whole;
        ASSERT_TRUE(whole.feed(reply));
        const auto expected = whole.parse();
        for (std::size_t short_of_the_end = 0; short_of_the_end <= 5; ++short_of_the_end) {
            SCOPED_TRACE(reply + " " + std::to_string(short_of_the_end));
            RespParser parser;
            if (short_of_the_end == 5) { // fed alone, after a value parse_all() handed out
                ASSERT_TRUE(parser.feed("+" + std::string(16377, 'a') + "\r\n"));
                ASSERT_EQ(parser.parse_all().size(), 1u);
                ASSERT_TRUE(parser.feed(reply));
            } else { // in one read with a value before it, ending `short_of_the_end` bytes before the storage's last byte
                const std::size_t filler = 16384 - 1 - short_of_the_end - reply.size();
                ASSERT_TRUE(parser.feed("+" + std::string(filler - 3, 'a') + "\r\n" + reply));
                ASSERT_TRUE(parser.parse().has_value());
            }
            const auto view = parser.unparsed_data();
            ASSERT_EQ(std::string_view(view.data(), view.size()), reply) << "every buffered byte, one run";
            for (int asked = 1; asked <= 3; ++asked)
                EXPECT_TRUE(parser.has_complete_value()) << "asked " << asked << " times";
            EXPECT_EQ(parser.unparsed_data().data(), view.data()) << "the question moved the bytes";
            EXPECT_EQ(std::string_view(view.data(), view.size()), reply) << "the view's bytes after the question";
            const auto got = parser.parse();
            ASSERT_EQ(got.has_value(), expected.has_value());
            if (expected.has_value()) {
                EXPECT_EQ(dump(*got), dump(*expected));
            } else {
                EXPECT_EQ(got.error().code(), expected.error().code());
            }
        }
    }
}

// parse_all() moves no byte: what it leaves -- here an incomplete reply behind the value it hands out, its bytes off
// the front of the storage since a parse() handed out a first value -- stays where it was.
TEST(StateBetweenReads, ParseAllMovesNoByte) {
    RespParser parser;
    ASSERT_TRUE(parser.feed("+first\r\n:1\r\n*2\r\n:1\r\n"));
    ASSERT_TRUE(parser.parse().has_value()); // the first unparsed byte is now off the front
    const auto held   = parser.unparsed_data();
    const auto values = parser.parse_all();
    ASSERT_EQ(values.size(), 1u);
    EXPECT_EQ(dump(values.front()), ":1");
    const auto left = parser.unparsed_data();
    EXPECT_EQ(left.data(), held.data() + 4) << "parse_all() moved the bytes it left";
    EXPECT_EQ(std::string_view(left.data(), left.size()), "*2\r\n:1\r\n");
}

// A reply held between reads is continued after the buffer moved its bytes. Each reply starts behind a value that
// fills the 16 KiB storage to its last free byte, is split at every byte, and the read that brings the rest -- which
// the storage's tail cannot take -- moves the held bytes to the front, or grows the storage for the large one: the
// value or the error is the reply read whole's, through parse_all() and through has_complete_value() then parse().
TEST(StateBetweenReads, AReplyHeldAcrossTheBuffersMoveIsContinued) {
    const std::string replies[] = {
        "*3\r\n:1\r\n$5\r\nhello\r\n%1\r\n+k\r\n:2\r\n",
        "$20\r\nxxxxxxxxxxxxxxxxxxxx\r\n",
        "+" + std::string(300, 'l') + "\r\n",
        "|1\r\n+a\r\n+b\r\n*2\r\n#t\r\n_\r\n",
        ">2\r\n=8\r\ntxt:abcd\r\n!3\r\nERR\r\n",
        "*2\r\n:1\r\n:x\r\n",
        "$3\r\nabcXX",
        "*2\r\n$30000\r\n" + std::string(30000, 'b') + "\r\n:7\r\n",
    };
    std::size_t cases = 0;
    for (const auto &reply : replies) {
        RespParser whole;
        ASSERT_TRUE(whole.feed(reply));
        const auto expected = whole.parse();
        for (std::size_t split = 1; split < reply.size(); split += reply.size() > 1000 ? 997 : 1) {
            for (const bool ask : {false, true}) {
                SCOPED_TRACE(reply.substr(0, 40) + " split " + std::to_string(split) + (ask ? " asked" : ""));
                const std::size_t first  = std::min<std::size_t>(split, 16000);
                const std::size_t filler = 16383 - first; // the first read ends at the storage's last free byte
                RespParser        parser;
                ASSERT_TRUE(parser.feed("+" + std::string(filler - 3, 'f') + "\r\n" + reply.substr(0, first)));
                ASSERT_EQ(parser.parse_all().size(), 1u);
                const auto held = parser.unparsed_data();
                ASSERT_TRUE(parser.feed(std::string_view(reply).substr(first)));
                ASSERT_NE(parser.unparsed_data().data(), held.data()) << "the held bytes must have moved";
                ++cases;
                if (ask) {
                    EXPECT_TRUE(parser.has_complete_value());
                }
                if (expected.has_value()) {
                    const auto got = ask ? parser.parse() : ParseResult<Value>(make_parse_error(ParseErrorCode::PROTOCOL_ERROR));
                    if (ask) {
                        ASSERT_TRUE(got.has_value());
                        EXPECT_EQ(dump(*got), dump(*expected));
                    } else {
                        auto values = parser.parse_all();
                        ASSERT_EQ(values.size(), 1u);
                        EXPECT_EQ(dump(values.front()), dump(*expected));
                    }
                } else {
                    const auto got = parser.parse();
                    ASSERT_FALSE(got.has_value());
                    EXPECT_EQ(got.error().code(), expected.error().code());
                }
            }
        }
    }
    std::printf("[ moves    ] %zu replies held across the buffer's move\n", cases);
}

static_assert(std::is_nothrow_move_constructible_v<RespParser> && std::is_nothrow_move_assignable_v<RespParser>,
              "a RespParser moves without throwing, as in 3.3.0");
static_assert(std::is_nothrow_move_constructible_v<std::optional<Value>> && std::is_nothrow_move_assignable_v<std::optional<Value>>
                  && std::is_nothrow_move_constructible_v<std::optional<ParseError>>
                  && std::is_nothrow_move_assignable_v<std::optional<ParseError>>,
              "what a RespParser holds moves without throwing: its moves are noexcept by what they move, not by declaration");

/// How a parser stands: its state, the bytes it holds, whether it is faulted.
std::string
standing(const RespParser &parser) {
    return "state " + std::to_string(static_cast<int>(parser.state())) + (parser.has_error() ? ", faulted, " : ", ")
           + std::to_string(parser.unparsed_data().size()) + " bytes buffered";
}

/// What parse() hands out, call after call, until it asks for more bytes or returns an error -- each value written
/// out whole, an error by its code and message -- then how the parser stands.
std::vector<std::string>
handed_out(RespParser &parser) {
    std::vector<std::string> out;
    for (int call = 0; call < 16; ++call) {
        const auto result = parser.parse();
        if (result.has_value()) {
            out.push_back(dump(*result));
            continue;
        }
        out.push_back(result.error().code() == ParseErrorCode::INCOMPLETE_DATA
                          ? std::string("incomplete")
                          : "error " + std::to_string(static_cast<int>(result.error().code())) + " " + std::string(result.error().message()));
        break;
    }
    out.push_back(standing(parser));
    return out;
}

// A moved parser: the target continues the reply the source held, and the source is a new parser of the same
// configuration. For each state a reply leaves between reads -- an aggregate, an entry's key waiting for its value, a
// bulk, a line not ended, a value or a protocol error has_complete_value() found, a fault -- under RESP3 and under RESP2,
// moved by construction, by assignment over a parser holding a reply of its own under the other protocol, and onto
// itself: the target is fed the rest of the reply and a map, and gives what a twin that was never moved gives -- with
// the bytes the source decoded or searched overwritten in both by bytes that change the answer of a decode that reads
// them again, so the target continues the reply as the source would have. The source stands as a new parser and gives, fed two reads whose
// first ends inside a reply, what a new parser gives.
TEST(StateBetweenReads, AMovedParsersTargetContinuesTheReplyAndItsSourceStartsAnew) {
    struct Held {
        const char      *name;
        std::string_view first;   ///< the read that leaves the reply held
        bool             asked;   ///< has_complete_value() after it, instead of parse_all()
        std::string_view rest;    ///< the rest of the reply
        bool             resp3;   ///< the first read holds a RESP3 type: under RESP3 only
        State            state;   ///< where the first read leaves the reply
        std::size_t      at;      ///< where the bytes a decode must not read again are overwritten
        std::string_view written; ///< with what
    };
    const Held held[] = {
        {"an aggregate", "*3\r\n:1\r\n:2\r\n", false, ":3\r\n", false, State::PARSING_AGGREGATE, 4, "@@@@@@@@"},
        {"an entry's key waiting for its value", "*2\r\n%2\r\n+a\r\n:1\r\n+b\r\n", false, ":2\r\n:3\r\n", true, State::PARSING_AGGREGATE, 8,
         "@@@@@@@@@@@@"},
        {"a bulk", "*2\r\n$10\r\nabc", false, "defghij\r\n:4\r\n", false, State::PARSING_BULK, 5, "9"},
        {"a line not ended", "+OK partial", false, " line\r\n", false, State::PARSING_SIMPLE, 3, "\r\n"},
        {"a value has_complete_value() decoded", "*2\r\n:1\r\n:2\r\n+next\r\n", true, "", false, State::COMPLETE, 4, "@@@@@@@@"},
        {"a protocol error has_complete_value() found", "*2\r\n:1\r\n:x\r\n", true, "", false, State::READY, 9, "9"},
        {"a fault", "*2\r\n:1\r\n?x\r\n", false, ":5\r\n", false, State::FAULT, 0, ""},
    };
    const std::string_view after  = "%1\r\n+k\r\n+v\r\n:6\r\n"; // a map: a value under RESP3, an error under RESP2
    const std::string_view anew[] = {":1\r\n*2\r\n:7\r\n", "$3\r\nabc\r\n%1\r\n+k\r\n+v\r\n"}; // the source's two reads
    std::size_t            cases  = 0;
    for (const bool resp2 : {false, true}) {
        ParserConfig config, other;
        config.protocol_version = resp2 ? ProtocolVersion::RESP2 : ProtocolVersion::RESP3;
        other.protocol_version  = resp2 ? ProtocolVersion::RESP3 : ProtocolVersion::RESP2;
        for (const auto &h : held) {
            if (resp2 && h.resp3)
                continue;
            for (const char *how : {"construction", "assignment", "itself"}) {
                SCOPED_TRACE(std::string(h.name) + (resp2 ? ", RESP2, " : ", RESP3, ") + how);
                auto hold = [&h](RespParser &parser) {
                    EXPECT_TRUE(parser.feed(h.first));
                    if (h.asked) {
                        EXPECT_TRUE(parser.has_complete_value());
                    } else {
                        EXPECT_TRUE(parser.parse_all().empty());
                    }
                };
                RespParser twin(config); // never moved: what the target must do
                hold(twin);
                ASSERT_EQ(twin.state(), h.state);
                RespParser source(config);
                hold(source);
                std::optional<RespParser> made;
                RespParser               *target = &source;
                if (std::string_view(how) == "construction") {
                    made.emplace(std::move(source));
                    target = &*made;
                } else if (std::string_view(how) == "assignment") {
                    made.emplace(other); // a reply of its own, under the other protocol: none of it may stay
                    ASSERT_TRUE(made->feed("*5\r\n:9\r\n"));
                    ASSERT_TRUE(made->parse_all().empty());
                    *made  = std::move(source);
                    target = &*made;
                } else {
                    RespParser &alias = source;
                    source            = std::move(alias);
                }
                ++cases;
                EXPECT_EQ(standing(*target), standing(twin)) << "the target holds what the source held";
                if (!h.written.empty()) {
                    overwrite_held_bytes(twin, h.at, h.written);
                    overwrite_held_bytes(*target, h.at, h.written);
                }
                EXPECT_EQ(target->feed(h.rest), twin.feed(h.rest));
                EXPECT_EQ(target->feed(after), twin.feed(after));
                EXPECT_EQ(handed_out(*target), handed_out(twin)) << "the target continues the reply";
                if (target == &source)
                    continue;
                RespParser fresh(config);
                EXPECT_EQ(standing(source), standing(fresh)) << "the source stands as a new parser";
                EXPECT_EQ(source.is_parsing(), fresh.is_parsing());
                EXPECT_EQ(source.has_complete_value(), fresh.has_complete_value());
                for (const auto read : anew) {
                    EXPECT_EQ(source.feed(read), fresh.feed(read));
                    EXPECT_EQ(handed_out(source), handed_out(fresh)) << "the source decodes as a new parser";
                }
            }
        }
    }
    std::printf("[ moves    ] %zu parsers moved with a reply held\n", cases);
}

TEST(StateBetweenReads, AValueHasCompleteValueDecodedIsHandedOutNext) {
    RespParser parser;
    ASSERT_TRUE(parser.feed("*2\r\n:1\r\n"));
    EXPECT_FALSE(parser.has_complete_value());
    EXPECT_EQ(parser.state(), State::PARSING_AGGREGATE);
    ASSERT_TRUE(parser.feed(":2\r\n+next\r\n"));
    EXPECT_TRUE(parser.has_complete_value());
    EXPECT_TRUE(parser.is_complete());
    EXPECT_EQ(parser.state(), State::COMPLETE);
    EXPECT_TRUE(parser.has_complete_value()) << "asked again, the answer stands";
    const auto held = parser.unparsed_data();
    EXPECT_EQ(std::string_view(held.data(), held.size()), "*2\r\n:1\r\n:2\r\n+next\r\n") << "nothing is consumed before it is handed out";
    auto first = parser.parse();
    ASSERT_TRUE(first.has_value());
    EXPECT_EQ(dump(*first), "*2[:1,:2,]");
    EXPECT_EQ(parser.state(), State::READY);
    auto rest = parser.parse_all();
    ASSERT_EQ(rest.size(), 1u);
    EXPECT_EQ(dump(rest.front()), "+next");
    EXPECT_TRUE(parser.unparsed_data().empty());

    // The same after a line alone that the next read decoded again, and after a reset() that dropped one: what the
    // question found is handed out as found -- a byte written over it since is not read.
    for (const bool reset : {false, true}) {
        SCOPED_TRACE(reset ? "after reset()" : "after a line alone continued");
        RespParser next;
        ASSERT_TRUE(next.feed("+O"));
        ASSERT_TRUE(next.parse_all().empty());
        if (reset) {
            next.reset();
        } else {
            ASSERT_TRUE(next.feed("K\r\n"));
            const auto ok = next.parse_all();
            ASSERT_EQ(ok.size(), 1u);
            EXPECT_EQ(dump(ok.front()), "+OK");
        }
        ASSERT_TRUE(next.feed("$2\r\n12\r\n"));
        ASSERT_TRUE(next.has_complete_value());
        overwrite_held_bytes(next, 4, "9");
        const auto found = next.parse();
        ASSERT_TRUE(found.has_value());
        EXPECT_EQ(dump(*found), "$2:12") << "the value the question found was decoded again";
        EXPECT_EQ(next.state(), State::READY);
    }
}

TEST(StateBetweenReads, AProtocolErrorFaultsAtTheReplyThatHoldsIt) {
    RespParser parser;
    ASSERT_TRUE(parser.feed("*3\r\n:1\r\n"));
    EXPECT_TRUE(parser.parse_all().empty());
    ASSERT_TRUE(parser.feed(":x\r\n"));
    EXPECT_TRUE(parser.has_complete_value()) << "the next parse() has an answer: the error";
    EXPECT_FALSE(parser.has_error()) << "the question faults nothing";
    auto error = parser.parse();
    ASSERT_FALSE(error.has_value());
    EXPECT_EQ(error.error().code(), ParseErrorCode::INVALID_INTEGER);
    EXPECT_FALSE(parser.has_error()) << "parse() returns the error and does not fault, as it always did";
    EXPECT_TRUE(parser.parse_all().empty());
    EXPECT_TRUE(parser.has_error());
    EXPECT_FALSE(parser.is_parsing());
    EXPECT_FALSE(parser.feed(":1\r\n"));
    EXPECT_FALSE(parser.has_complete_value()) << "parse() has told the error: nothing is left to hand out";
}

// Malformed replies, each with the length of the shortest prefix that holds its error: the byte at which 3.3.0 judged
// it wrong (whole up to each prefix, one byte a read through parse_all() and through parse(): the same byte).
struct Malformed {
    std::string      wire;
    std::size_t      wrong_at;
    ParseErrorCode   code;
    ProtocolVersion  version = ProtocolVersion::RESP3;
    std::string_view message = {}; // checked where given
};

std::vector<Malformed>
malformed_replies() {
    return {
        {"?x\r\n", 1, ParseErrorCode::INVALID_TYPE},      // a type byte is judged on its own
        {":abc\r\n", 6, ParseErrorCode::INVALID_INTEGER}, // an integer is read once its line has ended
        {"$abc\r\n", 6, ParseErrorCode::INVALID_LENGTH},
        {"*abc\r\n", 6, ParseErrorCode::INVALID_LENGTH},
        {"%-2\r\n", 5, ParseErrorCode::INVALID_LENGTH},
        {"!-2\r\n", 5, ParseErrorCode::INVALID_LENGTH},
        {"#x\r\n", 2, ParseErrorCode::INVALID_BOOLEAN}, // a boolean's byte is judged on its own
        {"_x\r\n", 3, ParseErrorCode::PROTOCOL_ERROR},  // a null's terminator on its first byte
        {",abc\r\n", 6, ParseErrorCode::INVALID_DOUBLE},
        {"(12a\r\n", 6, ParseErrorCode::INVALID_BIG_NUMBER},
        {"=3\r\ntxt\r\n", 4, ParseErrorCode::INVALID_VERBATIM_FORMAT}, // judged at the length line
        {"$3\r\nabcXX", 9, ParseErrorCode::PROTOCOL_ERROR},            // a payload is read once it and its CRLF are there
        {"*2\r\n:1\r\n:abc\r\n", 14, ParseErrorCode::INVALID_INTEGER},
        {"*2\r\n:1\r\n?x\r\n", 9, ParseErrorCode::INVALID_TYPE},
        {"*2\r\n:1\r\n#x\r\n", 10, ParseErrorCode::INVALID_BOOLEAN},
        {"*2\r\n:1\r\n_x\r\n", 11, ParseErrorCode::PROTOCOL_ERROR},
        {"%1\r\n+k\r\n?x\r\n", 9, ParseErrorCode::INVALID_TYPE},
        {"%1\r\n+k\r\n$3\r\nabcXX", 17, ParseErrorCode::PROTOCOL_ERROR},
        {"|1\r\n+k\r\n+v\r\n?x\r\n", 13, ParseErrorCode::INVALID_TYPE},
        {"%1\r\n", 1, ParseErrorCode::INVALID_TYPE, ProtocolVersion::RESP2}, // a RESP3 type in RESP2 mode
        {"*2\r\n:1\r\n%1\r\n", 9, ParseErrorCode::INVALID_TYPE, ProtocolVersion::RESP2},
        {"*2\r\n:1\r\n#t\r\n", 9, ParseErrorCode::INVALID_TYPE, ProtocolVersion::RESP2},
        // A negative length but -1 is refused at its length line, before any bulk parser reads it.
        {"$-2\r\n", 5, ParseErrorCode::INVALID_LENGTH, ProtocolVersion::RESP3, "Negative length is not a valid null marker: -2"},
        {"!-2\r\n", 5, ParseErrorCode::INVALID_LENGTH, ProtocolVersion::RESP3, "Negative length is not a valid null marker: -2"},
        {"=-2\r\n", 5, ParseErrorCode::INVALID_LENGTH, ProtocolVersion::RESP3, "Negative length is not a valid null marker: -2"},
        {"*1\r\n$-2\r\n", 9, ParseErrorCode::INVALID_LENGTH, ProtocolVersion::RESP3, "Negative length is not a valid null marker: -2"},
    };
}

ParserConfig
config_of(const Malformed &m) {
    ParserConfig config;
    config.protocol_version = m.version;
    return config;
}

// A malformed reply is judged wrong at the byte that makes it wrong however the reads cut it: whole up to each prefix,
// one byte a read through parse_all() (which faults there) and through parse() (which returns the error there). A
// type byte the parser refuses is refused when it arrives, inside an aggregate an earlier read opened too.
TEST(ProtocolErrorBetweenReads, AReplyIsJudgedWrongAtTheByteThatMakesItWrong) {
    for (const auto &c : malformed_replies()) {
        SCOPED_TRACE(c.wire);
        for (std::size_t k = 0; k <= c.wire.size(); ++k) {
            RespParser parser(config_of(c));
            ASSERT_TRUE(parser.feed(std::string_view(c.wire).substr(0, k)));
            auto result = parser.parse();
            ASSERT_FALSE(result.has_value());
            EXPECT_EQ(result.error().code(), k >= c.wrong_at ? c.code : ParseErrorCode::INCOMPLETE_DATA) << "prefix of " << k;
            if (k >= c.wrong_at) {
                EXPECT_EQ(parser.state(), State::READY) << "an error keeps nothing";
                if (!c.message.empty()) {
                    EXPECT_EQ(result.error().message(), c.message);
                }
            }
        }
        RespParser by_all(config_of(c)), by_one(config_of(c));
        for (std::size_t fed = 1; fed <= c.wire.size(); ++fed) {
            ASSERT_TRUE(by_all.feed(std::string_view(c.wire).substr(fed - 1, 1)));
            EXPECT_TRUE(by_all.parse_all().empty());
            EXPECT_EQ(by_all.has_error(), fed >= c.wrong_at) << fed << " bytes fed one a read";
            if (by_all.has_error())
                break;
        }
        for (std::size_t fed = 1; fed <= c.wire.size(); ++fed) {
            ASSERT_TRUE(by_one.feed(std::string_view(c.wire).substr(fed - 1, 1)));
            auto result = by_one.parse();
            ASSERT_FALSE(result.has_value());
            EXPECT_EQ(result.error().code(), fed >= c.wrong_at ? c.code : ParseErrorCode::INCOMPLETE_DATA) << fed << " bytes";
            if (fed >= c.wrong_at) {
                if (!c.message.empty()) {
                    EXPECT_EQ(result.error().message(), c.message);
                }
                EXPECT_EQ(by_one.state(), State::READY) << "the state a reply read whole leaves, however it was split";
                EXPECT_FALSE(by_one.is_parsing());
                break;
            }
        }
    }
}

// has_complete_value() answers whether the next parse() has an answer now: a value, or the protocol error the
// buffered bytes hold. Each malformed shape above: false while the byte that makes it wrong is not buffered, true from
// it -- the reply whole up to each prefix and one byte a read, the same asked twice; then parse() returns the error
// and parse_all() on a twin faults. The question faults nothing and holds no value.
TEST(ProtocolErrorBetweenReads, HasCompleteValueAnswersOnceTheBytesHoldTheError) {
    for (const auto &c : malformed_replies()) {
        SCOPED_TRACE(c.wire);
        for (std::size_t k = 0; k <= c.wire.size(); ++k) {
            RespParser parser(config_of(c));
            ASSERT_TRUE(parser.feed(std::string_view(c.wire).substr(0, k)));
            const bool answer = parser.has_complete_value();
            EXPECT_EQ(answer, k >= c.wrong_at) << "prefix of " << k << " bytes";
            EXPECT_EQ(parser.has_complete_value(), answer) << "asked twice";
            EXPECT_FALSE(parser.has_error());
            EXPECT_FALSE(parser.is_complete());
            ASSERT_TRUE(parser.feed(std::string_view(c.wire).substr(k))); // the rest, after the question
            EXPECT_TRUE(parser.has_complete_value());
            auto error = parser.parse();
            ASSERT_FALSE(error.has_value());
            EXPECT_EQ(error.error().code(), c.code);
            EXPECT_FALSE(parser.has_error());
        }
        RespParser asked(config_of(c));
        for (std::size_t fed = 1; fed <= c.wire.size(); ++fed) {
            ASSERT_TRUE(asked.feed(std::string_view(c.wire).substr(fed - 1, 1)));
            EXPECT_EQ(asked.has_complete_value(), fed >= c.wrong_at) << fed << " bytes fed one a read";
            EXPECT_FALSE(asked.has_error());
        }
        auto error = asked.parse();
        ASSERT_FALSE(error.has_value());
        EXPECT_EQ(error.error().code(), c.code);
        RespParser twin(config_of(c));
        ASSERT_TRUE(twin.feed(c.wire));
        EXPECT_TRUE(twin.has_complete_value());
        EXPECT_TRUE(twin.parse_all().empty());
        EXPECT_TRUE(twin.has_error());
    }
}

// What has_complete_value() finds -- here the protocol error -- is what the next parse() or parse_all() hands out,
// without decoding it again: an array declaring 10 001 elements, 10 000 of them in 1 448-byte reads, then `:x` in its
// own read. The read that brings the error, asked first (twice), makes fewer allocations than the reply has elements:
// decoded again, the kept error takes the whole reply with it, every element built again (some 20 000 allocations),
// where the read makes a few (3 with a release STL, a dozen with MSVC's debug STL, its bookkeeping included).
// parse() returns the error and state() reads READY, parse_all() faults on it and state() reads FAULT; the question
// faults nothing.
TEST(ProtocolErrorBetweenReads, AnErrorTheQuestionFoundIsHandedOutWithoutASecondDecode) {
    if (!counter_is_live()) {
        GTEST_SKIP() << "the operator new replacement does not see this binary's allocations (a sanitizer's runtime "
                        "defines operator new): nothing can be counted";
    }
    constexpr std::size_t elements = 10000;
    std::string           wire     = "*10001\r\n";
    for (std::size_t i = 0; i < elements; ++i)
        wire += ":1\r\n";
    for (const bool all : {false, true}) {
        SCOPED_TRACE(all ? "parse_all()" : "parse()");
        RespParser parser;
        for (std::size_t at = 0; at < wire.size(); at += 1448) {
            ASSERT_TRUE(parser.feed(std::string_view(wire).substr(at, 1448)));
            ASSERT_TRUE(parser.parse_all().empty());
        }
        std::size_t allocations = 0;
        {
            CountScope scope(1);
            ASSERT_TRUE(parser.feed(":x\r\n"));
            EXPECT_TRUE(parser.has_complete_value());
            EXPECT_TRUE(parser.has_complete_value()) << "asked twice";
            EXPECT_FALSE(parser.has_error()) << "the question faults nothing";
            EXPECT_EQ(parser.state(), State::READY);
            if (all) {
                EXPECT_TRUE(parser.parse_all().empty());
                EXPECT_TRUE(parser.has_error());
                EXPECT_EQ(parser.state(), State::FAULT);
            } else {
                const auto error = parser.parse();
                ASSERT_FALSE(error.has_value());
                EXPECT_EQ(error.error().code(), ParseErrorCode::INVALID_INTEGER);
                EXPECT_EQ(parser.state(), State::READY);
            }
            allocations = CountScope::at_least();
        }
        std::printf("[ error    ] the read that brings the error, asked first, then %s: %zu allocations\n", all ? "parse_all()" : "parse()",
                    allocations);
        EXPECT_LT(allocations, elements) << "the error the question found was decoded again, its reply with it";
    }
}

// A program that drains with `while (parser.has_complete_value()) parser.parse();` leaves its loop on malformed input, as
// it did in 3.3.0, and is told the error: parse() consumes nothing of a malformed reply, so a question that went on
// answering true for it would hold the loop for ever. Each malformed shape, alone and behind two valid replies; its
// bytes brought at once or one a read, the loop run after each; the parser faulted by parse_all() first; moved after
// the error was told and before. Nothing that follows the malformed reply starts the loop again, reset() does.
TEST(ProtocolErrorBetweenReads, ALoopOverTheQuestionAndParseEndsAndTellsTheErrorOnce) {
    struct Drained {
        std::size_t                 values = 0;
        std::vector<ParseErrorCode> errors;
        bool                        ended = false;
    };
    const auto drain = [](RespParser &parser) {
        Drained out;
        for (int turn = 0; turn < 8; ++turn) { // bounded: more turns than a drain here can need
            if (!parser.has_complete_value()) {
                out.ended = true;
                break;
            }
            auto result = parser.parse();
            if (result.has_value())
                ++out.values;
            else
                out.errors.push_back(result.error().code());
        }
        return out;
    };
    for (const auto &c : malformed_replies()) {
        for (const bool behind : {false, true}) {
            SCOPED_TRACE(c.wire + (behind ? ", behind two valid replies" : ", alone"));
            const std::string before = behind ? ":1\r\n+OK\r\n" : "";
            for (const bool by_one : {false, true}) {
                SCOPED_TRACE(by_one ? "one byte a read" : "one read");
                RespParser        parser(config_of(c));
                Drained           seen;
                const std::string wire = before + c.wire;
                for (std::size_t at = 0; at < wire.size(); at += by_one ? 1 : wire.size()) {
                    ASSERT_TRUE(parser.feed(std::string_view(wire).substr(at, by_one ? 1 : wire.size())));
                    const auto now = drain(parser);
                    ASSERT_TRUE(now.ended) << "the loop does not end";
                    seen.values += now.values;
                    seen.errors.insert(seen.errors.end(), now.errors.begin(), now.errors.end());
                }
                EXPECT_EQ(seen.values, behind ? 2u : 0u);
                ASSERT_EQ(seen.errors.size(), 1u) << "the error is told once";
                EXPECT_EQ(seen.errors.front(), c.code);
                EXPECT_FALSE(parser.has_error());
                ASSERT_TRUE(parser.feed(":7\r\n")) << "the parser is not faulted";
                EXPECT_FALSE(parser.has_complete_value()) << "a reply behind the malformed one cannot be reached";
                const auto again = parser.parse(); // asked again without the question, the error is still the answer
                ASSERT_FALSE(again.has_value());
                EXPECT_EQ(again.error().code(), c.code);
                EXPECT_FALSE(parser.has_complete_value());

                RespParser moved(std::move(parser));
                EXPECT_FALSE(moved.has_complete_value()) << "told before the move, told after it";
                ASSERT_TRUE(parser.feed(":7\r\n")); // the source is a new parser
                const auto anew = drain(parser);
                EXPECT_TRUE(anew.ended);
                EXPECT_EQ(anew.values, 1u);
                EXPECT_TRUE(anew.errors.empty());
                RespParser assigned(config_of(c));
                assigned = std::move(moved);
                EXPECT_FALSE(assigned.has_complete_value());
                ASSERT_TRUE(moved.feed(":7\r\n"));
                EXPECT_TRUE(moved.has_complete_value());
                assigned.reset();
                ASSERT_TRUE(assigned.feed(":7\r\n"));
                EXPECT_EQ(drain(assigned).values, 1u) << "reset() starts again";
            }
            // The error parse_all() faulted on is told by parse() too, once.
            RespParser faulted(config_of(c));
            ASSERT_TRUE(faulted.feed(before + c.wire));
            EXPECT_EQ(faulted.parse_all().size(), behind ? 2u : 0u);
            ASSERT_TRUE(faulted.has_error());
            EXPECT_TRUE(faulted.has_complete_value()) << "its parse() has an answer";
            const auto told = drain(faulted);
            EXPECT_TRUE(told.ended) << "the loop does not end on a faulted parser";
            EXPECT_EQ(told.errors, std::vector<ParseErrorCode>{ParseErrorCode::PROTOCOL_ERROR});
            EXPECT_TRUE(faulted.has_error()) << "the fault stays until reset()";
            faulted.reset();
            ASSERT_TRUE(faulted.feed(":7\r\n"));
            EXPECT_EQ(drain(faulted).values, 1u);
        }
    }
}

// The other forms of the question: asked as often as one likes before parse(), and parse() called without asking.
TEST(ProtocolParserResumed, AProgramThatAsksFirstHearsTheErrorAndOneThatDoesNotHearsItToo) {
    for (const auto &c : malformed_replies()) {
        SCOPED_TRACE(c.wire);
        for (const bool asks : {true, false}) {
            SCOPED_TRACE(asks ? "asked first" : "not asked");
            RespParser parser(config_of(c));
            ASSERT_TRUE(parser.feed(c.wire));
            for (int again = 0; asks && again < 3; ++again)
                ASSERT_TRUE(parser.has_complete_value()) << "true until parse() has told the error";
            for (int again = 0; again < 3; ++again) {
                const auto result = parser.parse();
                ASSERT_FALSE(result.has_value());
                EXPECT_EQ(result.error().code(), c.code) << "parse() answers the error each time it is asked";
                EXPECT_FALSE(parser.has_complete_value()) << "false once parse() has told it";
            }
        }
    }
}

// The kept error leaves nothing behind. Handed out by parse(), it is gone: a second parse() decodes the bytes again and
// gives the same error, message included. Dropped by reset(), it is gone too: a reply that a later read completes is
// decoded as itself.
TEST(ProtocolErrorBetweenReads, TheKeptErrorLeavesNothingBehind) {
    {
        RespParser parser;
        ASSERT_TRUE(parser.feed(":12ab\r\n"));
        ASSERT_TRUE(parser.has_complete_value());
        const auto first = parser.parse();
        ASSERT_FALSE(first.has_value());
        EXPECT_EQ(first.error().code(), ParseErrorCode::INVALID_INTEGER);
        const auto again = parser.parse();
        ASSERT_FALSE(again.has_value());
        EXPECT_EQ(again.error().code(), first.error().code());
        EXPECT_EQ(again.error().message(), first.error().message()) << "the error handed out is not handed out twice";
    }
    for (const bool handed_out : {false, true}) {
        SCOPED_TRACE(handed_out ? "handed out, then reset()" : "kept, then reset()");
        RespParser parser;
        ASSERT_TRUE(parser.feed("*2\r\n:1\r\n:x\r\n"));
        ASSERT_TRUE(parser.has_complete_value());
        if (handed_out) {
            ASSERT_FALSE(parser.parse().has_value());
        }
        parser.reset();
        ASSERT_TRUE(parser.feed("*2\r\n:1\r\n"));
        const auto partial = parser.parse();
        ASSERT_FALSE(partial.has_value());
        EXPECT_EQ(partial.error().code(), ParseErrorCode::INCOMPLETE_DATA);
        ASSERT_TRUE(parser.feed(":2\r\n"));
        const auto value = parser.parse();
        ASSERT_TRUE(value.has_value()) << "a stale error answered a valid reply";
        EXPECT_EQ(dump(*value), "*2[:1,:2,]");
    }
}

// A reply is buffered whole, in at most InputBuffer::MAX_CAPACITY - 1 bytes. A bulk whose payload and CRLF cannot fit
// there after the bytes of its reply before it is refused at its length line, with the code a bulk past
// max_bulk_size gets; the longest that fits waits for its payload. At the top level and one level down.
TEST(LimitsBetweenReads, ABulkThatCannotBeBufferedIsRefusedAtItsLengthLine) {
    struct Kind {
        char        type;
        std::string message;
    };
    const Kind kinds[] = {
        {type_id::BULK_STRING, "Bulk string too large"},
        {type_id::BULK_ERROR, "Bulk error payload too large"},
        {type_id::VERBATIM_STRING, "Verbatim string too large"},
    };
    const ParserConfig config; // max_bulk_size 512 MiB: the capacity decides here, not that limit
    for (const std::string_view opened : {std::string_view(""), std::string_view("*1\r\n")}) {
        for (const auto &kind : kinds) {
            // The payload starts after the opened bytes and a length line of 9 digits.
            const std::size_t at      = opened.size() + 1 + 9 + 2;
            const std::size_t longest = InputBuffer::MAX_CAPACITY - 1 - 2 - at;
            ASSERT_EQ(std::to_string(longest).size(), 9u);
            ASSERT_LT(longest + 1, config.max_bulk_size) << "the case must not be decided by max_bulk_size";
            for (const std::size_t len : {longest, longest + 1}) {
                SCOPED_TRACE(std::string(opened) + kind.type + std::to_string(len));
                RespParser parser(config);
                ASSERT_TRUE(parser.feed(std::string(opened) + kind.type + std::to_string(len) + "\r\n"));
                auto result = parser.parse();
                ASSERT_FALSE(result.has_value());
                if (len == longest) {
                    EXPECT_EQ(result.error().code(), ParseErrorCode::INCOMPLETE_DATA) << "it fits: its payload is waited for";
                } else {
                    EXPECT_EQ(result.error().code(), ParseErrorCode::BUFFER_OVERFLOW) << "refused at its length line";
                    EXPECT_EQ(result.error().message(), kind.message);
                }
            }
        }
    }
}

/// What the buffer computes its storages with, members that a program does not call.
struct BufferSizes : InputBuffer {
    using InputBuffer::input_capacity_for;
    using InputBuffer::starting_capacity;
};

// input_capacity_for(size, needed, capacity, limit), at small numbers: one byte stays free, so a request fits
// when size + needed + 1 <= limit, computed without wrapping; the held bytes slide when size + needed + 1 fits in the
// storage, the exact fit included; else the storage grows to twice size + needed + 1, clamped to the limit.
TEST(InputBufferCapacity, TheGrowthRefusesPastTheLimitSlidesWhatFitsAndClamps) {
    constexpr auto input_capacity_for = &BufferSizes::input_capacity_for;
    EXPECT_EQ(input_capacity_for(10, 53, 16, 64), 64u) << "the exact fit, 10 + 53 + 1 = 64: twice it, clamped";
    EXPECT_EQ(input_capacity_for(10, 54, 16, 64), 0u) << "one past is refused";
    EXPECT_EQ(input_capacity_for(5, 2, 16, 64), 16u) << "5 + 2 + 1 = 8 fits in 16: the bytes slide";
    EXPECT_EQ(input_capacity_for(5, 10, 16, 64), 16u) << "5 + 10 + 1 = 16 fills 16 exactly: the bytes slide";
    EXPECT_EQ(input_capacity_for(5, 11, 16, 64), 34u) << "5 + 11 + 1 = 17 does not fit in 16: twice 17";
    EXPECT_EQ(input_capacity_for(0, 5, 0, 64), 12u) << "zero storage grows to twice the request";
    EXPECT_EQ(input_capacity_for(30, 40, 100, 64), 0u) << "past the limit, whatever the capacity";
    EXPECT_EQ(input_capacity_for(40, 2, 50, 64), 50u) << "40 + 2 + 1 = 43 fits in 50: the bytes slide";
    EXPECT_EQ(input_capacity_for(40, 12, 50, 64), 64u) << "53 does not fit in 50, twice 53 passes the limit: grown to it";
    EXPECT_EQ(input_capacity_for(60, 2, 64, 64), 64u) << "at the limit the held bytes slide whenever they fit";
    EXPECT_EQ(input_capacity_for(0, ~std::size_t{0}, 16, 64), 0u) << "no wrap at the end of size_t";
    EXPECT_EQ(input_capacity_for(~std::size_t{0}, 1, 16, 64), 0u) << "no wrap at the end of size_t";
    EXPECT_EQ(input_capacity_for(16385, InputBuffer::MAX_CAPACITY - 16386, 16386, InputBuffer::MAX_CAPACITY), InputBuffer::MAX_CAPACITY);
    EXPECT_EQ(input_capacity_for(16385, InputBuffer::MAX_CAPACITY - 16385, 16386, InputBuffer::MAX_CAPACITY), 0u);
}

// The constructor's storage, starting_capacity(requested, limit), at a limit the case passes in: at least one
// byte, at most the limit.
TEST(InputBufferCapacity, TheConstructorClampsToTheLimit) {
    EXPECT_EQ(BufferSizes::starting_capacity(0, 64), 1u);
    EXPECT_EQ(BufferSizes::starting_capacity(10, 64), 10u);
    EXPECT_EQ(BufferSizes::starting_capacity(64, 64), 64u);
    EXPECT_EQ(BufferSizes::starting_capacity(65, 64), 64u);
    EXPECT_EQ(BufferSizes::starting_capacity(~std::size_t{0}, 64), 64u);
}

/// Appends a small reply to `buffer` and consumes it, `decisions` times -- each a decision on the measure -- and
/// gives the storage it holds then.
std::size_t
storage_after_small_appends(InputBuffer &buffer, int decisions) {
    const std::string small = "+OK\r\n";
    for (int i = 0; i < decisions; ++i) {
        EXPECT_TRUE(buffer.append(small));
        buffer.consume(buffer.size());
    }
    return buffer.capacity();
}

// The capacity asked of the constructor is a floor: no replacement takes the storage below the larger of it and
// DEFAULT_CAPACITY. A buffer constructed with 1 MiB takes 1 000 appends of 1 KiB in that one storage -- one allocation,
// no byte moved --, keeps it through 200 small appends each consumed and through a stream that keeps a byte waiting
// across the storage's end, and, grown past it by a 6 MiB append, comes back down to it and not below; one constructed
// with 64 bytes comes back down to DEFAULT_CAPACITY. A move takes the floor with the storage, and the source keeps its
// own: grown again, each comes back down to 1 MiB.
TEST(InputBufferCapacity, TheCapacityAskedOfTheConstructorIsAFloor) {
    constexpr std::size_t MiB = 1024 * 1024;
    const std::string     kib(1024, 'k'), large(6 * MiB, 'l');
    {
        std::optional<InputBuffer> buffer;
        std::size_t                allocations = 0;
        const char                *first       = nullptr;
        bool                       moved       = false;
        {
            CountScope scope(1);
            buffer.emplace(MiB);
            for (int i = 0; i < 1000; ++i) {
                ASSERT_TRUE(buffer->append(kib));
                first = first ? first : buffer->readable_span().data();
                moved = moved || buffer->readable_span().data() != first;
            }
            allocations = CountScope::at_least();
        }
        std::printf("[ storage  ] constructed with 1 MiB, 1 000 appends of 1 KiB: storage %zu, %zu allocations%s\n", buffer->capacity(),
                    allocations, moved ? ", the bytes moved" : "");
        EXPECT_EQ(buffer->capacity(), MiB);
        EXPECT_EQ(buffer->size(), 1000 * kib.size());
        EXPECT_FALSE(moved) << "the appended bytes were moved";
        if (counter_is_live()) {
            EXPECT_EQ(allocations, 1u) << "the storage, at construction, and nothing after";
        }
        buffer->consume(buffer->size());
        EXPECT_EQ(storage_after_small_appends(*buffer, 200), MiB) << "small appends each consumed: the storage stays";
        ASSERT_TRUE(buffer->append(large));
        EXPECT_GT(buffer->capacity(), large.size());
        buffer->consume(buffer->size());
        EXPECT_EQ(storage_after_small_appends(*buffer, 200), MiB) << "grown past its floor, the storage comes back to it, not below";
    }
    {
        // At its floor, a stream that keeps one byte waiting runs through the storage's end three times: the byte goes
        // back to the start each time, in place -- no replacement by a storage of the same size.
        std::optional<InputBuffer> buffer;
        std::size_t                allocations = 0;
        {
            CountScope scope(1);
            buffer.emplace(MiB);
            for (int i = 0; i < 3000; ++i) {
                ASSERT_TRUE(buffer->append(kib));
                buffer->consume(buffer->size() - 1);
            }
            allocations = CountScope::at_least();
        }
        EXPECT_EQ(buffer->capacity(), MiB);
        if (counter_is_live()) {
            EXPECT_EQ(allocations, 1u) << "the storage, at construction, and nothing after";
        }
    }
    {
        InputBuffer buffer(64);
        ASSERT_TRUE(buffer.append(large));
        buffer.consume(buffer.size());
        EXPECT_EQ(storage_after_small_appends(buffer, 200), InputBuffer::DEFAULT_CAPACITY) << "below the default, the floor is the default";
    }
    for (const bool by_assignment : {false, true}) {
        SCOPED_TRACE(by_assignment ? "moved by assignment" : "moved by construction");
        InputBuffer                source(MiB);
        std::optional<InputBuffer> target;
        if (by_assignment) {
            target.emplace();
            *target = std::move(source);
        } else {
            target.emplace(std::move(source));
        }
        for (InputBuffer *buffer : {&*target, &source}) {
            ASSERT_TRUE(buffer->append(large));
            buffer->consume(buffer->size());
            EXPECT_EQ(storage_after_small_appends(*buffer, 200), MiB)
                << (buffer == &source ? "the source keeps its floor" : "the target takes it");
        }
    }
}

// available() is what the storage holds free once the unread bytes are at the front, the byte kept free excluded: a
// new buffer's storage less one byte, less the bytes it holds; consumed bytes count as free; zero storage, a moved-from
// buffer's, has none.
TEST(InputBufferCapacity, AvailableIsTheStorageLessTheHeldBytesAndTheFreeOne) {
    InputBuffer buffer(64);
    EXPECT_EQ(buffer.available(), 63u);
    ASSERT_TRUE(buffer.append(std::string(10, 'a')));
    EXPECT_EQ(buffer.available(), 53u);
    buffer.consume(4);
    EXPECT_EQ(buffer.available(), 57u) << "consumed bytes are free: the unread ones slide";
    const InputBuffer moved(std::move(buffer));
    EXPECT_EQ(moved.available(), 57u);
    EXPECT_EQ(buffer.capacity(), 0u);
    EXPECT_EQ(buffer.available(), 0u) << "zero storage has no free byte";
}

// An append of available() bytes fits the storage as it is: when the tail cannot take it the unread bytes slide to
// the front, and the storage never grows. A producer that appends available() bytes, then consumes a quarter of what
// is held, 40 times: the storage stays the default, the bytes read back are the stream's, and the buffer allocates
// once -- its storage, at construction.
TEST(InputBufferCapacity, AnAppendOfAvailableBytesKeepsTheStorage) {
    std::string stream(40 * InputBuffer::DEFAULT_CAPACITY, '\0');
    for (std::size_t i = 0; i < stream.size(); ++i)
        stream[i] = static_cast<char>(i % 251);
    std::size_t                fed = 0, consumed = 0, grown = 0, largest = 0, allocations = 0;
    std::optional<InputBuffer> buffer;
    {
        CountScope scope(1);
        buffer.emplace();
        for (int append = 0; append < 40; ++append) {
            const std::size_t n = std::min(buffer->available(), stream.size() - fed); // a grown storage would ask for more
            ASSERT_TRUE(buffer->append(std::span<const char>(stream.data() + fed, n)));
            fed += n;
            grown += buffer->capacity() != InputBuffer::DEFAULT_CAPACITY;
            largest                   = std::max(largest, buffer->capacity());
            const std::size_t quarter = buffer->size() / 4;
            buffer->consume(quarter);
            consumed += quarter;
        }
        allocations = CountScope::at_least();
    }
    std::printf("[ storage  ] 40 appends of available() bytes, a quarter consumed after each: %zu fed, storage %zu at most, "
                "%zu appends grew it, %zu allocations\n",
                fed, largest, grown, allocations);
    EXPECT_EQ(grown, 0u) << "an append of available() bytes grew the storage, to " << largest << " bytes";
    EXPECT_EQ(buffer->capacity(), InputBuffer::DEFAULT_CAPACITY);
    EXPECT_EQ(std::string_view(buffer->readable_span().data(), buffer->size()), std::string_view(stream).substr(consumed, fed - consumed));
    if (counter_is_live()) {
        EXPECT_EQ(allocations, 1u) << "the storage, at construction, and nothing after";
    }
}

// An address range of `n` readable bytes this process never writes: a request built on it that is refused costs no
// memory. The range is reserved, not filled.
class Untouched {
public:
    explicit Untouched(std::size_t n)
        : _size(n) {
#ifdef _WIN32
        _data = static_cast<const char *>(VirtualAlloc(nullptr, n, MEM_RESERVE | MEM_COMMIT, PAGE_READONLY));
#else
        void *p = mmap(nullptr, n, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        _data   = p == MAP_FAILED ? nullptr : static_cast<const char *>(p);
#endif
    }
    ~Untouched() {
#ifdef _WIN32
        if (_data)
            VirtualFree(const_cast<char *>(_data), 0, MEM_RELEASE);
#else
        if (_data)
            munmap(const_cast<char *>(_data), _size);
#endif
    }
    Untouched(const Untouched &)            = delete;
    Untouched &operator=(const Untouched &) = delete;
    [[nodiscard]] std::span<const char>
    span() const {
        return {_data, _data ? _size : 0};
    }

private:
    std::size_t _size;
    const char *_data = nullptr;
};

// A buffer constructed with 16 386 bytes of storage, no power of two, 16 385 of them held.
InputBuffer
holding_no_power_of_two() {
    InputBuffer       buffer(16386);
    const std::string bytes(16385, 'x');
    EXPECT_TRUE(buffer.append(bytes));
    EXPECT_EQ(buffer.capacity(), 16386u);
    EXPECT_EQ(buffer.size(), 16385u);
    return buffer;
}

// What InputBuffer holds is bounded by MAX_CAPACITY whatever its storage: the first request that would take the
// storage past MAX_CAPACITY is refused, and nothing is allocated for it.
TEST(InputBufferCapacity, ARequestPastTheLimitIsRefusedWhateverTheStorage) {
    InputBuffer     buffer = holding_no_power_of_two();
    const Untouched past(InputBuffer::MAX_CAPACITY - buffer.size()); // size() + it + 1 = MAX_CAPACITY + 1
    ASSERT_EQ(past.span().size(), InputBuffer::MAX_CAPACITY - buffer.size()) << "no address range reserved";
    EXPECT_FALSE(buffer.append(past.span()));
    EXPECT_EQ(buffer.capacity(), 16386u);
    EXPECT_EQ(buffer.size(), 16385u);
}

// The largest request that fits is granted, and the storage ends at MAX_CAPACITY exactly; a buffer constructed past
// MAX_CAPACITY holds MAX_CAPACITY. Opt-in (QBM_REDIS_TEST_LARGE_BUFFERS=1): about 1.1 GB resident, the 512 MiB of
// storage and the 512 MiB source range, read once.
TEST(InputBufferCapacity, TheLargestRequestThatFitsIsGrantedAndTheStorageEndsAtTheLimit) {
    if (!std::getenv("QBM_REDIS_TEST_LARGE_BUFFERS")) {
        GTEST_SKIP() << "about 1.1 GB resident: set QBM_REDIS_TEST_LARGE_BUFFERS=1 to run it";
    }
    InputBuffer     buffer = holding_no_power_of_two();
    const Untouched fits(InputBuffer::MAX_CAPACITY - 1 - buffer.size()); // size() + it + 1 = MAX_CAPACITY
    ASSERT_EQ(fits.span().size(), InputBuffer::MAX_CAPACITY - 1 - buffer.size()) << "no address range reserved";
    ASSERT_TRUE(buffer.append(fits.span()));
    EXPECT_EQ(buffer.capacity(), InputBuffer::MAX_CAPACITY);
    EXPECT_EQ(buffer.size(), InputBuffer::MAX_CAPACITY - 1);
    const char one = 'y';
    EXPECT_FALSE(buffer.append(std::span<const char>(&one, 1)));
    const InputBuffer constructed(InputBuffer::MAX_CAPACITY + 1);
    EXPECT_EQ(constructed.capacity(), InputBuffer::MAX_CAPACITY);
}

// The three limits refuse with their code and message once the length line has ended, before any byte of the
// payload or of the elements, at the top level and inside an aggregate an earlier read opened.
TEST(LimitsBetweenReads, RefuseAtTheLengthLine) {
    ParserConfig config;
    config.max_array_size    = 4;
    config.max_bulk_size     = 8;
    config.max_nesting_depth = 3;
    struct Limit {
        std::string    header;
        ParseErrorCode code;
        std::string    message;
    };
    const Limit limits[] = {
        {"*5\r\n", ParseErrorCode::BUFFER_OVERFLOW, "Array too large"},
        {"~5\r\n", ParseErrorCode::BUFFER_OVERFLOW, "Set too large"},
        {">5\r\n", ParseErrorCode::BUFFER_OVERFLOW, "Push too large"},
        {"%3\r\n", ParseErrorCode::BUFFER_OVERFLOW, "Map too large"},
        {"|3\r\n", ParseErrorCode::BUFFER_OVERFLOW, "Attribute too large"},
        {"$9\r\n", ParseErrorCode::BUFFER_OVERFLOW, "Bulk string too large"},
        {"!9\r\n", ParseErrorCode::BUFFER_OVERFLOW, "Bulk error payload too large"},
        {"=9\r\n", ParseErrorCode::BUFFER_OVERFLOW, "Verbatim string too large"},
        {"", ParseErrorCode::NESTING_TOO_DEEP, ""}, // max_nesting_depth + 1 levels, counted from where it starts
    };
    for (const std::string_view opened : {std::string_view(""), std::string_view("*2\r\n:1\r\n")}) {
        for (auto limit : limits) {
            if (limit.code == ParseErrorCode::NESTING_TOO_DEEP) // the levels from 0, or from 1 inside the opened array
                for (std::size_t level = opened.empty() ? 0 : 1; level <= config.max_nesting_depth; ++level)
                    limit.header += "*1\r\n";
            SCOPED_TRACE(std::string(opened) + limit.header);
            RespParser parser(config);
            ASSERT_TRUE(parser.feed(opened));
            ASSERT_FALSE(parser.parse().has_value());
            for (std::size_t i = 0; i + 1 < limit.header.size(); ++i) {
                ASSERT_TRUE(parser.feed(limit.header.substr(i, 1)));
                auto before = parser.parse();
                ASSERT_FALSE(before.has_value());
                ASSERT_EQ(before.error().code(), ParseErrorCode::INCOMPLETE_DATA) << "refused before its length line ended";
            }
            ASSERT_TRUE(parser.feed(limit.header.substr(limit.header.size() - 1)));
            auto refused = parser.parse();
            ASSERT_FALSE(refused.has_value());
            EXPECT_EQ(refused.error().code(), limit.code) << "refused once its length line ended, with nothing after it";
            EXPECT_EQ(refused.error().message(), limit.message);
        }
    }
}

// ---------------------------------------------------------------------------------------------------------------
// Every chunking gives what one read of the whole gives: the values, the error and the reply that holds it.
// ---------------------------------------------------------------------------------------------------------------

struct Outcome {
    std::vector<std::string> values;
    std::string              error; // empty: none; else the code and the message
    bool                     faulted                           = false;
    bool                     operator==(const Outcome &) const = default;
};

std::string
describe(const Outcome &outcome) {
    std::string out = std::to_string(outcome.values.size()) + " values";
    for (const auto &value : outcome.values)
        out += "\n  " + value.substr(0, 200);
    if (!outcome.error.empty())
        out += "\n  then error " + outcome.error;
    if (outcome.faulted)
        out += "\n  then faulted";
    return out;
}

/// Feeds `reads` in order and decodes after each one, as `drive` says.
Outcome
run(const ParserConfig &config, const std::vector<std::string_view> &reads, Drive drive) {
    Outcome    outcome;
    RespParser parser(config);
    for (const auto read : reads) {
        if (!parser.feed(read)) {
            outcome.faulted = true;
            break;
        }
        if (drive == Drive::parse_each) {
            auto value = parser.parse();
            for (; value.has_value(); value = parser.parse())
                outcome.values.push_back(dump(*value));
            if (value.error().code() != ParseErrorCode::INCOMPLETE_DATA) {
                outcome.error = std::to_string(static_cast<int>(value.error().code())) + " " + std::string(value.error().message());
                break;
            }
        } else {
            if (drive == Drive::has_complete_value_then_parse_all)
                (void) parser.has_complete_value();
            for (const auto &value : parser.parse_all())
                outcome.values.push_back(dump(value));
            if (parser.has_error()) {
                outcome.faulted = true;
                break;
            }
        }
    }
    return outcome;
}

/// The stream's bytes in reads of random sizes between 1 and `largest`.
std::vector<std::string_view>
random_reads(std::string_view wire, std::mt19937 &random, std::size_t largest) {
    std::vector<std::string_view>              reads;
    std::uniform_int_distribution<std::size_t> size(1, largest);
    for (std::size_t at = 0; at < wire.size();) {
        const std::size_t n = std::min(size(random), wire.size() - at);
        reads.push_back(wire.substr(at, n));
        at += n;
    }
    return reads;
}

struct Stream {
    std::string  wire;
    ParserConfig config;
};

std::vector<Stream>
corpus() {
    namespace frames = qb::redis::test::corpus::frames;
    ParserConfig resp3;
    ParserConfig resp2;
    resp2.protocol_version = ProtocolVersion::RESP2;
    ParserConfig small;
    small.max_array_size    = 4;
    small.max_bulk_size     = 8;
    small.max_nesting_depth = 3;

    std::vector<Stream>    streams;
    const std::string_view every_frame[] = {
        frames::simple_string, frames::simple_error, frames::integer,       frames::integer_min,    frames::bulk,
        frames::bulk_empty,    frames::bulk_null,    frames::array_null,    frames::array_two_bulk, frames::array_mixed,
        frames::array_nested,  frames::null_,        frames::boolean_t,     frames::boolean_f,      frames::dbl,
        frames::dbl_inf,       frames::big_number,   frames::bulk_error,    frames::verbatim,       frames::map_two,
        frames::set_three,     frames::push_message, frames::attribute_int,
    };
    std::string all;
    for (const auto frame : every_frame) {
        streams.push_back({std::string(frame), resp3});
        all += frame;
    }
    streams.push_back({all, resp3}); // every type, one after the other in one stream
    const std::string nested[] = {
        "*0\r\n",
        "%0\r\n",
        "~0\r\n",
        ">0\r\n",
        "*-1\r\n",
        "%-1\r\n",
        "$4\r\n\r\n\r\n\r\n",
        ",-inf\r\n",
        ",nan\r\n",
        ",1.5e10\r\n",
        "(-123456789012345678901234567890\r\n",
        "-ERR\r\n",
        "!3\r\nERR\r\n",
        "=4\r\ntxt:\r\n",
        "%2\r\n*2\r\n:1\r\n:2\r\n%1\r\n+k\r\n~1\r\n#t\r\n$1\r\nx\r\n>2\r\n_\r\n,2.5\r\n",
        "|1\r\n+ttl\r\n:1\r\n%1\r\n$3\r\nkey\r\n*2\r\n!4\r\nE ab\r\n=6\r\ntxt:ab\r\n",
        "|1\r\n+a\r\n:1\r\n|1\r\n+b\r\n:2\r\n*1\r\n:3\r\n",
        ">3\r\n+message\r\n~2\r\n:1\r\n:2\r\n|1\r\n+k\r\n+v\r\n*0\r\n",
        "*3\r\n*1\r\n*1\r\n:1\r\n%1\r\n*1\r\n+x\r\n*0\r\n$3\r\nabc\r\n",
    };
    for (const auto &wire : nested)
        streams.push_back({wire + "+after\r\n", resp3});
    // The limits' edges, each followed by a reply that must not be reached when the limit refuses.
    const std::string edges[] = {
        "*4\r\n:1\r\n:2\r\n:3\r\n:4\r\n",
        "*5\r\n:1\r\n:2\r\n:3\r\n:4\r\n:5\r\n",
        "~5\r\n",
        ">5\r\n",
        "%2\r\n+a\r\n:1\r\n+b\r\n:2\r\n",
        "%3\r\n",
        "|2\r\n+a\r\n:1\r\n+b\r\n:2\r\n:0\r\n",
        "|3\r\n",
        "$8\r\n12345678\r\n",
        "$9\r\n123456789\r\n",
        "!8\r\nERR abcd\r\n",
        "!9\r\n",
        "=8\r\ntxt:abcd\r\n",
        "=9\r\n",
        "*1\r\n*1\r\n*1\r\n:1\r\n",
        "*1\r\n*1\r\n*1\r\n*1\r\n:1\r\n",
        "|1\r\n+a\r\n:1\r\n|1\r\n+b\r\n:2\r\n|1\r\n+c\r\n:3\r\n:4\r\n",
        "*2\r\n:1\r\n*5\r\n",
        "*2\r\n%1\r\n$9\r\n",
    };
    for (const auto &wire : edges)
        streams.push_back({"+before\r\n" + wire + "+after\r\n", small});
    // The malformed shapes resp-codec.cpp holds, alone and inside an aggregate, after an element.
    const std::string malformed[] = {
        "?invalid\r\n",
        ":abc\r\n",
        "$abc\r\n",
        "*abc\r\n",
        "#x\r\n",
        ",abc\r\n",
        ":99999999999999999999\r\n",
        ":9223372036854775808\r\n",
        "$18446744073709551615\r\nx\r\n",
        "=3\r\ntxt\r\n",
        "=4\r\ntxtx\r\n",
        "(\r\n",
        "(12a34\r\n",
        "$-5\r\n",
        "*-3\r\n",
        "%-2\r\n",
        "~-4\r\n",
        ">-3\r\n",
        "$3\r\nabcXX",
        "#tXX",
        "@garbage\r\n",
        "!-2\r\n",
        "_x\r\n",
    };
    for (const auto &wire : malformed) {
        streams.push_back({"+before\r\n" + wire + "+after\r\n", resp3});
        streams.push_back({"*3\r\n:1\r\n" + wire + ":3\r\n+after\r\n", resp3});
        streams.push_back({"%2\r\n+k\r\n" + wire + "+v\r\n:2\r\n+after\r\n", resp3});
    }
    for (const auto frame :
         {"_\r\n", "#t\r\n", ",1.5\r\n", "(1\r\n", "!5\r\nerror\r\n", "=15\r\ntxt:some text\r\n", "%1\r\n+key\r\n+val\r\n", "~1\r\n+elem\r\n",
          ">1\r\n+msg\r\n", "|1\r\n+key\r\n+val\r\n:1\r\n"}) {
        streams.push_back({std::string("+before\r\n") + frame + "+after\r\n", resp2});
        streams.push_back({std::string("*2\r\n:1\r\n") + frame + "+after\r\n", resp2});
    }
    return streams;
}

TEST(EveryChunking, GivesWhatOneReadOfTheWholeGives) {
    constexpr std::uint32_t seed      = 20261215;
    constexpr int           chunkings = 16;
    std::printf("[ seed     ] %u, %d random chunkings of each stream (reads of 1 to 3 bytes for half, 1 to 64 for half)\n", seed, chunkings);
    RecordProperty("seed", static_cast<int>(seed));
    std::mt19937 random(seed);
    const auto   streams = corpus();
    std::size_t  runs    = 0;
    for (std::size_t s = 0; s < streams.size(); ++s) {
        const auto &stream = streams[s];
        SCOPED_TRACE("stream " + std::to_string(s) + ": " + stream.wire.substr(0, 120));
        for (const Drive drive : {Drive::parse_all, Drive::parse_each, Drive::has_complete_value_then_parse_all}) {
            const Outcome                              whole = run(stream.config, reads_of(stream.wire, 0), drive);
            std::vector<std::vector<std::string_view>> chunkings_of_stream;
            chunkings_of_stream.push_back(reads_of(stream.wire, 1));
            for (int c = 0; c < chunkings; ++c)
                chunkings_of_stream.push_back(random_reads(stream.wire, random, c % 2 == 0 ? 3 : 64));
            for (std::size_t c = 0; c < chunkings_of_stream.size(); ++c) {
                const Outcome pieces = run(stream.config, chunkings_of_stream[c], drive);
                ++runs;
                ASSERT_EQ(pieces, whole) << drive_name(drive) << ", chunking " << c << " (" << chunkings_of_stream[c].size()
                                         << " reads; 0 is one byte a read)\nin pieces: " << describe(pieces) << "\nwhole: " << describe(whole);
            }
        }
    }
    std::printf("[ corpus   ] %zu streams, %zu runs in pieces, each compared with the stream read whole\n", streams.size(), runs);
}

} // namespace
