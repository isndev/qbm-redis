/**
 * @file qbm/redis/reply.h
 * @brief Reply parsing, Reply<T> wrapper, and command serialization for Redis.
 *
 * Defines the Redis error/exception hierarchy, the `reply::` parsing utilities
 * that convert a native `parser::Value` (RESP2/RESP3) into strongly typed C++
 * values, the `to_redis_string`/`redis_count`/`put_in_pipe` command
 * serialization helpers, the typed `Reply<T>` result wrapper, and the
 * `IReply`/`TReply` reply-handler interface.
 *
 * @author qb - C++ Actor Framework
 * @copyright Copyright (c) 2011-2026 qb - isndev (cpp.actor)
 * Licensed under the Apache License, Version 2.0 (http://www.apache.org/licenses/LICENSE-2.0)
 * @ingroup Redis
 */
#ifndef QBM_REDIS_REPLY_H
#define QBM_REDIS_REPLY_H

#include <cassert>
#include <charconv>
#include <chrono>
#include <concepts>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <unordered_set>
#include <utility>
#include <vector>
#include <qb/json.h>
#include <qb/system/allocator/pipe.h>
#include <qb/system/container/unordered_map.h>
#include <qb/utility/branch_hints.h>
#include <qb/utility/type_traits.h>

// Include types first (which includes parser)
#include "ended_callables.h"
#include "types.h"

namespace qb::redis {

// ============================================================================
// Native Reply type - direct use of parser::Value
// ============================================================================

/** @brief Alias for parser::Value - the native Redis reply type */
using ReplyValue = parser::Value;

// ============================================================================
// Error types
// ============================================================================

/**
 * @brief Types of errors that can occur in Redis replies: a cluster redirection (`MOVED`, `ASK`) or any
 *        other error (`ERR`) -- see `error_type()` and `parse_redirection()`
 */
enum class ReplyErrorType { ERR, MOVED, ASK };

/**
 * @brief A cluster redirection, read from an error reply: `MOVED <slot> <host>:<port>` -- the slot is served
 *        by that node from now on -- or `ASK <slot> <host>:<port>` -- this one command goes there, during the
 *        slot's migration, preceded by `ASKING` (Huly QB-129).
 * @details `host` is what the server sent: an IP or a hostname, empty when the server names none (the host of
 *          the connection that answered is meant), `?` when its endpoint is unknown. An IPv6 host comes
 *          unbracketed (`::1`): the port is after the LAST colon.
 */
struct redirection {
    ReplyErrorType kind = ReplyErrorType::MOVED; ///< `MOVED` or `ASK`
    std::uint16_t  slot = 0;                     ///< The hash slot, 0 to 16383
    std::string    host;                         ///< The node's host as sent (empty: the answering node's; `?`: unknown)
    std::uint16_t  port = 0;                     ///< The node's port
};

/**
 * @brief `MOVED` or `ASK` when @p error (a `Reply::error()`) is a cluster redirection, `ERR` otherwise
 * @param error The error text, without its leading `-`
 * @return The error's type, from its first word
 */
[[nodiscard]] ReplyErrorType error_type(std::string_view error) noexcept;

/**
 * @brief The redirection @p error carries (Huly QB-129)
 * @param error The error text, without its leading `-` (`Reply::error()`)
 * @return The slot and the node; empty for any other error, and for a malformed one (a slot past 16383, a
 *         port that is not one)
 */
[[nodiscard]] std::optional<redirection> parse_redirection(std::string_view error);

/**
 * @class Error
 * @brief Base exception class for Redis errors
 */
class Error : public std::exception {
public:
    explicit Error(std::string msg)
        : _msg(std::move(msg)) {}

    Error(const Error &)            = default;
    Error &operator=(const Error &) = default;
    Error(Error &&)                 = default;
    Error &operator=(Error &&)      = default;
    ~Error() override               = default;

    [[nodiscard]] const char *
    what() const noexcept override {
        return _msg.data();
    }

private:
    std::string _msg;
};

/**
 * @class ProtoError
 * @brief Exception class for protocol-related errors
 */
class ProtoError : public Error {
public:
    explicit ProtoError(const std::string &msg)
        : Error(msg) {}

    ProtoError(const ProtoError &)            = default;
    ProtoError &operator=(const ProtoError &) = default;
    ProtoError(ProtoError &&)                 = default;
    ProtoError &operator=(ProtoError &&)      = default;
    ~ProtoError() override                    = default;
};

/**
 * @class ConnectionError
 * @brief Thrown when a TCP connection to Redis cannot be established.
 */
class ConnectionError : public Error {
public:
    explicit ConnectionError(std::string msg)
        : Error(std::move(msg)) {}

    ConnectionError(const ConnectionError &)            = default;
    ConnectionError &operator=(const ConnectionError &) = default;
    ConnectionError(ConnectionError &&)                 = default;
    ConnectionError &operator=(ConnectionError &&)      = default;
    ~ConnectionError() override                         = default;
};

/**
 * @class AuthError
 * @brief Thrown when Redis rejects authentication (NOAUTH / WRONGPASS).
 */
class AuthError : public Error {
public:
    explicit AuthError(std::string msg)
        : Error(std::move(msg)) {}

    AuthError(const AuthError &)            = default;
    AuthError &operator=(const AuthError &) = default;
    AuthError(AuthError &&)                 = default;
    AuthError &operator=(AuthError &&)      = default;
    ~AuthError() override                   = default;
};

/**
 * @class CommandError
 * @brief Thrown when Redis returns an ERR reply for a command.
 */
class CommandError : public Error {
public:
    explicit CommandError(std::string msg)
        : Error(std::move(msg)) {}

    CommandError(const CommandError &)            = default;
    CommandError &operator=(const CommandError &) = default;
    CommandError(CommandError &&)                 = default;
    CommandError &operator=(CommandError &&)      = default;
    ~CommandError() override                      = default;
};

/**
 * @class TimeoutError
 * @brief Thrown when a connection attempt or command exceeds its deadline.
 */
class TimeoutError : public Error {
public:
    explicit TimeoutError(std::string msg)
        : Error(std::move(msg)) {}

    TimeoutError(const TimeoutError &)            = default;
    TimeoutError &operator=(const TimeoutError &) = default;
    TimeoutError(TimeoutError &&)                 = default;
    TimeoutError &operator=(TimeoutError &&)      = default;
    ~TimeoutError() override                      = default;
};

/**
 * @class ReplyParseError
 * @brief Exception class for Redis reply parsing errors
 */
class ReplyParseError : public ProtoError {
public:
    ReplyParseError(const std::string &expect_type, const ReplyValue &reply)
        : ProtoError(_err_info(expect_type, reply)) {}

    ReplyParseError(const ReplyParseError &)            = default;
    ReplyParseError &operator=(const ReplyParseError &) = default;
    ReplyParseError(ReplyParseError &&)                 = default;
    ReplyParseError &operator=(ReplyParseError &&)      = default;
    ~ReplyParseError() override                         = default;

private:
    [[nodiscard]] static std::string _err_info(const std::string &type, const ReplyValue &reply);
};

// ============================================================================
// Reply parsing namespace
// ============================================================================

/**
 * @namespace reply
 * @brief Reply parsing utilities for converting parser::Value to C++ types
 */
namespace reply {

/** @brief Tag type for parse() overload resolution */
template <typename T>
struct ParseTag {};

// ============================================================================
// Type checking - native C++20/23 implementations
// ============================================================================

[[nodiscard]] inline bool
is_string(const ReplyValue &reply) noexcept {
    // is_string() on Value already covers SimpleString, BulkString, VerbatimString
    return reply.is_string();
}

[[nodiscard]] inline bool
is_error(const ReplyValue &reply) noexcept {
    return reply.is_simple_error() || reply.is_error();
}

[[nodiscard]] inline bool
is_integer(const ReplyValue &reply) noexcept {
    return reply.is_integer();
}

[[nodiscard]] inline bool
is_nil(const ReplyValue &reply) noexcept {
    return reply.is_null();
}

[[nodiscard]] inline bool
is_array(const ReplyValue &reply) noexcept {
    return reply.is_array();
}

[[nodiscard]] inline bool
is_double(const ReplyValue &reply) noexcept {
    return reply.is_double();
}

[[nodiscard]] inline bool
is_bool(const ReplyValue &reply) noexcept {
    return reply.is_boolean();
}

[[nodiscard]] inline bool
is_map(const ReplyValue &reply) noexcept {
    return reply.is_map();
}

[[nodiscard]] inline bool
is_set(const ReplyValue &reply) noexcept {
    return reply.is_set();
}

[[nodiscard]] inline bool
is_push(const ReplyValue &reply) noexcept {
    return reply.is_push();
}

/** Array or Push - pub/sub uses Array in RESP2, Push in RESP3 */
[[nodiscard]] inline bool
is_array_or_push(const ReplyValue &reply) noexcept {
    return reply.is_array() || reply.is_push();
}

[[nodiscard]] inline const parser::Value *
get_pubsub_element(const ReplyValue &reply, size_t i) {
    if (reply.is_array()) {
        const auto &arr = reply.as_array();
        return (i < arr.size()) ? arr[i] : nullptr;
    }
    if (reply.is_push()) {
        const auto &push = reply.as_push();
        return (i < push.size()) ? push.elements[i].get() : nullptr;
    }
    return nullptr;
}

[[nodiscard]] inline size_t
get_pubsub_size(const ReplyValue &reply) {
    if (reply.is_array())
        return reply.as_array().size();
    if (reply.is_push())
        return reply.as_push().size();
    return 0;
}

[[nodiscard]] inline bool
is_bignum(const ReplyValue &reply) noexcept {
    return reply.is_big_number();
}

[[nodiscard]] inline bool
is_status(const ReplyValue &reply) noexcept {
    // A Redis "status" reply is specifically the simple string type (+OK\r\n)
    return reply.is_simple_string();
}

// ============================================================================
// Main parse function template
// ============================================================================

// Cold path for attribute-decorated replies. A missing value stays an Attribute
// so the target parser retains its existing malformed-value policy (JSON null,
// a type error for non-JSON). Wire nesting limits belong to ParserConfig.
[[nodiscard]] const ReplyValue &unwrap_attributes(const ReplyValue &reply) noexcept;

// The mismatch tails of the primitive parsers, out of line and cold: the rare shapes a parser still
// accepts (an integer or a GEORADIUS array for a string), a decorated value re-entered on what it
// carries, otherwise the parser's own error. Kept out of the parsers' bodies so that the common case
// stays as small as in 3.3.0 and g++ keeps inlining it into the container parsers that call it (the
// string and double parsers inside the score-member parser, read under callgrind). Bodies in reply.cpp.
[[nodiscard]] QB_NOINLINE QB_COLD std::string_view parse_string_view_mismatch(const ReplyValue &reply);
[[nodiscard]] QB_NOINLINE QB_COLD std::string parse_string_mismatch(const ReplyValue &reply);
[[nodiscard]] QB_NOINLINE QB_COLD long long   parse_integer_mismatch(const ReplyValue &reply);
[[nodiscard]] QB_NOINLINE QB_COLD double      parse_double_mismatch(const ReplyValue &reply);

/**
 * @brief The parsers of this module that take an attribute-decorated value THEMSELVES.
 *
 * `parse<T>` enters such a `parse(ParseTag<T>{}, ...)` directly -- a plain forward, inlined,
 * so a container loop calls the tagged parser with no test and no unwrap site per element --
 * because the overload handles the decoration as one more case of its own type test, on its
 * mismatch path. Every other overload, a user's included, receives the decorated value
 * unwrapped by the facade first, exactly as before. The set is named, never derived from a
 * trait: a type listed here without the retry in its overload would turn a decorated reply
 * into a parse error, so the two move together.
 */
template <typename T>
inline constexpr bool attribute_aware_v =
    std::is_same_v<T, std::string_view> || std::is_same_v<T, std::string> || std::is_same_v<T, long long> || std::is_same_v<T, double>
    || std::is_same_v<T, qb::json> || std::is_same_v<T, qb::redis::json_value> || std::is_same_v<T, qb::redis::score_member>
    || std::is_same_v<T, std::vector<qb::redis::score_member>> || std::is_same_v<T, qb::redis::stream_entry>
    || std::is_same_v<T, stream_entry_list> || std::is_same_v<T, map_stream_entry_list> || std::is_same_v<T, std::vector<char>>;

/**
 * @brief Parses a reply value into the requested C++ type @p T.
 *
 * Dispatches to the matching `parse(ParseTag<T>{}, ...)` overload via
 * tag-based overload resolution. An attribute-aware @p T (`attribute_aware_v`)
 * is entered directly; any other receives a decorated value unwrapped.
 *
 * @tparam T Target C++ type to convert the reply into.
 * @param reply The native reply value to parse.
 * @return The parsed value of type @p T.
 * @throws ReplyParseError / ProtoError if the reply does not match @p T.
 */
template <typename T>
[[nodiscard]] inline T
parse(const ReplyValue &reply) {
    if constexpr (attribute_aware_v<T>) {
        return parse(ParseTag<T>{}, reply);
    } else {
        const ReplyValue *value = &reply;
        if (reply.is_attribute()) [[unlikely]]
            value = &unwrap_attributes(reply);
        return parse(ParseTag<T>{}, *value);
    }
}

// ============================================================================
// Primitive type parsers
// ============================================================================

[[nodiscard]] inline std::string_view
parse(ParseTag<std::string_view>, const ReplyValue &reply) {
    if (!is_string(reply) && !is_status(reply)) [[unlikely]]
        return parse_string_view_mismatch(reply);
    return reply.as_string_view();
}

[[nodiscard]] inline std::string
parse(ParseTag<std::string>, const ReplyValue &reply) {
    if (is_string(reply) || is_status(reply)) [[likely]]
        return std::string(reply.as_string_view());
    return parse_string_mismatch(reply); // an integer, a GEORADIUS array, a decorated value, or the error
}

[[nodiscard]] inline long long
parse(ParseTag<long long>, const ReplyValue &reply) {
    if (!is_integer(reply)) [[unlikely]]
        return parse_integer_mismatch(reply);
    return reply.as_integer().value;
}

[[nodiscard]] inline double
parse(ParseTag<double>, const ReplyValue &reply) {
    if (is_double(reply)) {
        return reply.as_double().value;
    }
    if (is_integer(reply)) {
        return static_cast<double>(reply.as_integer().value);
    }
    if (is_string(reply) || is_status(reply)) {
        const auto sv = reply.as_string_view();
        // Redis can return "inf" / "+inf" / "-inf" for sorted-set scores.
        if (sv == "inf" || sv == "+inf")
            return std::numeric_limits<double>::infinity();
        if (sv == "-inf")
            return -std::numeric_limits<double>::infinity();
        // Use std::from_chars: locale-independent, no exception overhead.
        // Require the WHOLE string to be consumed (ptr == end): otherwise a reply like
        // "1.5junk" would silently yield 1.5 instead of being rejected. This matches the
        // SCAN-cursor parse and the RESP parser's own parse_double.
        double value{};
        const auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), value);
        if (ec == std::errc{} && ptr == sv.data() + sv.size())
            return value;
    }
    return parse_double_mismatch(reply);
}

[[nodiscard]] inline bool
parse(ParseTag<bool>, const ReplyValue &reply) {
    if (is_nil(reply)) {
        return false;
    }
    if (is_bool(reply)) {
        // RESP3 native boolean - must use as_boolean(), NOT as_integer()
        return reply.as_boolean().value;
    }
    if (is_integer(reply)) {
        return reply.as_integer().value != 0;
    }
    throw ProtoError("BOOL or INTEGER required");
}

[[nodiscard]] inline qb::redis::status
parse(ParseTag<qb::redis::status>, const ReplyValue &reply) {
    if (is_nil(reply)) {
        return qb::redis::status{};
    }
    if (is_string(reply)) {
        return qb::redis::status(std::string(reply.as_string_view()));
    }
    if (is_error(reply)) {
        return qb::redis::status(std::string(reply.get_error_message()));
    }
    throw ProtoError("STRING or ERROR required for status");
}

// ============================================================================
// Complex type parsers
// ============================================================================

/**
 * @brief Out-of-line parsers for the rich Redis domain types.
 *
 * Each overload converts a `parser::Value` (RESP2 or RESP3 shape) into the
 * named C++ type and throws ReplyParseError / ProtoError / CommandError when
 * the reply does not match the expected structure. Bodies live in reply.cpp.
 */
[[nodiscard]] qb::redis::message                   parse(ParseTag<qb::redis::message>, const ReplyValue &reply);
[[nodiscard]] qb::redis::pmessage                  parse(ParseTag<qb::redis::pmessage>, const ReplyValue &reply);
[[nodiscard]] qb::redis::subscription              parse(ParseTag<qb::redis::subscription>, const ReplyValue &reply);
[[nodiscard]] std::vector<char>                    parse(ParseTag<std::vector<char>>, const ReplyValue &reply);
[[nodiscard]] std::chrono::milliseconds            parse(ParseTag<std::chrono::milliseconds>, const ReplyValue &reply);
[[nodiscard]] std::chrono::seconds                 parse(ParseTag<std::chrono::seconds>, const ReplyValue &reply);
[[nodiscard]] qb::redis::geo_pos                   parse(ParseTag<qb::redis::geo_pos>, const ReplyValue &reply);
[[nodiscard]] qb::redis::stream_id                 parse(ParseTag<qb::redis::stream_id>, const ReplyValue &reply);
[[nodiscard]] qb::redis::stream_entry              parse(ParseTag<qb::redis::stream_entry>, const ReplyValue &reply);
[[nodiscard]] stream_entry_list                    parse(ParseTag<stream_entry_list>, const ReplyValue &reply);
[[nodiscard]] map_stream_entry_list                parse(ParseTag<map_stream_entry_list>, const ReplyValue &reply);
[[nodiscard]] qb::redis::score                     parse(ParseTag<qb::redis::score>, const ReplyValue &reply);
[[nodiscard]] qb::redis::score_member              parse(ParseTag<qb::redis::score_member>, const ReplyValue &reply);
[[nodiscard]] std::vector<qb::redis::score_member> parse(ParseTag<std::vector<qb::redis::score_member>>, const ReplyValue &reply);
[[nodiscard]] qb::redis::search_result             parse(ParseTag<qb::redis::search_result>, const ReplyValue &reply);
[[nodiscard]] qb::redis::cluster_node              parse(ParseTag<qb::redis::cluster_node>, const ReplyValue &reply);
[[nodiscard]] qb::redis::memory_info               parse(ParseTag<qb::redis::memory_info>, const ReplyValue &reply);
[[nodiscard]] qb::redis::pipeline_result           parse(ParseTag<qb::redis::pipeline_result>, const ReplyValue &reply);
[[nodiscard]] qb::redis::json_value                parse(ParseTag<qb::redis::json_value>, const ReplyValue &reply);
[[nodiscard]] qb::json                             parse(ParseTag<qb::json>, const ReplyValue &reply);

// What exec<pipeline_result>() decodes: a summary of each command's reply, whatever that reply is.
[[nodiscard]] std::vector<qb::redis::pipeline_result> parse(ParseTag<std::vector<qb::redis::pipeline_result>>, const ReplyValue &reply);

// Command-local decoding tags for server_commands' public Reply<qb::json>.
// Parsing stays inside TReply's decode boundary; its ordinary JSON policy and
// the public reply layout do not depend on these internal result carriers.
struct role_json_reply {
    qb::json value;
};
struct command_stats_json_reply {
    qb::json value;
};
[[nodiscard]] role_json_reply          parse(ParseTag<role_json_reply>, const ReplyValue &reply);
[[nodiscard]] command_stats_json_reply parse(ParseTag<command_stats_json_reply>, const ReplyValue &reply);

// ============================================================================
// Generic container parsers
// ============================================================================

template <typename T>
[[nodiscard]] std::optional<T>
parse(ParseTag<std::optional<T>>, const ReplyValue &reply) {
    if (is_nil(reply)) {
        return std::nullopt;
    }
    return std::optional<T>(parse<T>(reply));
}

template <typename T, typename U>
[[nodiscard]] std::pair<T, U>
parse(ParseTag<std::pair<T, U>>, const ReplyValue &reply) {
    if (!is_array(reply)) {
        throw ReplyParseError("ARRAY", reply);
    }

    const auto &arr = reply.as_array();
    if (arr.size() < 2) {
        throw ProtoError("PAIR needs 2 elements");
    }

    return std::make_pair(parse<std::remove_cvref_t<T>>(*arr[0]), parse<std::remove_cvref_t<U>>(*arr[1]));
}

// Helper for the std::tuple parse overload below. It MUST be declared before
// that overload: the overload calls `parse_tuple<Args...>(...)` with explicit
// template arguments, which ordinary unqualified lookup must resolve at the
// definition point — ADL cannot find it, because its arguments live in
// qb::redis::parser / std, not qb::redis::reply.
template <typename... Args, size_t... Is>
[[nodiscard]] std::tuple<Args...>
parse_tuple(const parser::Array &arr, std::index_sequence<Is...>) {
    return std::make_tuple(parse<Args>(*arr[Is])...);
}

template <typename... Args>
[[nodiscard]] std::tuple<Args...>
parse(ParseTag<std::tuple<Args...>>, const ReplyValue &reply) {
    constexpr auto size = sizeof...(Args);
    static_assert(size > 0, "Empty tuple not supported");

    if (!is_array(reply)) {
        throw ReplyParseError("ARRAY", reply);
    }

    const auto &arr = reply.as_array();
    if (arr.size() < size) {
        throw ProtoError("Tuple size mismatch");
    }

    return parse_tuple<Args...>(arr, std::make_index_sequence<size>{});
}

// ============================================================================
// Sequence container parsers
// ============================================================================

template <typename T>
requires is_sequence_container<T>::value
[[nodiscard]] T
parse(ParseTag<T>, const ReplyValue &reply) {
    if (!is_array(reply) && !is_set(reply) && !is_map(reply)) {
        throw ReplyParseError("ARRAY, SET, or MAP", reply);
    }

    T container;
    if (is_map(reply)) {
        // RESP3 returns several flat-array RESP2 replies as a MAP (`%`) instead — e.g.
        // CONFIG GET (param=>value), CLIENT INFO fields, XPENDING summaries. Flatten the
        // map into the RESP2 [key, value, key, value, ...] sequence so a `std::vector<…>`
        // target sees an identical result across both protocol versions.
        for (const auto &entry : reply.as_map()) {
            container.push_back(parse<typename T::value_type>(*entry.first));
            container.push_back(parse<typename T::value_type>(*entry.second));
        }
    } else if (is_array(reply)) {
        for (const auto &elem : reply.as_array()) {
            container.push_back(parse<typename T::value_type>(*elem));
        }
    } else {
        for (const auto &elem : reply.as_set()) {
            container.push_back(parse<typename T::value_type>(*elem));
        }
    }
    return container;
}

// ============================================================================
// Associative container parsers - Maps (have mapped_type)
// ============================================================================

template <typename T>
requires is_associative_container<T>::value && requires { typename T::mapped_type; }
[[nodiscard]] T
parse(ParseTag<T>, const ReplyValue &reply) {
    if (!is_array(reply) && !is_map(reply)) {
        throw ReplyParseError("ARRAY or MAP", reply);
    }

    T container;
    if (is_map(reply)) {
        // Map type - direct key-value pairs
        for (const auto &entry : reply.as_map()) {
            auto k = parse<typename T::key_type>(*entry.first);
            auto v = parse<typename T::mapped_type>(*entry.second);
            container.emplace(std::move(k), std::move(v));
        }
    } else {
        // Array type - flat key-value pairs
        const auto &arr = reply.as_array();
        for (size_t i = 0; i + 1 < arr.size(); i += 2) {
            auto k = parse<typename T::key_type>(*arr[i]);
            auto v = parse<typename T::mapped_type>(*arr[i + 1]);
            container.emplace(std::move(k), std::move(v));
        }
    }
    return container;
}

// ============================================================================
// Associative container parsers - Sets (no mapped_type)
// ============================================================================

template <typename T>
requires is_associative_container<T>::value && (!requires { typename T::mapped_type; })
[[nodiscard]] T
parse(ParseTag<T>, const ReplyValue &reply) {
    if (!is_array(reply) && !is_set(reply)) {
        throw ReplyParseError("ARRAY or SET", reply);
    }

    T container;
    if (is_set(reply)) {
        // Set type from RESP3 set
        for (const auto &elem : reply.as_set()) {
            container.emplace(parse<typename T::key_type>(*elem));
        }
    } else {
        // Array type - flat list of elements
        for (const auto &elem : reply.as_array()) {
            container.emplace(parse<typename T::key_type>(*elem));
        }
    }
    return container;
}

// ============================================================================
// Scan result parser
// ============================================================================

template <typename Output>
[[nodiscard]] std::size_t
parse_scan_reply(const ReplyValue &reply, Output output) {
    if (!is_array(reply)) {
        throw ProtoError("Invalid scan reply");
    }
    const auto &arr = reply.as_array();
    if (arr.size() < 2) {
        throw ProtoError("Invalid scan reply");
    }

    // SCAN cursors are unsigned 64-bit: reverse-binary bucket indices that can
    // legitimately have the high bit set. std::stoll would throw out_of_range
    // on any cursor > INT64_MAX, spuriously failing the scan; parse the full
    // unsigned range with from_chars (no exceptions, no locale).
    auto               cursor_str = parse<std::string>(*arr[0]);
    unsigned long long new_cursor = 0;
    {
        const char *b  = cursor_str.data();
        const char *e  = b + cursor_str.size();
        auto [ptr, ec] = std::from_chars(b, e, new_cursor);
        if (ec != std::errc{} || ptr != e) {
            throw ProtoError("Invalid cursor");
        }
    }

    if (is_array(*arr[1])) {
        const auto &inner = arr[1]->as_array();
        if constexpr (is_map_iterator<Output>::value) {
            // Map-type output: Redis sends a flat [key, val, key, val, ...] array.
            // Consume two elements at a time and build std::pair objects.
            using PairType = typename iterator_type<Output>::type;
            using K        = std::remove_cvref_t<typename PairType::first_type>;
            using V        = std::remove_cvref_t<typename PairType::second_type>;
            for (size_t i = 0; i + 1 < inner.size(); i += 2) {
                *output = std::make_pair(parse<K>(*inner[i]), parse<V>(*inner[i + 1]));
                ++output;
            }
        } else {
            for (const auto &elem : inner) {
                *output = parse<typename iterator_type<Output>::type>(*elem);
                ++output;
            }
        }
    }

    return new_cursor;
}

template <typename Out>
[[nodiscard]] scan<Out>
parse(ParseTag<scan<Out>>, const ReplyValue &reply) {
    scan<Out> sc;
    if constexpr (is_mappish<Out>::value) {
        sc.cursor = parse_scan_reply(reply, std::inserter(sc.items, sc.items.end()));
    } else {
        sc.cursor = parse_scan_reply(reply, std::back_inserter(sc.items));
    }
    return sc;
}

// ============================================================================
// Type to string conversion
// ============================================================================

/**
 * @brief Returns the RESP type name of a reply value as an uppercase string.
 * @param value The parser value to inspect.
 * @return Human-readable type name (e.g. "BULK_STRING", "INTEGER", "MAP"), or
 *         "UNKNOWN" if the type is not recognised. Used to build diagnostic
 *         messages in ReplyParseError.
 */
[[nodiscard]] std::string type_to_string(const parser::Value &value);

// ============================================================================
// Status extraction
// ============================================================================

[[nodiscard]] inline status
to_status(const ReplyValue &reply) {
    if (!is_status(reply)) {
        throw ReplyParseError("STATUS", reply);
    }
    return status(std::string(reply.as_string_view()));
}

// ============================================================================
// Set reply parser (returns true for "OK")
// ============================================================================

[[nodiscard]] inline bool
parse_set_reply(const ReplyValue &reply) {
    if (is_string(reply) || is_status(reply)) {
        auto sv = reply.as_string_view();
        return sv == "OK";
    }
    return false;
}

} // namespace reply

// ============================================================================
// Top-level parse function
// ============================================================================

template <typename T>
[[nodiscard]] inline T
parse(const ReplyValue &reply) {
    return reply::parse<T>(reply);
}

// ============================================================================
// Redis argument counting and serialization
// ============================================================================

// Count elements for Redis protocol
template <size_t N>
[[nodiscard]] constexpr std::size_t
redis_count(const char (&)[N]) noexcept {
    return 1;
}

[[nodiscard]] constexpr std::size_t
redis_count(const char *) noexcept {
    return 1;
}

[[nodiscard]] constexpr std::size_t
redis_count(std::string_view) noexcept {
    return 1;
}

[[nodiscard]] constexpr std::size_t
redis_count(std::string const &) noexcept {
    return 1;
}

template <typename T>
requires std::is_arithmetic_v<T>
[[nodiscard]] constexpr std::size_t
redis_count(T const &) noexcept {
    return 1;
}

[[nodiscard]] constexpr std::size_t
redis_count(std::vector<char> const &) noexcept {
    return 1;
}

[[nodiscard]] inline std::size_t
redis_count(qb::json const &json) {
    if (json.is_null())
        return 1;
    if (json.is_boolean() || json.is_number() || json.is_string())
        return 1;

    if (json.is_array()) {
        std::size_t count = 0;
        for (const auto &item : json) {
            count += redis_count(item);
        }
        return count;
    }

    if (json.is_object()) {
        std::size_t count = 0;
        for (auto it = json.begin(); it != json.end(); ++it) {
            count += 1; // Key
            count += redis_count(it.value());
        }
        return count;
    }

    return 0;
}

// ============================================================================
// Security
// ============================================================================

constexpr std::size_t REDIS_MAX_STRING_SIZE = 512 * 1024 * 1024; // 512MB

class SecurityError : public Error {
public:
    explicit SecurityError(const std::string &msg)
        : Error(msg) {}
};

[[nodiscard]] inline bool
is_valid_redis_string_size(const std::string &s) {
    return s.size() <= REDIS_MAX_STRING_SIZE;
}

// ============================================================================
// to_redis_string serialization
// ============================================================================

template <size_t N>
inline bool
to_redis_string(qb::allocator::pipe<char> &pipe, const char (&str)[N]) {
    pipe << '$' << (N - 1) << "\r\n" << str << "\r\n";
    return true;
}

inline bool
to_redis_string(qb::allocator::pipe<char> &pipe, const char *str) {
    if (!str)
        str = "";
    size_t len = std::strlen(str);

    if (len > REDIS_MAX_STRING_SIZE) {
        throw SecurityError("String too large");
    }

    pipe << '$' << len << "\r\n" << str << "\r\n";
    return true;
}

inline bool
to_redis_string(qb::allocator::pipe<char> &pipe, std::string_view sv) {
    if (sv.size() > REDIS_MAX_STRING_SIZE) {
        throw SecurityError("String too large");
    }
    pipe << '$' << sv.size() << "\r\n" << sv << "\r\n";
    return true;
}

inline bool
to_redis_string(qb::allocator::pipe<char> &pipe, std::string const &val) {
    return to_redis_string(pipe, std::string_view{val});
}

template <typename T>
requires std::is_arithmetic_v<T>
inline bool
to_redis_string(qb::allocator::pipe<char> &pipe, T const &val) {
    if constexpr (std::is_floating_point_v<T>) {
        char buf[128];
        auto [end, ec] = std::to_chars(buf, buf + sizeof(buf), val, std::chars_format::general);
        if (ec != std::errc{})
            throw Error("Cannot serialize floating-point argument");
        const auto size = static_cast<std::size_t>(end - buf);
        pipe << '$' << size << "\r\n";
        pipe.write(buf, size);
        pipe << "\r\n";
        return true;
    } else {
        return to_redis_string(pipe, std::to_string(val));
    }
}

// Recursive arguments need every overload visible at their definition site.
template <typename T>
bool to_redis_string(qb::allocator::pipe<char> &, std::optional<T> const &);
template <typename... Args>
bool to_redis_string(qb::allocator::pipe<char> &, std::tuple<Args...> const &);
template <typename... Args>
bool to_redis_string(qb::allocator::pipe<char> &, std::pair<Args...> const &);
template <typename T>
requires qb::is_container<T>::value
bool        to_redis_string(qb::allocator::pipe<char> &, T const &);
inline bool to_redis_string(qb::allocator::pipe<char> &, std::vector<char> const &);
inline bool to_redis_string(qb::allocator::pipe<char> &, std::chrono::milliseconds const &);
inline bool to_redis_string(qb::allocator::pipe<char> &, std::chrono::seconds const &);
inline bool to_redis_string(qb::allocator::pipe<char> &, geo_pos const &);
inline bool to_redis_string(qb::allocator::pipe<char> &, stream_id const &);
inline bool to_redis_string(qb::allocator::pipe<char> &, score const &);
inline bool to_redis_string(qb::allocator::pipe<char> &, score_member const &);
inline bool to_redis_string(qb::allocator::pipe<char> &, search_result const &);
inline bool to_redis_string(qb::allocator::pipe<char> &, cluster_node const &);
inline bool to_redis_string(qb::allocator::pipe<char> &, json_value const &);
inline bool to_redis_string(qb::allocator::pipe<char> &, qb::json const &);

template <typename T>
bool
to_redis_string(qb::allocator::pipe<char> &pipe, std::optional<T> const &opt) {
    if (opt) {
        to_redis_string(pipe, opt.value());
    }
    return true;
}

template <typename Tuple, std::size_t... N>
bool
put_tuple(qb::allocator::pipe<char> &pipe, Tuple const &t, std::index_sequence<N...>) {
    (to_redis_string(pipe, std::get<N>(t)), ...); // comma fold — see put_in_pipe
    return true;
}

template <typename... Args>
bool
to_redis_string(qb::allocator::pipe<char> &pipe, std::tuple<Args...> const &t) {
    return put_tuple(pipe, t, std::index_sequence_for<Args...>{});
}

template <typename... Args>
bool
to_redis_string(qb::allocator::pipe<char> &pipe, std::pair<Args...> const &p) {
    to_redis_string(pipe, p.first);
    to_redis_string(pipe, p.second);
    return true;
}

template <typename T>
requires qb::is_container<T>::value
bool
to_redis_string(qb::allocator::pipe<char> &pipe, T const &cnt) {
    if constexpr (is_map_iterator<decltype(cnt.begin())>::value) {
        for (const auto &[k, v] : cnt) {
            to_redis_string(pipe, k);
            to_redis_string(pipe, v);
        }
    } else {
        for (const auto &el : cnt) {
            to_redis_string(pipe, el);
        }
    }
    return true;
}

inline bool
to_redis_string(qb::allocator::pipe<char> &pipe, std::vector<char> const &val) {
    pipe << '$' << val.size() << "\r\n";
    pipe.write(val.data(), val.size());
    pipe << "\r\n";
    return true;
}

inline bool
to_redis_string(qb::allocator::pipe<char> &pipe, std::chrono::milliseconds const &val) {
    return to_redis_string(pipe, std::to_string(val.count()));
}

inline bool
to_redis_string(qb::allocator::pipe<char> &pipe, std::chrono::seconds const &val) {
    return to_redis_string(pipe, std::to_string(val.count()));
}

inline bool
to_redis_string(qb::allocator::pipe<char> &pipe, qb::redis::geo_pos const &pos) {
    to_redis_string(pipe, pos.longitude);
    to_redis_string(pipe, pos.latitude);
    return true;
}

inline bool
to_redis_string(qb::allocator::pipe<char> &pipe, qb::redis::stream_id const &id) {
    return to_redis_string(pipe, id.to_string());
}

inline bool
to_redis_string(qb::allocator::pipe<char> &pipe, qb::redis::score const &score) {
    return to_redis_string(pipe, score.value);
}

inline bool
to_redis_string(qb::allocator::pipe<char> &pipe, qb::redis::score_member const &sm) {
    to_redis_string(pipe, sm.score);
    to_redis_string(pipe, sm.member);
    return true;
}

inline bool
to_redis_string(qb::allocator::pipe<char> &pipe, qb::redis::search_result const &sr) {
    to_redis_string(pipe, sr.key);
    for (const auto &field : sr.fields) {
        to_redis_string(pipe, field);
    }
    for (const auto &value : sr.values) {
        to_redis_string(pipe, value);
    }
    return true;
}

inline bool
to_redis_string(qb::allocator::pipe<char> &pipe, qb::redis::cluster_node const &node) {
    to_redis_string(pipe, node.id);
    return true;
}

inline bool
to_redis_string(qb::allocator::pipe<char> &pipe, qb::redis::json_value const &json) {
    using Type = qb::redis::json_value::Type;

    switch (json.type) {
        case Type::Null:
            to_redis_string(pipe, "null");
            break;
        case Type::Boolean:
            to_redis_string(pipe, std::get<bool>(json.data) ? "true" : "false");
            break;
        case Type::Number:
            to_redis_string(pipe, std::get<double>(json.data));
            break;
        case Type::String:
            to_redis_string(pipe, std::get<std::string>(json.data));
            break;
        case Type::Array:
            for (const auto &val : std::get<std::vector<qb::redis::json_value>>(json.data)) {
                to_redis_string(pipe, val);
            }
            break;
        case Type::Object:
            for (const auto &[key, val] : std::get<qb::unordered_map<std::string, qb::redis::json_value>>(json.data)) {
                to_redis_string(pipe, key);
                to_redis_string(pipe, val);
            }
            break;
    }
    return true;
}

inline bool
to_redis_string(qb::allocator::pipe<char> &pipe, qb::json const &json) {
    if (json.is_null()) {
        to_redis_string(pipe, std::string("null"));
    } else if (json.is_boolean()) {
        to_redis_string(pipe, std::string(json.get<bool>() ? "true" : "false"));
    } else if (json.is_number()) {
        if (json.is_number_integer()) {
            // Both JSON integer subtypes satisfy is_number_integer(). Keep the
            // native signed/unsigned domain and format without a string temporary.
            char       buf[std::numeric_limits<qb::json::number_unsigned_t>::digits10 + 2];
            const auto formatted = json.is_number_unsigned() ? std::to_chars(buf, buf + sizeof(buf), json.get<qb::json::number_unsigned_t>())
                                                             : std::to_chars(buf, buf + sizeof(buf), json.get<qb::json::number_integer_t>());
            if (formatted.ec != std::errc{}) [[unlikely]]
                throw Error("Cannot serialize JSON integer argument");
            to_redis_string(pipe, std::string_view{buf, static_cast<std::size_t>(formatted.ptr - buf)});
        } else {
            to_redis_string(pipe, json.get<double>());
        }
    } else if (json.is_string()) {
        to_redis_string(pipe, json.get<std::string>());
    } else if (json.is_array()) {
        for (const auto &val : json) {
            to_redis_string(pipe, val);
        }
    } else if (json.is_object()) {
        for (auto it = json.begin(); it != json.end(); ++it) {
            to_redis_string(pipe, std::string(it.key()));
            to_redis_string(pipe, it.value());
        }
    }
    return true;
}

// ============================================================================
// Argument counting for custom types
// ============================================================================

inline std::size_t
redis_count(qb::redis::score const &) {
    return 1;
}
inline std::size_t
redis_count(qb::redis::score_member const &) {
    return 2;
}
inline std::size_t
redis_count(qb::redis::search_result const &sr) {
    return 1 + sr.fields.size() + sr.values.size();
}
inline std::size_t
redis_count(qb::redis::cluster_node const &) {
    return 1;
}
inline std::size_t
redis_count(qb::redis::memory_info const &) {
    return 0;
}
inline std::size_t
redis_count(qb::redis::geo_pos const &) {
    return 2;
}
inline std::size_t
redis_count(qb::redis::stream_id const &) {
    return 1;
}

inline std::size_t
redis_count(qb::redis::json_value const &json) {
    using Type = qb::redis::json_value::Type;

    switch (json.type) {
        case Type::Null:
        case Type::Boolean:
        case Type::Number:
        case Type::String:
            return 1;
        case Type::Array: {
            const auto &arr   = std::get<std::vector<qb::redis::json_value>>(json.data);
            std::size_t count = 0;
            for (const auto &val : arr) {
                count += redis_count(val);
            }
            return count;
        }
        case Type::Object: {
            const auto &obj   = std::get<qb::unordered_map<std::string, qb::redis::json_value>>(json.data);
            std::size_t count = 0;
            for (const auto &[key, val] : obj) {
                count += 1; // key
                count += redis_count(val);
            }
            return count;
        }
    }
    return 0;
}

namespace detail {
template <typename T>
struct fixed_redis_count : std::integral_constant<std::size_t, 0> {};
template <typename T>
requires std::is_arithmetic_v<T>
struct fixed_redis_count<T> : std::integral_constant<std::size_t, 1> {};
template <>
struct fixed_redis_count<std::string> : std::integral_constant<std::size_t, 1> {};
template <>
struct fixed_redis_count<std::string_view> : std::integral_constant<std::size_t, 1> {};
template <>
struct fixed_redis_count<const char *> : std::integral_constant<std::size_t, 1> {};
template <>
struct fixed_redis_count<std::vector<char>> : std::integral_constant<std::size_t, 1> {};
template <>
struct fixed_redis_count<score> : std::integral_constant<std::size_t, 1> {};
template <>
struct fixed_redis_count<score_member> : std::integral_constant<std::size_t, 2> {};
template <>
struct fixed_redis_count<cluster_node> : std::integral_constant<std::size_t, 1> {};
template <>
struct fixed_redis_count<geo_pos> : std::integral_constant<std::size_t, 2> {};
template <>
struct fixed_redis_count<stream_id> : std::integral_constant<std::size_t, 1> {};
template <typename A, typename B>
struct fixed_redis_count<std::pair<A, B>>
    : std::integral_constant<std::size_t,
                             (fixed_redis_count<std::remove_cv_t<A>>::value != 0 && fixed_redis_count<std::remove_cv_t<B>>::value != 0)
                                 ? fixed_redis_count<std::remove_cv_t<A>>::value + fixed_redis_count<std::remove_cv_t<B>>::value
                                 : 0> {};
template <typename... Args>
struct fixed_redis_count<std::tuple<Args...>>
    : std::integral_constant<std::size_t, (((fixed_redis_count<std::remove_cv_t<Args>>::value != 0) && ...)
                                               ? (fixed_redis_count<std::remove_cv_t<Args>>::value + ... + 0)
                                               : 0)> {};
} // namespace detail

template <typename... Args>
[[nodiscard]] std::size_t redis_count(std::tuple<Args...> const &);
template <typename A, typename B>
[[nodiscard]] std::size_t redis_count(std::pair<A, B> const &);
template <typename T>
[[nodiscard]] std::size_t redis_count(std::optional<T> const &);
template <typename T>
requires qb::is_container<T>::value
[[nodiscard]] std::size_t redis_count(T const &);

template <typename... Args>
[[nodiscard]] std::size_t
redis_count(std::tuple<Args...> const &tuple) {
    return std::apply([](auto const &...items) { return (redis_count(items) + ... + 0); }, tuple);
}

template <typename A, typename B>
[[nodiscard]] std::size_t
redis_count(std::pair<A, B> const &pair) {
    return redis_count(pair.first) + redis_count(pair.second);
}

template <typename T>
[[nodiscard]] std::size_t
redis_count(std::optional<T> const &opt) {
    return opt ? redis_count(*opt) : 0;
}

template <typename T>
requires qb::is_container<T>::value
[[nodiscard]] std::size_t
redis_count(T const &cnt) {
    // Preserve constant-time counting for homogeneous fixed-arity containers.
    constexpr auto per_element = detail::fixed_redis_count<std::remove_cv_t<typename T::value_type>>::value;
    if constexpr (per_element != 0) {
        return per_element * cnt.size();
    } else {
        std::size_t count = 0;
        for (auto const &item : cnt)
            count += redis_count(item);
        return count;
    }
}

// ============================================================================
// Arguments kept until a command is written
// ============================================================================

namespace detail {
/// Whether a T holds text it does not own: a C string or a view, alone or inside the argument.
template <typename T>
struct borrows_text : std::false_type {};
template <>
struct borrows_text<char *> : std::true_type {};
template <>
struct borrows_text<const char *> : std::true_type {};
template <>
struct borrows_text<std::string_view> : std::true_type {};
template <typename T>
struct borrows_text<std::optional<T>> : borrows_text<std::remove_cv_t<T>> {};
template <typename A, typename B>
struct borrows_text<std::pair<A, B>> : std::disjunction<borrows_text<std::remove_cv_t<A>>, borrows_text<std::remove_cv_t<B>>> {};
template <typename... Args>
struct borrows_text<std::tuple<Args...>> : std::disjunction<borrows_text<std::remove_cv_t<Args>>...> {};
template <typename T>
requires(qb::container<T> && !std::is_same_v<typename T::value_type, T>) // a json is a container of itself
struct borrows_text<T> : borrows_text<std::remove_cv_t<typename T::value_type>> {};

/**
 * @brief An argument as an awaitable command keeps it: by value, and any text it only pointed at copied.
 * @details The callback form writes its arguments inside the call, while the caller's text is there. An awaitable writes
 *          them when it is awaited, which the program may do long after: nobody would own a literal's pointer or a view
 *          until then but the awaitable.
 */
template <typename T>
[[nodiscard]] auto
kept_argument(T &&argument) {
    using Kept = std::decay_t<T>;
    if constexpr (!borrows_text<Kept>::value) {
        return Kept(std::forward<T>(argument));
    } else if constexpr (std::is_pointer_v<Kept>) {
        const char *const text = argument;
        return text ? std::string{text} : std::string{}; // to_redis_string() writes a null pointer as an empty string
    } else if constexpr (std::is_same_v<Kept, std::string_view>) {
        return std::string{argument};
    } else if constexpr (qb::container<Kept>) {
        std::vector<decltype(kept_argument(*argument.begin()))> kept;
        for (const auto &element : argument)
            kept.push_back(kept_argument(element));
        return kept;
    } else if constexpr (requires { argument.has_value(); }) {
        std::optional<decltype(kept_argument(*argument))> kept;
        if (argument.has_value())
            kept.emplace(kept_argument(*argument));
        return kept;
    } else { // a pair or a tuple: a tuple writes the same words
        return std::apply([](const auto &...elements) { return std::make_tuple(kept_argument(elements)...); }, argument);
    }
}
} // namespace detail

// ============================================================================
// put_in_pipe - main command serialization
// ============================================================================

template <typename... Args>
void
put_in_pipe(qb::allocator::pipe<char> &pipe, Args &&...args) {
    pipe << '*' << (redis_count(std::forward<Args>(args)) + ...) << "\r\n";
    // COMMA fold, deliberately not `&&`. The array header above is computed from redis_count();
    // if serialization could stop early, the header would still count the arguments that were
    // never written, and RESP has no resynchronisation point — the client's reply FIFO would be
    // permanently misaligned against the server's. Every to_redis_string overload returns true
    // today (all 20 of them), so `&&` happened to be harmless, but it made a silent
    // command-truncation one `return false` away. A comma fold cannot short-circuit.
    (to_redis_string(pipe, std::forward<Args>(args)), ...);
}

// ============================================================================
// Reply template for typed results
// ============================================================================

template <typename T>
struct is_optional_like : std::false_type {};
template <typename U>
struct is_optional_like<std::optional<U>> : std::true_type {};

/**
 * @struct Reply
 * @brief Typed wrapper for Redis command results
 *
 * Holds success flag, parsed result, raw parser::Value, and error message.
 *
 * A reply that is a temporary -- `(co_await redis.get(k)).result()`, `(co_await redis.send_oneway(...)).error()` -- gives
 * what it holds by value, moved out of it: `result()`, `value()`, `error()` and `raw()` return a reference, and
 * `attributes()` a pointer, only of a reply that has a name. What pointed into a temporary would not outlive the statement
 * (Huly QB-1284).
 * @tparam T The parsed result type
 */
template <typename T>
struct Reply {
    bool        _ok{};
    T           _result{};
    reply_ptr   _raw{};
    std::string _error{}; ///< owned string – never a dangling view

    [[nodiscard]] bool &
    ok() noexcept {
        return _ok;
    }
    [[nodiscard]] bool
    ok() const noexcept {
        return _ok;
    }

    /// Boolean context: true if command succeeded (no Redis error).
    [[nodiscard]] explicit
    operator bool() const noexcept {
        return _ok;
    }

    /// Access the parsed result value: by reference of a reply that has a name, by value of a temporary one.
    [[nodiscard]] T &
    result() & {
        return _result;
    }
    [[nodiscard]] T const &
    result() const & {
        return _result;
    }
    /// Of a temporary reply: the value itself, moved out -- `for (auto &m : (co_await redis.smembers(k)).result())` and
    /// `auto const &v = (co_await redis.get(k)).result();` read an object of their own.
    [[nodiscard]] T
    result() && {
        return std::move(_result);
    }
    [[nodiscard]] T
    result() const && {
        return _result;
    }

    /// Alias for result() – preferred in new code.
    [[nodiscard]] T &
    value() & {
        return _result;
    }
    [[nodiscard]] T const &
    value() const & {
        return _result;
    }
    [[nodiscard]] T
    value() && {
        return std::move(_result);
    }
    [[nodiscard]] T
    value() const && {
        return _result;
    }

    /// Returns the value if ok() and (for optional) has_value(); otherwise default_value. The
    /// return type is the VALUE type on every path (T::value_type for an optional T, else T), so a
    /// literal default converts: `r.value_or("")`, `r.value_or(-1)`. Each `return` used to deduce
    /// its own type, and those literal forms -- the ones every doc teaches -- did not instantiate.
    template <typename U>
    [[nodiscard]] auto
    value_or(U &&default_value) const {
        if constexpr (is_optional_like<T>::value) {
            using V = typename T::value_type;
            return (_ok && _result.has_value()) ? V(*_result) : V(std::forward<U>(default_value));
        } else
            return _ok ? T(_result) : T(std::forward<U>(default_value));
    }

    /// Gives access to the original raw parser::Value that was received.
    /// Needed where the sub-replies are only accessible through the raw
    /// array, as after exec<pipeline_result>().
    [[nodiscard]] reply_ptr &
    raw() & noexcept {
        return _raw;
    }
    [[nodiscard]] reply_ptr const &
    raw() const & noexcept {
        return _raw;
    }
    /// Of a temporary reply: the value itself, moved out (Huly QB-1308). A const one could only lend it: a Value has no copy.
    [[nodiscard]] reply_ptr
    raw() && noexcept {
        return std::move(_raw);
    }
    reply_ptr raw() const && = delete;

    /// Borrow the outermost RESP3 metadata map, or nullptr when absent.
    /// The map belongs to raw(); nested attribute blocks are not merged.
    [[nodiscard]] const parser::Map *
    attributes() const & noexcept {
        return _raw && _raw->is_attribute() ? &_raw->as_attribute().data : nullptr;
    }
    /// Of a temporary reply: the map itself, moved out, or nothing when absent (Huly QB-1308).
    [[nodiscard]] std::optional<parser::Map>
    attributes() && noexcept {
        if (!_raw || !_raw->is_attribute())
            return std::nullopt;
        return std::move(_raw->as_attribute().data);
    }
    std::optional<parser::Map> attributes() const && = delete;

    /// Why the command failed; empty on success. By reference of a reply that has a name.
    [[nodiscard]] std::string &
    error() & noexcept {
        return _error;
    }
    [[nodiscard]] std::string const &
    error() const & noexcept {
        return _error;
    }
    /// Of a temporary reply: the text itself, moved out -- `auto const &why = (co_await redis.get(k)).error();` reads a
    /// string of its own, as qbm-pgsql's `Reply::error() &&` gives its error (Huly QB-1284).
    [[nodiscard]] std::string
    error() && noexcept {
        return std::move(_error);
    }
    [[nodiscard]] std::string
    error() const && {
        return _error;
    }
};

// ============================================================================
// Reply handler interface - Modern C++20/23 with ownership semantics
// ============================================================================

namespace detail {
/**
 * @brief What a function keeps of a callable it calls after it has returned (Huly QB-1284).
 *
 * A callable given as a temporary or by `std::move` is moved in. One given by name is copied: the caller's object may
 * be gone before the answer -- a lambda named in a function that returns; in an actor, almost every call. `std::ref`
 * shares the caller's object. A const name is kept const. Kept by reference, as through 3.3.0, to be kept alive or
 * moved in: a name whose type cannot be built from it (a function is one), so that what compiled compiles; and one
 * whose class is polymorphic and not final, for a copy could be a slice. Only for a function that kept a reference to
 * every name through 3.3.0: one that copied there keeps `std::decay_t`. The same text in qb and the three modules.
 */
template <typename F>
using kept_callable_t =
    std::conditional_t<std::is_lvalue_reference_v<F>
                           && (!std::is_constructible_v<std::remove_reference_t<F>, F>
                               || (std::is_polymorphic_v<std::remove_cvref_t<F>> && !std::is_final_v<std::remove_cvref_t<F>>) ),
                       F, std::remove_reference_t<F>>;

/**
 * @brief The life of the client a callable is given to, held while the call moves that callable to where it is kept.
 * @details A callable may own the last reference to that client, and it may end inside the call: a standard library may end
 *          a small callable of a `std::function` as it moves it, and a temporary of the call ends with it. A call takes this
 *          first, moves the callable, then asks before it reads or writes the client again. Once the client is gone, the
 *          callable is dropped uncalled, as those the client held. A callable that does nothing when it ends costs nothing.
 * @tparam F The callable's type as a forwarding reference deduced it.
 */
template <typename F>
class client_life {
    static constexpr bool watched = !ends_quietly_v<std::decay_t<F>>;

    std::shared_ptr<bool> _alive; ///< null when there is nothing to watch, or a class of the application gives no token

public:
    /// Of the client, or of the view or the handshake's handle that stands for it.
    template <typename Client>
    explicit client_life(Client const &client) noexcept {
        if constexpr (watched && requires { client.life_(); })
            _alive = client.life_();
    }

    [[nodiscard]] explicit
    operator bool() const noexcept {
        return !_alive || *_alive;
    }
};

/// Whether `Client` is an object that stands for a client -- a view of it, a handshake's handle -- and may end before the
/// commands given to it are answered.
template <typename Client>
inline constexpr bool stands_for_client_v = false;

/// The client a command of several round trips goes on with: by value when it stands for another, its own by reference.
template <typename Client>
using kept_client_t = std::conditional_t<stands_for_client_v<Client>, Client, Client &>;

/// What an awaitable keeps of a view or of a handshake's handle until it is awaited: its own copy, and it writes through the
/// command group of that copy. The copy is written through from a closure that may be const: it is the awaitable's alone.
template <typename Group, typename Client>
class awaited_view {
    mutable Client _client;

public:
    explicit awaited_view(Client const &client)
        : _client(client) {}

    [[nodiscard]] Group *
    operator->() const noexcept {
        return &_client;
    }
};

/**
 * @brief What the awaitable form of a command group keeps to write through, once it is awaited (Huly QB-1284).
 * @details An awaitable writes its command when it is awaited, which the program may do in a later statement. A client
 *          outlives its commands: its group is kept by its address, as `this` was. What stands for a client may not --
 *          `auto get = redis.following_redirects(nodes).get("k");` ends its view with that statement -- and the awaitable
 *          keeps a copy of it (`awaited_view`). The client behind a view, and the pool it resolves through, must still live.
 */
template <template <typename> class Group, typename Client>
[[nodiscard]] auto
awaited_on(Group<Client> *group) {
    if constexpr (stands_for_client_v<Client>)
        return awaited_view<Group<Client>, Client>{static_cast<Client const &>(*group)};
    else
        return group;
}
} // namespace detail

namespace detail {
/// Ends a handler with the scope of its last call, the call that throws included.
template <typename Handler>
class handler_end {
    Handler         &_handler;
    ended_callables *_ended; ///< null: not its last call

public:
    handler_end(Handler &handler, ended_callables *ended) noexcept
        : _handler(handler)
        , _ended(ended) {}
    handler_end(handler_end const &)            = delete;
    handler_end &operator=(handler_end const &) = delete;
    ~handler_end() {
        if (_ended)
            _handler.end(*_ended);
    }
};
} // namespace detail

/**
 * @class IReply
 * @brief Abstract interface for handling Redis reply callbacks
 *
 * Implementations receive ownership of the parsed reply via unique_ptr.
 */
class IReply {
public:
    IReply()          = default;
    virtual ~IReply() = default;
    // Takes ownership of the reply via unique_ptr
    virtual void operator()(std::unique_ptr<ReplyValue> reply) = 0;
    // Fail the pending command with an explicit reason (timeout, deadline, …).
    // Default routes through the disconnect path; concrete handlers override
    // to surface the domain-specific message instead of "disconnected".
    virtual void
    fail(const std::string &reason) {
        (void) reason;
        operator()(nullptr);
    }
    /// Fail a command no octet of which left the client -- refused, or held and failed while it waited: fail() by default.
    /// For a handler that tells its caller whether sending again is safe (a one-way batch's): what is failed any other
    /// way may have reached the server.
    virtual void
    fail_unsent(const std::string &reason) {
        fail(reason);
    }
    /// The command is over: this handler, which its owner has released, ends -- once the client's read is over, if it reads.
    virtual void
    end(detail::ended_callables &) noexcept {
        delete this;
    }
    /// operator() for a reply read from the server, then end() with `ended`; null: it is called again.
    virtual void
    complete(std::unique_ptr<ReplyValue> &reply, detail::ended_callables *ended) {
        const detail::handler_end<IReply> end{*this, ended};
        operator()(std::move(reply));
    }
};

namespace detail {
/// A handler whose callable may release something of the application's as it ends.
class ending_reply
    : public IReply
    , public ended_callable {
    void
    let_go_() noexcept final {
        delete this;
    }

public:
    void
    end(ended_callables &ended) noexcept final {
        ended.take(*this);
    }
};
/// What the handler of a callable kept as an F derives from.
template <typename F>
using reply_of_t = std::conditional_t<ends_quietly_v<F>, IReply, ending_reply>;
} // namespace detail

namespace detail {
/// The text of a failure -- a text, or what makes one --, for whoever is told of it, and by nobody else: its command is off
/// the queue, its link is gone. Were the memory of the text refused, it says so, in words a string holds in place (Huly
/// QB-1284).
template <typename Source>
[[nodiscard]] std::string
told_text(Source const &source) noexcept {
    try {
        if constexpr (std::is_invocable_v<Source const &>)
            return source();
        else
            return std::string{source};
    } catch (std::bad_alloc const &refused) {
        return refused.what();
    }
}
} // namespace detail

/**
 * @class TReply
 * @brief Concrete reply handler that invokes a callback with Reply<T>
 * @tparam Func Callback type (invocable with Reply<T>&&), kept as `detail::kept_callable_t` says
 * @tparam T Expected result type for parsing
 */
template <typename Func, typename T>
class TReply final : public detail::reply_of_t<detail::kept_callable_t<Func>> {
    detail::kept_callable_t<Func> func;

public:
    explicit TReply(Func &&func)
        : func(std::forward<Func>(func)) {}

    ~TReply() override = default;

    void
    fail(const std::string &reason) final {
        func(Reply<T>{false, {}, nullptr, detail::told_text(reason)});
    }

    void
    operator()(std::unique_ptr<ReplyValue> raw) final {
        if (raw == nullptr)
            fail("disconnected");
        else
            complete(raw, nullptr);
    }

    void
    complete(reply_ptr &raw, detail::ended_callables *ended) final {
        const detail::handler_end<TReply> end{*this, ended};
        if (raw->is_attribute()) [[unlikely]] {
            dispatch_attributed(raw);
            return;
        }

        if (raw->is_error()) {
            // Read before raw is moved: the arguments below are.
            auto err_msg = detail::told_text([&raw] { return raw->get_error_message(); });
            func(Reply<T>{false, {}, std::move(raw), std::move(err_msg)});
            return;
        }

        // User callbacks run outside the decode catch: a throwing callback is
        // contained by the dispatch boundary, never delivered a second Reply.
        func(decode(raw));
    }

private:
    QB_NOINLINE void
    dispatch_attributed(reply_ptr &raw) {
        // Keep attributed dispatch and its reply lifetime on the cold path.
        // The stored callback is still invoked outside the decoder's catches.
        func(decode<true>(raw));
    }

    // Return a prvalue so decoding constructs the callback's Reply directly,
    // without moving T through an intermediate optional and destroying it.
    template <bool Attributed = false>
    [[nodiscard]] static Reply<T>
    decode(reply_ptr &raw) {
        try {
            if constexpr (Attributed) {
                const auto &value = reply::unwrap_attributes(*raw);
                if (value.is_error()) {
                    auto message = detail::told_text([&value] { return value.get_error_message(); });
                    return Reply<T>{false, {}, std::move(raw), std::move(message)};
                }
                return Reply<T>{true, parse<T>(value), std::move(raw), {}};
            } else {
                // operator() already excluded attributes before entering this
                // private path. Keep the public parser customization seam.
                [[maybe_unused]] const bool not_attributed = !raw->is_attribute();
                QB_ASSUME(not_attributed);
                return Reply<T>{true, parse<T>(*raw), std::move(raw), {}};
            }
        } catch (const Error &e) {
            // Catch all qb::redis::Error subclasses (ProtoError, CommandError, etc.)
            // e.what() is valid only for the lifetime of e, so copy it now.
            return Reply<T>{false, {}, std::move(raw), detail::told_text(e.what())};
        } catch (const std::exception &e) {
            // A non-redis exception from decoding — e.g. std::bad_alloc / std::length_error while
            // materializing a large (but within-limit) reply under memory pressure — is NOT a
            // qb::redis::Error. It must still be turned into a failed Reply here: this handler was
            // already popped from the reply FIFO before being invoked, so letting the exception
            // escape (it is only logged at the libev dispatch boundary) means func() never runs and
            // the caller's callback / awaiting coroutine is NEVER resolved — a silent hang.
            return Reply<T>{false, {}, std::move(raw), detail::told_text(e.what())};
        } catch (...) {
            return Reply<T>{false, {}, std::move(raw), "unknown reply-decode error"};
        }
    }
};

/**
 * @brief Resolve a command's callback with a client-side failure WITHOUT sending a frame.
 *
 * Argument guards (empty variadic pack, empty required key/member set) must reject a call that
 * would otherwise put a malformed command on the wire (`DEL` with no keys, `SADD key` with no
 * members, …). A bare `return derived();` does that but NEVER invokes @p func — so the callback
 * silently never fires and, on the coroutine form, the awaiter parks forever waiting for a reply
 * that was never sent (a hang). This invokes @p func with a failed `Reply<Ret>` carrying @p reason,
 * so the callback fires and the coroutine resumes with `.ok() == false` — uniform across every
 * argument guard.
 *
 * @tparam Ret The command's decoded reply type (`Reply<Ret>`).
 * @param func The command's reply callback.
 * @param reason Human-readable rejection reason surfaced in `reply.error()`.
 */
template <typename Ret, typename Func>
inline void
fail_client(Func &&func, const char *reason) {
    std::forward<Func>(func)(Reply<Ret>{false, {}, nullptr, reason});
}

namespace reply {
// The command-local decoding tag of command_info() (Huly QB-653), a sibling of role_json_reply:
// COMMAND INFO's positional entries become named JSON objects inside TReply's decode boundary.
struct command_info_json_reply {
    qb::json value;
};
[[nodiscard]] command_info_json_reply parse(ParseTag<command_info_json_reply>, const ReplyValue &reply);
} // namespace reply

namespace detail {
/**
 * @brief The callback of a command whose answer is decoded by a tag of its own and handed to the application as JSON.
 * @details A class, as present_answer, not a closure that captures the callable: MSVC moves the initialiser of a capture
 *          once more into its closure, and a const callable, which nothing moves from, is copied there.
 * @tparam Func The application's callable, as a forwarding reference deduced it.
 * @tparam Tag  What the command decodes: its `value` is the JSON.
 */
template <typename Func, typename Tag>
class json_answer {
    kept_callable_t<Func> _func;

public:
    explicit json_answer(Func &&func)
        : _func(std::forward<Func>(func)) {}

    void
    operator()(Reply<Tag> &&reply) {
        _func(Reply<qb::json>{reply.ok(), std::move(reply.result().value), std::move(reply.raw()), std::move(reply.error())});
    }
};

/// The callback nil_as_default() makes: `T{}` where the server answered nil.
template <typename Func, typename T>
class present_answer {
    kept_callable_t<Func> _func;

public:
    explicit present_answer(Func &&func)
        : _func(std::forward<Func>(func)) {}

    void
    operator()(Reply<std::optional<T>> &&reply) {
        _func(Reply<T>{reply.ok(), std::move(reply.result()).value_or(T{}), std::move(reply.raw()), std::move(reply.error())});
    }
};
} // namespace detail

/**
 * @brief Adapt a callback typed for `Reply<T>` to a command decoded as `std::optional<T>`, delivering
 *        a nil reply as a value-initialised @p T (an empty vector, zero).
 *
 * For commands whose 3.x reply type predates the nil Redis answers for a missing key -- counted
 * `LPOP` / `RPOP`, `MEMORY USAGE` (Huly QB-655). Decoding `std::optional<T>` makes that nil a
 * success instead of a decode failure, and the callback keeps its `Reply<T>`; `raw()` still holds
 * the server's nil for a caller that must tell it apart. A failure keeps its reason and raw reply.
 *
 * @tparam T The value type the callback receives in `Reply<T>`.
 * @param func The command's reply callback, kept as a command keeps it (`detail::kept_callable_t`).
 */
template <typename T, typename Func>
[[nodiscard]] auto
nil_as_default(Func &&func) {
    return detail::present_answer<Func, T>{std::forward<Func>(func)};
}

} // namespace qb::redis

#endif // QBM_REDIS_REPLY_H
