/**
 * @file unit/reply/reply-alloc-failure.cpp
 * @brief A reply read with no memory for it is refused: never another reply, never a malformed one (Huly QB-1284).
 *
 * Each allocation of the reading of a reply is refused in turn: the reading throws `std::bad_alloc`, or gives what the
 * server said. A `std::istream` keeps a refused allocation to itself: a CLUSTER NODES line was read as malformed
 * (`ProtoError`), or as a node that serves fewer slots than it does.
 *
 * Pure logic: no daemon, no event loop.
 *
 * qb - C++ Actor Framework
 * Copyright (C) 2011-2026 isndev. All rights reserved.
 * Licensed under the Apache License, Version 2.0.
 */

#include <cstddef>
#include <functional>
#include <gtest/gtest.h>
#include <new>
#include <string>
#include <utility>
#include <vector>
#include "../../shared/reply_value_builders.h"
#include "qb_test_global_allocation.h" // qb's tests/shared: the twenty global allocation forms, replaced

namespace {
thread_local std::size_t refuse_nth = 0; ///< the allocation refused, counted from 1; 0: none
} // namespace

bool
qb::test::global_allocation::admit(std::size_t size) noexcept {
#if defined(_ITERATOR_DEBUG_LEVEL) && _ITERATOR_DEBUG_LEVEL > 0
    // What MSVC's debug library makes for itself in the constructors it declares noexcept: refused, the program ends there.
    if (size <= sizeof(std::_Container_proxy))
        return true;
#endif
    static_cast<void>(size);
    return refuse_nth == 0 || --refuse_nth != 0;
}

using namespace qb::redis::test;

namespace {

/// What a reply reads as, in one text to compare.
std::string
told(qb::redis::cluster_node const &node) {
    std::string all = node.id + '|' + node.ip + '|' + std::to_string(node.port) + '|' + node.master + '|' + std::to_string(node.ping_sent) + '|'
                      + std::to_string(node.pong_received) + '|' + std::to_string(node.epoch) + '|' + node.link_state;
    for (auto const &flag : node.flags)
        all += "|f:" + flag;
    for (auto const &slot : node.slots)
        all += "|s:" + slot;
    return all;
}
std::string
told(std::vector<qb::redis::score_member> const &members) {
    std::string all;
    for (auto const &each : members)
        all += each.member + '=' + std::to_string(each.score) + '|';
    return all;
}
std::string
told(qb::redis::map_stream_entry_list const &streams) {
    std::string all;
    for (auto const &name : {"a stream of some length, the first", "a stream of some length, the second"}) {
        auto const found = streams.find(name);
        if (found == streams.end())
            continue;
        all += found->first + ':';
        for (auto const &entry : found->second)
            for (auto const &[field, value] : entry.fields)
                all += field + '=' + value + ',';
    }
    return all;
}
std::string
told(std::vector<std::string> const &texts) {
    std::string all;
    for (auto const &each : texts)
        all += each + '|';
    return all;
}

/// Refuses each allocation of the reading of @p reply in turn: it throws std::bad_alloc, or gives the whole of it.
template <typename T>
void
read_whole_or_refused(Value const &reply) {
    auto const whole = told(do_parse<T>(reply));
    for (std::size_t nth = 1;; ++nth) {
        std::string made, other;
        bool        refused = false, reached = false;
        refuse_nth = nth;
        try {
            T const read = do_parse<T>(reply);
            reached      = std::exchange(refuse_nth, 0) == 0;
            made         = told(read);
        } catch (std::bad_alloc const &) {
            reached = std::exchange(refuse_nth, 0) == 0;
            refused = true;
        } catch (std::exception const &e) {
            reached = std::exchange(refuse_nth, 0) == 0;
            other   = e.what();
        }
        EXPECT_EQ(other, "") << "allocation " << nth;
        if (!refused && other.empty()) {
            EXPECT_EQ(made, whole) << "allocation " << nth;
        }
        if (!reached) {
            EXPECT_GT(nth, 1u) << "the reading asks for nothing: nothing was refused";
            return;
        }
    }
}

TEST(ReplyAllocFailure, AClusterNodeIsWholeOrRefused) {
    read_whole_or_refused<qb::redis::cluster_node>(
        Value(BulkString{"07c37dfeb235213a872192d90877d0cd55635b91 a-node-of-the-cluster.example:30004@31004 "
                         "myself,master,a-flag-of-more-than-a-short-string 07c37dfeb235213a872192d90877d0cd55635b92 0 1426238317239 4 "
                         "connected 0-5460 10923-16383 [93-<-292f8b365bb7edb5e285caf0b7e6ddc7265d2f4f]"}));
}

TEST(ReplyAllocFailure, AListIsWholeOrRefused) {
    std::vector<std::unique_ptr<Value>> texts;
    texts.push_back(mk_bulk("the first text, longer than a short string"));
    texts.push_back(mk_bulk("short"));
    texts.push_back(mk_bulk("the third text, longer than a short string"));
    read_whole_or_refused<std::vector<std::string>>(make_array(std::move(texts)));
}

TEST(ReplyAllocFailure, ScoresAreWholeOrRefused) {
    std::vector<std::unique_ptr<Value>> flat;
    flat.push_back(mk_bulk("a member of more than a short string"));
    flat.push_back(mk_bulk("1.5"));
    flat.push_back(mk_bulk("another member of more than a short string"));
    flat.push_back(mk_bulk("2.5"));
    read_whole_or_refused<std::vector<qb::redis::score_member>>(make_array(std::move(flat)));
}

TEST(ReplyAllocFailure, StreamsAreWholeOrRefused) {
    std::vector<std::unique_ptr<Value>> streams;
    for (auto const &name : {"a stream of some length, the first", "a stream of some length, the second"}) {
        std::vector<std::unique_ptr<Value>> entries, stream;
        entries.push_back(make_stream_entry_value("1-0", {{"a field of more than a short string", "and its value, as long as it"}}));
        entries.push_back(make_stream_entry_value("2-0", {{"f", "v"}}));
        stream.push_back(mk_bulk(name));
        stream.push_back(std::make_unique<Value>(make_array(std::move(entries))));
        streams.push_back(std::make_unique<Value>(make_array(std::move(stream))));
    }
    read_whole_or_refused<qb::redis::map_stream_entry_list>(make_array(std::move(streams)));
}

} // namespace
