/**
 * @file qbm/redis/parser/parser.h
 * @brief Streaming RESP2/RESP3 wire-protocol parser.
 *
 * Feed bytes to @ref qb::redis::parser::RespParser and drain one or all complete replies.
 * An incomplete reply retains its bytes, open aggregates and position in the current line or payload.
 * Use @ref qb::redis::parser::parse for a single input and @ref qb::redis::parser::ParserConfig
 * for protocol selection and per-value limits.
 *
 *            SPDX-License-Identifier: Apache-2.0
 *
 * @author qb - C++ Actor Framework
 * @copyright Copyright (c) 2011-2026 qb - isndev (cpp.actor)
 * Licensed under the Apache License, Version 2.0 (http://www.apache.org/licenses/LICENSE-2.0)
 * @ingroup Redis
 */
#ifndef QBM_REDIS_PARSER_PARSER_H
#define QBM_REDIS_PARSER_PARSER_H

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <utility>

#include "buffer.h"
#include "types.h"

namespace qb::redis::parser {

// ============================================================================
// Parser configuration
// ============================================================================

/// Protocol selection and per-value limits. These do not bound total decoded storage.
struct ParserConfig {
    ProtocolVersion protocol_version  = ProtocolVersion::RESP3; ///< Wire protocol to accept.
    size_t          max_nesting_depth = 64;                     ///< Max aggregate nesting depth.
    size_t          max_bulk_size     = 512 * 1024 * 1024;      ///< Max bulk payload bytes (512 MiB).
    size_t          max_array_size    = 1'000'000;              ///< Max aggregate element count.
    bool            strict_mode       = false;                  ///< One-shot parse(): reject bytes after the value.
};

/// As in 3.3.0, request at most 4096 slots on the initial descent, even for a million children.
/// A slot holds a pointer or a key/value pair. A header alone needs no speculative reservation.
/// With default depth, 64 nested `*1000000\r\n` headers (640 bytes) need more input.
/// A 65th such header requires a child past the depth limit.
constexpr size_t MAX_AGGREGATE_RESERVE = 4096;

namespace detail {
/// Offsets from the current reply's first byte. Only a probed integer can have a saved number.
struct LineScan {
    size_t                 next = 0;
    size_t                 end  = 0;
    std::optional<int64_t> integer;
    bool                   valid_big_number = false;
};

[[nodiscard]] inline bool           valid_big_number(std::string_view line) noexcept;
[[nodiscard]] inline ParseErrorCode fixed_terminator(const ViewBuffer &view) noexcept;
[[nodiscard]] inline ParseErrorCode boolean_byte(const ViewBuffer &view) noexcept;

template <typename Size = size_t>
[[nodiscard]] constexpr std::optional<Size>   checked_size(int64_t length, size_t limit,
                                                           int64_t room = std::numeric_limits<int64_t>::max()) noexcept;
[[nodiscard]] constexpr std::optional<size_t> bulk_payload_size(int64_t length, size_t limit, size_t at) noexcept;
[[nodiscard]] constexpr size_t                resumed_capacity(size_t size, size_t owed, size_t fit) noexcept;
} // namespace detail

// ============================================================================
// Parser state
// ============================================================================

/** @brief Internal parser state-machine states. */
enum class State {
    READY,             ///< Waiting for a type byte.
    PARSING_LENGTH,    ///< Parsing the length line (bulk/aggregate types).
    PARSING_SIMPLE,    ///< Parsing simple-type data.
    PARSING_BULK,      ///< Parsing bulk data.
    PARSING_AGGREGATE, ///< Parsing aggregate elements.
    COMPLETE,          ///< A complete value is available.
    /** Parser hit a fatal error (not `ERROR` — Windows headers define that macro). */
    FAULT
};

// ============================================================================
// Main RESP parser - streaming capable
// ============================================================================

/**
 * @class RespParser
 * @brief Streaming RESP2/RESP3 parser for async I/O.
 *
 * Decoding takes amortized linear work per reply when each nonempty feed is drained.
 * Each line search resumes at the first untested CR candidate. A single call can validate or
 * copy a whole line, copy a bulk, grow a vector or release all children on failure.
 * Only @ref parse_all() sets FAULT on a protocol error. Returned values own their data.
 */
class RespParser {
public:
    /**
     * @brief Construct a parser with the given configuration.
     * @param config Limits and protocol options (defaults to RESP3 with the
     *               default size limits).
     */
    explicit RespParser(const ParserConfig &config = {})
        : _config(config)
        , _state(State::READY)
        , _resume(0) {}

    /** @brief Reset the parser to its initial state and discard buffered bytes. */
    void
    reset() {
        forget_partial_value(); // the state returns to READY, a fault included
        _told = false;
        _buffer.reset();
    }

    /** @brief Current state-machine state. */
    [[nodiscard]] State
    state() const noexcept {
        return _state;
    }
    /** @brief @return `true` in READY, including after a probe finds an error. */
    [[nodiscard]] bool
    is_ready() const noexcept {
        return _state == State::READY;
    }
    /** @brief @return `true` if a complete value is available. */
    [[nodiscard]] bool
    is_complete() const noexcept {
        return _state == State::COMPLETE;
    }
    /** @brief @return `true` if the parser has faulted on a protocol error. */
    [[nodiscard]] bool
    has_error() const noexcept {
        return _state == State::FAULT;
    }
    /** @brief @return `true` while a value is being decoded (mid-frame). */
    [[nodiscard]] bool
    is_parsing() const noexcept {
        return _state != State::READY && _state != State::COMPLETE && _state != State::FAULT;
    }

    /**
     * @brief Append raw wire bytes to the internal buffer.
     * @param data Bytes to buffer, never those @ref unparsed_data() shows (InputBuffer::append()).
     * @return `true` on success, `false` if the parser has faulted or the
     *         buffer could not grow.
     */
    bool
    feed(std::string_view data) {
        if (has_error())
            return false;
        return _buffer.append(std::span<const char>(data.data(), data.size()));
    }

    /**
     * @brief Append raw wire bytes to the internal buffer (span overload).
     *
     * Explicitly constrained to `std::span<const char>` to avoid ambiguity with
     * the @ref feed(std::string_view) overload.
     *
     * @tparam T Must be `std::span<const char>`.
     * @param data Bytes to buffer, never those @ref unparsed_data() shows (InputBuffer::append()).
     * @return `true` on success, `false` if the parser has faulted or the
     *         buffer could not grow.
     */
    template <typename T>
    requires std::same_as<T, std::span<const char>>
    bool
    feed(T data) {
        if (has_error())
            return false;
        return _buffer.append(data);
    }

    /**
     * @brief Try to parse a single complete value from buffered bytes.
     *
     * Success consumes just this reply. Incomplete input and protocol errors consume no bytes.
     * The input storage stays in place. The decoded value, saved frames or diagnostic may allocate.
     * A protocol error leaves a nonfaulted parser READY. See @ref parse_all() for batch faults.
     * @return An owning value, INCOMPLETE_DATA if the reply needs more bytes, or a protocol error: the same
     *         one each time it is asked, until reset().
     */
    template <typename Abi = ParseResult<Value>>
    [[nodiscard]] ParseResult<Value>
    parse() {
        if (!has_error())
            return try_parse_from_view(); // the buffered bytes are one run, decoded where they are
        auto fault = make_parse_error(ParseErrorCode::PROTOCOL_ERROR, "Parser in error state");
        _told      = true; // once the error is built: an allocation that throws has told nothing
        return fault;
    }

    /**
     * @brief Parse every complete value currently buffered.
     *
     * The result contains all complete replies before the first incomplete or invalid one.
     * On return, only the bytes of those complete replies are consumed. The remaining bytes
     * stay in the input buffer. Incomplete input keeps the current decode for the next call.
     * A protocol error sets FAULT and subsequent feeds fail until reset.
     *
     * This call leaves input storage in place. The result vector and its values can allocate,
     * as can saved frames and diagnostics. If an allocation throws, all bytes from this call
     * are still buffered for retry.
     *
     * @see has_error() for the difference between incomplete and invalid input.
     * @return The complete replies, in order, possibly none.
     */
    template <typename Abi = ParseResult<Value>>
    [[nodiscard]] std::vector<Value>
    parse_all() {
        std::vector<Value> results;
        size_t             taken = 0; // the bytes of the values in `results`, released once they are all there
        // The buffered bytes are one run: decoded where they are, nothing is moved first.

        while (true) {
            auto span = _buffer.readable_span().subspan(taken);
            if (span.empty())
                break;

            ViewBuffer view(span);
            Value      value;
            const Step step = resume_value(view, value);

            if (step != Step::done) {
                // INCOMPLETE_DATA: keep the bytes; the next call resumes the value.
                // Any other code is a fatal protocol error — fault the parser so
                // the driver tears the connection down instead of re-parsing the
                // same corrupt byte forever (a silent permanent stall).
                if (step == Step::failed) {
                    _failure.reset();
                    _state = State::FAULT;
                }
                break;
            }

            // A value whose push_back throws keeps its bytes buffered: nothing is consumed before the return.
            results.push_back(std::move(value));
            taken += view.position();
        }
        _buffer.consume(taken);
        return results;
    }

    /**
     * @brief Check whether the next @ref parse() can deliver a value or error.
     *
     * A probe continues decoding and caches the result or the information needed to deliver it.
     * For standalone scalar lines, 3.3.0 only looked for CRLF. This call also validates numbers
     * and keeps the line end or value. As in 3.3.0, a status string allocation can fail on
     * delivery by parse() or parse_all(), never on the probe.
     *
     * This const operation updates decode state. Do not call concurrently on one parser. It never changes
     * input storage or sets FAULT.
     *
     * After a protocol error it answers true until parse() has told that error once, and false after, until
     * reset(); parse() still answers the error each time it is asked. So a loop that calls parse() while this
     * answers true hears the error once and ends.
     * @return True if parse() has a value, or an error it has not told yet, to answer.
     */
    template <typename Abi = ParseResult<Value>>
    [[nodiscard]] bool
    has_complete_value() const {
        if (_state == State::COMPLETE || has_error() || _told) // a fault too is an answer, until parse() has told it:
            return !_told;                                     // the error consumes nothing, a loop would find it for ever
        if (_buffer.empty())
            return false;

        // Shared decoding modifies only mutable members. The input and configuration remain const.
        auto      &self = const_cast<RespParser &>(*this);
        ViewBuffer view(_buffer.readable_span());
        if (!_held) {
            if (const Answer answer = self.answer_line(view); answer != Answer::decode)
                return answer == Answer::ready;
        }
        Value      value;
        const Step step = self.resume_value(view, value);
        if (step != Step::done) // an error is kept, as a value is
            return step == Step::failed && keep_error();

        _ready.emplace(std::move(value));
        _ready_bytes = view.position();
        _held        = true;
        _state       = State::COMPLETE;
        return true;
    }

    /** @brief @return Every byte buffered, one run: valid until the next feed(), or compact() of held bytes. */
    [[nodiscard]] std::span<const char>
    unparsed_data() const {
        return _buffer.readable_span();
    }

    /** @brief InputBuffer::compact(): every buffered byte to the front, at each call; the storage stays. */
    void
    compact() {
        _buffer.compact();
    }

private:
    // The decode's status: the value is written where its caller says, a protocol error to _failure, and the public
    // call builds its result from them. In lower case, as Answer: platform headers have macros DONE, FAILED, YES, NO.
    enum class Step : unsigned char {
        done,  ///< The value is written (or, for expect_crlf(), the CRLF consumed).
        more,  ///< More bytes are needed: INCOMPLETE_DATA at the public calls.
        failed ///< A protocol error, in _failure.
    };

    QB_NOINLINE QB_COLD Step
    fail(ParseErrorCode code) noexcept {
        _failure.emplace(code);
        return Step::failed;
    }

    QB_NOINLINE QB_COLD Step
    fail(ParseErrorCode code, std::string_view message) {
        _failure.emplace(code, message);
        return Step::failed;
    }

    // The protocol error the decode wrote, handed out: told, and not kept. Its name is the language mode's, as its type.
    template <typename Abi = unexpected<ParseError>>
    [[nodiscard]] QB_NOINLINE QB_COLD unexpected<ParseError>
                                      take_failure() noexcept {
        unexpected<ParseError> failure(std::move(*_failure));
        _failure.reset();
        _told = true;
        return failure;
    }

    // Parse one value from the contiguous buffer, where its bytes are, without
    // destroying any bytes on failure. The previous "buffered" fallback path
    // (extract_line/extract_bytes directly off the InputBuffer) consumed bytes
    // before knowing whether the value was complete, silently corrupting the
    // stream on INCOMPLETE_DATA; this view pass over the one run replaces it.
    template <typename Abi = ParseResult<Value>>
    [[nodiscard]] ParseResult<Value>
    try_parse_from_view() {
        auto span1 = _buffer.readable_span();
        if (span1.empty()) {
            return detail::error_without_message(ParseErrorCode::INCOMPLETE_DATA);
        }

        ViewBuffer view(span1);
        Value      value;
        const Step step = resume_value(view, value);
        if (step == Step::done) {
            // Success - consume the value's bytes, from its first.
            _buffer.consume(view.position());
            return make_parse_result(std::move(value));
        }
        if (step == Step::more)
            return detail::error_without_message(ParseErrorCode::INCOMPLETE_DATA);
        return take_failure();
    }

    /**
     * @brief Strictly consume the CRLF terminator that must follow fixed-length
     *        payloads (`$`, `!`, `=`) and single-byte types (`_`, `#`).
     *
     * Distinguishes the two failure modes that a bare `skip_crlf()` conflates:
     * fewer than two bytes available is INCOMPLETE_DATA (retry later), while
     * two available bytes that are not "\r\n" is a fatal PROTOCOL_ERROR —
     * treating it as incomplete would stall the connection forever waiting for
     * bytes that can never make the terminator valid.
     */
    [[nodiscard]] Step
    expect_crlf(ViewBuffer &view) {
        const auto code = detail::fixed_terminator(view);
        if (code == ParseErrorCode::INCOMPLETE_DATA)
            return Step::more;
        if (code != ParseErrorCode::OK)
            return fail(code, "Expected CRLF terminator");
        view.consume(2);
        return Step::done;
    }

    // Parse value from view buffer
    template <typename Abi = ParseResult<Value>>
    [[nodiscard]] Step
    parse_value(ViewBuffer &view, size_t depth, Value &out) {
        if (depth > _config.max_nesting_depth) {
            return fail(ParseErrorCode::NESTING_TOO_DEEP);
        }

        auto type_opt = view.peek();
        if (!type_opt) {
            return Step::more;
        }

        char type = *type_opt;

        if (!is_valid_type_prefix(type)) {
            return fail(ParseErrorCode::INVALID_TYPE, qb::format_message("Invalid type prefix: ", type));
        }

        // Check RESP3 types in RESP2 mode
        if (_config.protocol_version == ProtocolVersion::RESP2 && is_resp3_type(type)) {
            return fail(ParseErrorCode::INVALID_TYPE, qb::format_message("RESP3 type not allowed in RESP2 mode: ", type));
        }

        view.consume(1); // Consume type byte

        // Handle simple types that don't have length prefix
        switch (type) {
            case type_id::NULL_:
                return parse_null(view, out);
            case type_id::BOOLEAN:
                return parse_boolean(view, out);
            case type_id::SIMPLE_STRING:
                return parse_simple_string(view, out);
            case type_id::SIMPLE_ERROR:
                return parse_simple_error(view, out);
            case type_id::INTEGER:
                return parse_integer(view, out);
            case type_id::DOUBLE:
                return parse_double(view, out);
            case type_id::BIG_NUMBER:
                return parse_big_number(view, out);
            default:
                // Aggregate or bulk types need length
                break;
        }

        // Parse length line
        auto line_opt = line_of(view);
        if (!line_opt) {
            return Step::more;
        }

        return parse_bulk_or_aggregate(type, *line_opt, view, depth, out);
    }

    // Parse null: _\r\n
    template <typename Abi = ParseResult<Value>>
    [[nodiscard]] Step
    parse_null(ViewBuffer &view, Value &out) {
        if (const Step step = expect_crlf(view); step != Step::done) {
            return step;
        }
        out.emplace<Null>();
        return Step::done;
    }

    // Parse boolean: #t\r\n or #f\r\n
    template <typename Abi = ParseResult<Value>>
    [[nodiscard]] Step
    parse_boolean(ViewBuffer &view, Value &out) {
        const auto code = detail::boolean_byte(view);
        if (code == ParseErrorCode::INCOMPLETE_DATA)
            return Step::more;
        if (code != ParseErrorCode::OK)
            return fail(code, qb::format_message("Invalid boolean value: ", *view.peek()));

        const bool value = *view.peek() == 't';
        view.consume(1);

        if (const Step step = expect_crlf(view); step != Step::done) {
            return step;
        }

        out.emplace<Boolean>(Boolean{value});
        return Step::done;
    }

    // Parse simple string: +...\r\n
    template <typename Abi = ParseResult<Value>>
    [[nodiscard]] Step
    parse_simple_string(ViewBuffer &view, Value &out) {
        auto line_opt = line_of(view);
        if (!line_opt) {
            return Step::more;
        }

        out.emplace<SimpleString>(SimpleString{std::string(*line_opt)});
        return Step::done;
    }

    // Parse simple error: -...\r\n
    template <typename Abi = ParseResult<Value>>
    [[nodiscard]] Step
    parse_simple_error(ViewBuffer &view, Value &out) {
        auto line_opt = line_of(view);
        if (!line_opt) {
            return Step::more;
        }

        // Parse prefix (first word)
        auto        space_pos = line_opt->find(' ');
        std::string prefix;
        std::string message;

        if (space_pos == std::string_view::npos) {
            prefix = std::string(*line_opt);
        } else {
            prefix  = std::string(line_opt->substr(0, space_pos));
            message = std::string(line_opt->substr(space_pos + 1));
        }

        out.emplace<SimpleError>(SimpleError{std::move(prefix), std::move(message)});
        return Step::done;
    }

    // Parse integer: :[+-]?\d+\r\n
    template <typename Abi = ParseResult<Value>>
    [[nodiscard]] Step
    parse_integer(ViewBuffer &view, Value &out) {
        const bool probed   = _line_scan.end != 0;
        auto       line_opt = line_of(view);
        if (!line_opt) {
            return Step::more;
        }

        if (probed && _line_scan.integer) {
            out.emplace<Integer>(Integer{*_line_scan.integer});
            _line_scan.integer.reset();
            return Step::done;
        }
        int64_t value = 0;
        if (probed || !parse_integer(*line_opt, value)) {
            return fail(ParseErrorCode::INVALID_INTEGER, qb::format_message("Invalid integer: ", *line_opt));
        }

        out.emplace<Integer>(Integer{value});
        return Step::done;
    }

    // Parse double: ,[+-]?\d*\.?\d*(e[+-]?\d+)?\r\n
    template <typename Abi = ParseResult<Value>>
    [[nodiscard]] Step
    parse_double(ViewBuffer &view, Value &out) {
        const bool invalid  = _line_scan.end != 0; // A successful probe stores the Double in _ready.
        auto       line_opt = line_of(view);
        if (!line_opt) {
            return Step::more;
        }

        double value = 0.0;
        if (invalid || !parse_double(*line_opt, value)) {
            return fail(ParseErrorCode::INVALID_DOUBLE, qb::format_message("Invalid double: ", *line_opt));
        }

        out.emplace<Double>(Double{value});
        return Step::done;
    }

    // Parse big number: ([+-]?\d+)\r\n
    template <typename Abi = ParseResult<Value>>
    [[nodiscard]] Step
    parse_big_number(ViewBuffer &view, Value &out) {
        // A probe that saved an end has already checked the digits.
        // Delivery still owns the original spelling or reports the error.
        const bool probed = _line_scan.end != 0;
        const auto line   = line_of(view);
        if (!line)
            return Step::more;
        if (line->empty())
            return fail(ParseErrorCode::INVALID_BIG_NUMBER, "Empty big number");
        if (!(probed ? _line_scan.valid_big_number : detail::valid_big_number(*line)))
            return fail(ParseErrorCode::INVALID_BIG_NUMBER, "Big number contains non-digit characters");

        out.emplace<BigNumber>(BigNumber{std::string(*line), line->front() == '-'});
        return Step::done;
    }

    // Parse bulk or aggregate types
    template <typename Abi = ParseResult<Value>>
    [[nodiscard]] Step
    parse_bulk_or_aggregate(char type, std::string_view length_str, ViewBuffer &view, size_t depth, Value &out) {
        int64_t len = 0;
        if (!parse_integer(length_str, len)) {
            return fail(ParseErrorCode::INVALID_LENGTH, qb::format_message("Invalid length: ", length_str));
        }

        // As in 3.3.0 only -1 is null. Reject any other negative before checking the size.
        if (len == -1) {
            out.emplace<Null>();
            return Step::done;
        }
        if (len < 0) {
            return fail(ParseErrorCode::INVALID_LENGTH, qb::format_message("Negative length is not a valid null marker: ", len));
        }

        switch (type) {
            case type_id::BULK_STRING:
                return parse_bulk_string(len, view, out);
            case type_id::BULK_ERROR:
                return parse_bulk_error(len, view, out);
            case type_id::VERBATIM_STRING:
                return parse_verbatim_string(len, view, out);
            case type_id::ARRAY:
                return parse_array(len, view, depth, out);
            case type_id::SET:
                return parse_set(len, view, depth, out);
            case type_id::PUSH:
                return parse_push(len, view, depth, out);
            case type_id::MAP:
                return parse_map(len, view, depth, out);
            case type_id::ATTRIBUTE:
                return parse_attribute(len, view, depth, out);
            default:
                return fail(ParseErrorCode::INVALID_TYPE);
        }
    }

    // Parse bulk string: $N\r\n<data>\r\n
    template <typename Abi = ParseResult<Value>>
    [[nodiscard]] Step
    parse_bulk_string(int64_t len, ViewBuffer &view, Value &out) {
        const auto size = detail::bulk_payload_size(len, _config.max_bulk_size, view.position());
        if (!size)
            return fail(ParseErrorCode::BUFFER_OVERFLOW, "Bulk string too large");

        auto data_opt = view.extract_bytes_view(*size);
        if (!data_opt) {
            return owe_payload(type_id::BULK_STRING, len, view.position());
        }

        if (const Step step = expect_crlf(view); step != Step::done) {
            return owe_payload_or(step, type_id::BULK_STRING, len, view.position() - *size);
        }

        out.emplace<BulkString>(BulkString{std::string(*data_opt)});
        return Step::done;
    }

    // Parse bulk error: !N\r\n<error>\r\n
    template <typename Abi = ParseResult<Value>>
    [[nodiscard]] Step
    parse_bulk_error(int64_t len, ViewBuffer &view, Value &out) {
        const auto size = detail::bulk_payload_size(len, _config.max_bulk_size, view.position());
        if (!size)
            return fail(ParseErrorCode::BUFFER_OVERFLOW, "Bulk error payload too large");

        auto data_opt = view.extract_bytes_view(*size);
        if (!data_opt) {
            return owe_payload(type_id::BULK_ERROR, len, view.position());
        }

        if (const Step step = expect_crlf(view); step != Step::done) {
            return owe_payload_or(step, type_id::BULK_ERROR, len, view.position() - *size);
        }

        // Parse prefix and message
        auto        space_pos = data_opt->find(' ');
        std::string prefix;
        std::string message;

        if (space_pos == std::string::npos) {
            prefix = std::move(*data_opt);
        } else {
            prefix  = data_opt->substr(0, space_pos);
            message = data_opt->substr(space_pos + 1);
        }

        out.emplace<BulkError>(BulkError{std::move(prefix), std::move(message)});
        return Step::done;
    }

    // Parse verbatim string: =N\r\n<encoding>:<data>\r\n
    template <typename Abi = ParseResult<Value>>
    [[nodiscard]] Step
    parse_verbatim_string(int64_t len, ViewBuffer &view, Value &out) {
        if (len < 4) // Three encoding bytes and a colon.
            return fail(ParseErrorCode::INVALID_VERBATIM_FORMAT, "Verbatim string too short");
        const auto size = detail::bulk_payload_size(len, _config.max_bulk_size, view.position());
        if (!size)
            return fail(ParseErrorCode::BUFFER_OVERFLOW, "Verbatim string too large");

        auto data_opt = view.extract_bytes_view(*size);
        if (!data_opt) {
            return owe_payload(type_id::VERBATIM_STRING, len, view.position());
        }

        if (const Step step = expect_crlf(view); step != Step::done) {
            return owe_payload_or(step, type_id::VERBATIM_STRING, len, view.position() - *size);
        }

        // Find colon separator
        auto colon_pos = data_opt->find(':');
        if (colon_pos != 3) {
            return fail(ParseErrorCode::INVALID_VERBATIM_FORMAT, "Verbatim string encoding must be 3 characters");
        }

        VerbatimString result;
        std::memcpy(result.encoding, data_opt->data(), 3);
        result.value = data_opt->substr(4);

        out.emplace<VerbatimString>(std::move(result));
        return Step::done;
    }

    // Reserve on receipt of the first full element or pair. Otherwise a header alone (or
    // a partial first child) would allocate a vector only for keep_children() to drop it.
    // For maps the pending key lives separately until its value arrives. Attribute metadata
    // follows the same rule, and the decorated value never uses a metadata slot.
    //
    // Parse array: *N\r\n<elements...>
    template <typename Abi = ParseResult<Value>>
    [[nodiscard]] Step
    parse_array(int64_t length, ViewBuffer &view, size_t depth, Value &out) {
        const auto checked = detail::checked_size(length, _config.max_array_size);
        if (!checked)
            return fail(ParseErrorCode::BUFFER_OVERFLOW, "Array too large");
        const size_t count = *checked;

        Array result;

        Value elem;
        for (size_t i = 0; i < count; ++i) {
            if (const Step step = parse_child(view, depth + 1, elem); step != Step::done) {
                return keep_elements(type_id::ARRAY, depth, count - i, result.elements, step);
            }
            if (i == 0)
                result.elements.reserve(std::min(count, MAX_AGGREGATE_RESERVE));
            result.elements.push_back(std::make_unique<Value>(std::move(elem)));
        }

        out.emplace<Array>(std::move(result));
        return Step::done;
    }

    // Parse set: ~N\r\n<elements...>
    template <typename Abi = ParseResult<Value>>
    [[nodiscard]] Step
    parse_set(int64_t length, ViewBuffer &view, size_t depth, Value &out) {
        const auto checked = detail::checked_size(length, _config.max_array_size);
        if (!checked)
            return fail(ParseErrorCode::BUFFER_OVERFLOW, "Set too large");
        const size_t count = *checked;

        Set result;

        Value elem;
        for (size_t i = 0; i < count; ++i) {
            if (const Step step = parse_child(view, depth + 1, elem); step != Step::done) {
                return keep_elements(type_id::SET, depth, count - i, result.elements, step);
            }
            if (i == 0)
                result.elements.reserve(std::min(count, MAX_AGGREGATE_RESERVE));
            result.elements.push_back(std::make_unique<Value>(std::move(elem)));
        }

        out.emplace<Set>(std::move(result));
        return Step::done;
    }

    // Parse push: >N\r\n<elements...>
    template <typename Abi = ParseResult<Value>>
    [[nodiscard]] Step
    parse_push(int64_t length, ViewBuffer &view, size_t depth, Value &out) {
        const auto checked = detail::checked_size(length, _config.max_array_size);
        if (!checked)
            return fail(ParseErrorCode::BUFFER_OVERFLOW, "Push too large");
        const size_t count = *checked;

        Push result;

        Value elem;
        for (size_t i = 0; i < count; ++i) {
            if (const Step step = parse_child(view, depth + 1, elem); step != Step::done) {
                return keep_elements(type_id::PUSH, depth, count - i, result.elements, step);
            }
            if (i == 0)
                result.elements.reserve(std::min(count, MAX_AGGREGATE_RESERVE));
            result.elements.push_back(std::make_unique<Value>(std::move(elem)));
        }

        out.emplace<Push>(std::move(result));
        return Step::done;
    }

    // Parse map: %N\r\n<key1><value1><key2><value2>...
    template <typename Abi = ParseResult<Value>>
    [[nodiscard]] Step
    parse_map(int64_t length, ViewBuffer &view, size_t depth, Value &out) {
        const auto checked = detail::checked_size(length, _config.max_array_size / 2);
        if (!checked)
            return fail(ParseErrorCode::BUFFER_OVERFLOW, "Map too large");
        const size_t count = *checked;

        Map result;

        Value key, val;
        for (size_t i = 0; i < count; ++i) {
            if (const Step step = parse_child(view, depth + 1, key); step != Step::done) {
                return keep_entries(type_id::MAP, depth, 2 * (count - i), result.entries, nullptr, step);
            }

            if (const Step step = parse_child(view, depth + 1, val); step != Step::done) {
                return keep_entries(type_id::MAP, depth, 2 * (count - i) - 1, result.entries, &key, step);
            }

            if (i == 0)
                result.entries.reserve(std::min(count, MAX_AGGREGATE_RESERVE));
            result.entries.emplace_back(std::make_unique<Value>(std::move(key)), std::make_unique<Value>(std::move(val)));
        }

        out.emplace<Map>(std::move(result));
        return Step::done;
    }

    // Parse attribute: |N\r\n<key1><value1>...<keyN><valueN><actual-reply>
    //
    // Per the RESP3 spec the attribute block PRECEDES the real reply.
    // We must parse both the N metadata pairs AND the following value so
    // that the whole thing is returned as a single logical Value.
    template <typename Abi = ParseResult<Value>>
    [[nodiscard]] Step
    parse_attribute(int64_t length, ViewBuffer &view, size_t depth, Value &out) {
        const auto checked = detail::checked_size(length, _config.max_array_size / 2);
        if (!checked)
            return fail(ParseErrorCode::BUFFER_OVERFLOW, "Attribute too large");
        const size_t count = *checked;

        Attribute result;

        Value key, val;
        for (size_t i = 0; i < count; ++i) {
            if (const Step step = parse_child(view, depth + 1, key); step != Step::done)
                return keep_entries(type_id::ATTRIBUTE, depth, 2 * (count - i) + 1, result.data.entries, nullptr, step);

            if (const Step step = parse_child(view, depth + 1, val); step != Step::done)
                return keep_entries(type_id::ATTRIBUTE, depth, 2 * (count - i), result.data.entries, &key, step);

            if (i == 0)
                result.data.entries.reserve(std::min(count, MAX_AGGREGATE_RESERVE));
            result.data.entries.emplace_back(std::make_unique<Value>(std::move(key)), std::make_unique<Value>(std::move(val)));
        }

        // Parse the actual reply that the attribute decorates. Recurse at depth+1
        // (like the key/value entries above): a RESP3 attribute legally decorates
        // another value, so a chain of attributes is nesting and MUST be bounded by
        // max_nesting_depth. Recursing at the same depth here let an attribute chain
        // bypass the depth guard entirely and exhaust the stack (DoS from a hostile
        // or MITM'd server).
        if (const Step step = parse_child(view, depth + 1, key); step != Step::done)
            return keep_entries(type_id::ATTRIBUTE, depth, 1, result.data.entries, nullptr, step);
        result.value = std::make_unique<Value>(std::move(key));

        out.emplace<Attribute>(std::move(result));
        return Step::done;
    }

    // Helper: parse integer from string
    [[nodiscard]] static bool
    parse_integer(std::string_view str, int64_t &out) {
        if (str.empty())
            return false;

        size_t pos      = 0;
        bool   negative = false;

        if (str[0] == '-') {
            negative = true;
            pos      = 1;
        } else if (str[0] == '+') {
            pos = 1;
        }

        if (pos >= str.size())
            return false;

        // Special case: INT64_MIN (-9223372036854775808)
        // This is the only case where abs(value) > INT64_MAX
        if (negative && str.substr(pos) == "9223372036854775808") {
            out = std::numeric_limits<int64_t>::min();
            return true;
        }

        int64_t value = 0;
        for (; pos < str.size(); ++pos) {
            char c = str[pos];
            if (c < '0' || c > '9')
                return false;

            // Check overflow for positive values
            if (value > (std::numeric_limits<int64_t>::max() - (c - '0')) / 10) {
                return false;
            }

            value = value * 10 + (c - '0');
        }

        out = negative ? -value : value;
        return true;
    }

    // Helper: parse double from string (handles inf, -inf, nan).
    // Uses std::from_chars exclusively: locale-independent and faster than stod.
    [[nodiscard]] static bool
    parse_double(std::string_view str, double &out) {
        if (str == "inf" || str == "+inf") {
            out = std::numeric_limits<double>::infinity();
            return true;
        }
        if (str == "-inf") {
            out = -std::numeric_limits<double>::infinity();
            return true;
        }
        if (str == "nan") {
            out = std::numeric_limits<double>::quiet_NaN();
            return true;
        }

        double value   = 0.0;
        auto [ptr, ec] = std::from_chars(str.data(), str.data() + str.size(), value, std::chars_format::general);
        // Both the parse itself and full consumption of the string must succeed.
        if (ec != std::errc{} || ptr != str.data() + str.size())
            return false;
        out = value;
        return true;
    }

    // Offsets are relative to the beginning of the current reply, even for a batch. No saved state
    // points into input storage. feed() can relocate it between calls.
    //
    // A partial aggregate unwinds into _stack. The innermost child records its offset in _noted.
    // On resumption _resume identifies that child or the first byte of a pending payload. If an
    // allocation fails in this path, discard the frames and restart from the buffered bytes.
    static constexpr size_t NO_OFFSET = static_cast<size_t>(-1); ///< No offset noted.

    /// An aggregate a value opened and whose children are not all decoded yet.
    struct Frame {
        char                                                                   type;     ///< Its type byte.
        size_t                                                                 depth;    ///< Its own nesting depth.
        size_t                                                                 owed;     ///< Children still to decode.
        std::vector<std::unique_ptr<Value>>                                    elements; ///< An array's, a set's, a push's.
        std::vector<std::pair<std::unique_ptr<Value>, std::unique_ptr<Value>>> entries;  ///< A map's, an attribute's.
        std::unique_ptr<Value> pending; ///< A key waiting for its value, or the value an attribute decorates.
    };

    // Entry points call this with a nonempty view of one reply and any following bytes.
    //
    // _held selects the owning continuation. That path can have decoded children, a bulk
    // length, a completed value or an error. It always clears its state on delivery.
    //
    // A standalone scalar or length line needs only _line_scan. Keep this path independent
    // of the frame stack, including the first time a short reply crosses a read boundary.
    // line_of() consumes a saved end before any later line in the same view can use it.
    template <typename Abi = ParseResult<Value>>
    [[nodiscard]] QB_GNU_ALWAYS_INLINE Step
    resume_value(ViewBuffer &view, Value &out) {
        if (_held)
            return resume_held(view, out);

        if (_state != State::FAULT) // A batch can retry a faulted reply and throw while rebuilding the error.
            _state = State::READY;

        // These RESP2 line types need neither a protocol nor a depth check at the top level.
        const char type = view.data()[0];
        if (type == type_id::SIMPLE_STRING || type == type_id::SIMPLE_ERROR || type == type_id::INTEGER) {
            view.consume(1);
            const Step step = type == type_id::SIMPLE_STRING  ? parse_simple_string(view, out)
                              : type == type_id::SIMPLE_ERROR ? parse_simple_error(view, out)
                                                              : parse_integer(view, out);
            if (step == Step::more)
                _state = State::PARSING_SIMPLE;
            return step;
        }

        const Step step = parse_value(view, 0, out);
        if (step == Step::more)
            hold_first(view);
        return step;
    }

    // The held value, continued: the value has_complete_value() decoded, or the owed bulk payload or the line not ended,
    // then the children each open aggregate owes, innermost first; _resume moves to where each child starts.
    template <typename Abi = ParseResult<Value>>
    [[nodiscard]] QB_NOINLINE auto
    resume_held(ViewBuffer &view, Value &out) -> Step try {
        if (_error) [[unlikely]] { // the protocol error has_complete_value() found: handed out, not decoded again
            _failure.emplace(std::move(*_error));
            forget_partial_value();
            return Step::failed;
        }
        if (_state == State::COMPLETE) {
            view.consume(_ready_bytes);
            out = std::move(*_ready);
            forget_partial_value();
            return Step::done;
        }
        view.consume(_resume);
        std::optional<Value> done; // a value this call completed, for the innermost open aggregate
        if (_bulk_type != 0) {
            // Owed by count: nothing of the payload is read before all of it and its CRLF are buffered.
            if (static_cast<int64_t>(view.remaining()) < _bulk_len + 2)
                return Step::more;
            const bool alone = _stack.empty(); // the value itself: decoded where the caller wants it
            if (const Step step = parse_owed_payload(view, alone ? out : done.emplace()); step != Step::done) {
                forget_partial_value(); // a wrong terminator: nothing kept, as when the reply arrives whole
                return step;
            }
            _bulk_type = 0;
            if (alone) {
                forget_partial_value();
                return Step::done;
            }
        }
        while (!done || !_stack.empty()) {
            if (done) {
                if (!take_child(_stack.back(), std::move(*done), view.remaining())) {
                    done.reset();
                    continue;
                }
                done.emplace(finish(_stack.back()));
                _stack.pop_back();
                continue;
            }
            const size_t open = _stack.size();
            _resume           = view.position();
            // The value itself, no aggregate open, is decoded where the caller wants it, not moved through `done`.
            const Step step = parse_value(view, open == 0 ? 0 : _stack.back().depth + 1, open == 0 ? out : done.emplace());
            if (step != Step::done) {
                if (step == Step::more)
                    hold(view, open, _resume);
                else
                    forget_partial_value(); // an error keeps nothing, as when the reply arrives whole
                return step;
            }
            if (open == 0) {
                forget_partial_value();
                return Step::done;
            }
        }
        out = std::move(*done);
        forget_partial_value();
        return Step::done;
    } catch (...) {
        forget_partial_value();
        throw;
    }

    // The cursor starts just after the type. Search from the first untested CR candidate, retaining a
    // trailing byte until its successor arrives. A probe can also leave the exact end for delivery.
    QB_GNU_ALWAYS_INLINE auto
    line_of(ViewBuffer &view) noexcept -> std::optional<std::string_view> {
        const size_t start = view.position();
        size_t       end   = _line_scan.end;
        if (end == 0) {
            // start can exceed next, e.g. if the previous read ended at the type byte.
            // A miss must leave view at start so the aggregate can still note its child.
            ViewBuffer suffix(view.data());
            suffix.consume(std::max(start, _line_scan.next));
            const auto crlf = suffix.find_crlf();
            if (!crlf) {
                _line_scan.next = view.size() - 1;
                return std::nullopt;
            }
            end             = suffix.position() + *crlf;
            _line_scan.next = 0;
        } else {
            _line_scan.end = 0;
        }
        view.consume(end + 2 - start);
        return std::string_view(view.data().data() + start, end - start);
    }

    // An aggregate's child. Where it starts is noted when it is the innermost value found incomplete.
    template <typename Abi = ParseResult<Value>>
    [[nodiscard]] Step
    parse_child(ViewBuffer &view, size_t depth, Value &out) {
        const size_t at   = view.position();
        const Step   step = parse_value(view, depth, out);
        if (step == Step::more && _noted == NO_OFFSET) [[unlikely]]
            _noted = at;
        return step;
    }

    // A child of an array, a set or a push is incomplete: the aggregate is kept with the children it has.
    template <typename Abi = ParseResult<Value>>
    [[nodiscard]] QB_NOINLINE QB_COLD Step
    keep_elements(char type, size_t depth, size_t owed, std::vector<std::unique_ptr<Value>> &elements, Step child) try {
        if (child == Step::more) {
            Frame frame{type, depth, owed, {}, {}, nullptr};
            keep_children(elements, frame.elements);
            _stack.push_back(std::move(frame));
        }
        return child;
    } catch (...) {
        forget_partial_value();
        throw;
    }

    // A child of a map or an attribute is incomplete: the aggregate is kept with its entries and a key that waits.
    template <typename Abi = ParseResult<Value>>
    [[nodiscard]] QB_NOINLINE QB_COLD Step
    keep_entries(char type, size_t depth, size_t owed, std::vector<std::pair<std::unique_ptr<Value>, std::unique_ptr<Value>>> &entries,
                 Value *key, Step child) try {
        if (child == Step::more) {
            Frame frame{type, depth, owed, {}, {}, key ? std::make_unique<Value>(std::move(*key)) : nullptr};
            keep_children(entries, frame.entries);
            _stack.push_back(std::move(frame));
        }
        return child;
    } catch (...) {
        forget_partial_value();
        throw;
    }

    // Replacement request when discarding a speculative reservation on the first hold.
    static constexpr size_t
    kept_capacity(size_t children) noexcept {
        size_t capacity = children == 0 ? 0 : 1;
        while (capacity < children)
            capacity *= 2;
        return capacity;
    }

    // Transfer the vector when its capacity is at most twice its size. Otherwise request the next
    // power of two for the children actually received. A resumed frame never repeats this trim.
    template <typename Children>
    static void
    keep_children(Children &from, Children &into) {
        if (from.capacity() <= 2 * from.size()) {
            into = std::move(from);
            return;
        }
        into.reserve(kept_capacity(from.size()));
        for (auto &child : from)
            into.push_back(std::move(child));
    }

    // A bulk payload not all buffered: its type and length are kept; a later call waits for it by count.
    QB_NOINLINE QB_COLD Step
    owe_payload(char type, int64_t len, size_t at) noexcept {
        _bulk_type = type;
        _bulk_len  = len;
        _noted     = at;
        return Step::more;
    }

    // The payload is all there but its CRLF is not (more: owed by count), or the CRLF is wrong (failed, as written).
    QB_NOINLINE QB_COLD Step
    owe_payload_or(Step crlf, char type, int64_t len, size_t at) noexcept {
        if (crlf == Step::more)
            return owe_payload(type, len, at);
        return crlf;
    }

    // The owed payload, now buffered with its CRLF.
    template <typename Abi = ParseResult<Value>>
    [[nodiscard]] Step
    parse_owed_payload(ViewBuffer &view, Value &out) {
        const auto len = _bulk_len;
        if (_bulk_type == type_id::BULK_ERROR)
            return parse_bulk_error(len, view, out);
        if (_bulk_type == type_id::VERBATIM_STRING)
            return parse_verbatim_string(len, view, out);
        return parse_bulk_string(len, view, out);
    }

    // A partial child or bulk payload records its offset. A standalone line needs only its search cursor.
    void
    hold_first(const ViewBuffer &view) noexcept {
        if (_noted == NO_OFFSET)
            _state = continued_by(view.data()[0]);
        else
            hold(view, 0, 0);
    }

    // A value turned out incomplete: the aggregates its decode saved (from `open` on, innermost first) are put
    // outermost first, and where and what the next call continues is noted. It allocates nothing.
    void
    hold(const ViewBuffer &view, size_t open, size_t fallback) noexcept {
        const auto data = view.data();
        std::reverse(_stack.begin() + static_cast<std::ptrdiff_t>(open), _stack.end());
        _resume = _noted != NO_OFFSET ? _noted : fallback;
        _noted  = NO_OFFSET;
        if (_bulk_type != 0) {
            _state = State::PARSING_BULK;
        } else if (_resume >= data.size()) { // the next byte continues an aggregate: the next child has no buffered byte
            _state = State::PARSING_AGGREGATE;
        } else {
            _state = continued_by(data[_resume]);
        }
        _held = true;
    }

    // What the next byte continues in a value of type byte `type` that is not ended: its length line, or its line.
    static constexpr State
    continued_by(char type) noexcept {
        switch (type) {
            case type_id::BULK_STRING:
            case type_id::BULK_ERROR:
            case type_id::VERBATIM_STRING:
            case type_id::ARRAY:
            case type_id::SET:
            case type_id::PUSH:
            case type_id::MAP:
            case type_id::ATTRIBUTE:
                return State::PARSING_LENGTH;
            default:
                return State::PARSING_SIMPLE;
        }
    }

    /// The fewest bytes a value takes on the wire (`+\r\n`, `_\r\n`): the children a run of bytes can hold, at most.
    static constexpr size_t MIN_VALUE_BYTES = 3;

    // A resumed vector grows only when full. A slot holds one element or one key/value pair.
    template <typename Children>
    static void
    room_for(Children &children, size_t owed, size_t fit) {
        if (children.size() < children.capacity()) [[likely]]
            return;
        children.reserve(detail::resumed_capacity(children.size(), owed, fit));
    }

    // Hands a decoded child to an open aggregate, `readable` bytes left after it to decode; true once the aggregate has
    // every child. A map owes its entries' keys and values (2 a pair), an attribute those and the value it decorates.
    static bool
    take_child(Frame &frame, Value &&child, size_t readable) {
        auto owned = std::make_unique<Value>(std::move(child));
        if (frame.type == type_id::MAP || (frame.type == type_id::ATTRIBUTE && frame.owed > 1)) {
            if (frame.pending) {
                const size_t entries = frame.type == type_id::MAP ? (frame.owed + 1) / 2 : frame.owed / 2; // this one's included
                room_for(frame.entries, entries, readable / (2 * MIN_VALUE_BYTES));
                frame.entries.emplace_back(std::move(frame.pending), std::move(owned));
            } else {
                frame.pending = std::move(owned);
            }
        } else if (frame.type == type_id::ATTRIBUTE) {
            frame.pending = std::move(owned); // the value the attribute decorates, after its entries
        } else {
            room_for(frame.elements, frame.owed, readable / MIN_VALUE_BYTES);
            frame.elements.push_back(std::move(owned));
        }
        return --frame.owed == 0;
    }

    // The value of an aggregate that has every child.
    static Value
    finish(Frame &frame) {
        switch (frame.type) {
            case type_id::ARRAY:
                return Value(Array{std::move(frame.elements)});
            case type_id::SET:
                return Value(Set{std::move(frame.elements)});
            case type_id::PUSH:
                return Value(Push{std::move(frame.elements)});
            case type_id::MAP:
                return Value(Map{std::move(frame.entries)});
            default: {
                Attribute attribute;
                attribute.data.entries = std::move(frame.entries);
                attribute.value        = std::move(frame.pending);
                return Value(std::move(attribute));
            }
        }
    }

    enum class Answer : unsigned char {
        decode,  ///< A length-prefixed value or an unknown type needs the general decoder.
        partial, ///< Incomplete scalar.
        ready    ///< A value or a protocol error is available.
    };

    // A scalar probe in 3.3.0 allocates neither text nor a diagnostic. Check the framing and
    // validate now, but defer those allocations to parse() or parse_all(). A saved end with
    // READY denotes an invalid line. A second probe can return immediately in either state.
    QB_GNU_ALWAYS_INLINE Answer
    answer_line(ViewBuffer view) {
        const char type = view.data()[0];
        if (type != type_id::SIMPLE_STRING && type != type_id::SIMPLE_ERROR && type != type_id::INTEGER) {
            if (type != type_id::DOUBLE && type != type_id::BIG_NUMBER && type != type_id::BOOLEAN && type != type_id::NULL_)
                return Answer::decode;
            if (_config.protocol_version == ProtocolVersion::RESP2)
                return Answer::ready; // Disallowed type. Delivery reports it at the type byte.

            // Fixed-width scalars have no delimiter search. An invalid boolean is decidable
            // as soon as its byte arrives. A wrong terminator needs both bytes.
            if (type == type_id::BOOLEAN || type == type_id::NULL_) {
                view.consume(1);
                auto code = ParseErrorCode::OK;
                if (type == type_id::BOOLEAN) {
                    code = detail::boolean_byte(view);
                    view.consume(1);
                }
                if (code == ParseErrorCode::OK)
                    code = detail::fixed_terminator(view);
                if (code == ParseErrorCode::INCOMPLETE_DATA) {
                    _state = State::PARSING_SIMPLE;
                    return Answer::partial;
                }
                _state = code == ParseErrorCode::OK ? State::COMPLETE : State::READY;
                return Answer::ready;
            }
        }
        // COMPLETE is handled at entry to has_complete_value(). An end here is
        // therefore the end of a malformed number from a previous probe.
        if (_line_scan.end != 0)
            return Answer::ready;

        view.consume(1);
        const auto line = line_of(view);
        if (!line) {
            _state = State::PARSING_SIMPLE;
            return Answer::partial;
        }

        _line_scan.end = view.position() - 2;
        _state         = State::COMPLETE;
        if (type == type_id::INTEGER) {
            int64_t value = 0;
            if (parse_integer(*line, value))
                _line_scan.integer = value;
            else
                _state = State::READY;
        } else if (type == type_id::DOUBLE) {
            // A Double is already an owning result. On conversion failure the
            // original line is still needed for the error message.
            double value = 0.0;
            if (parse_double(*line, value)) {
                _ready.emplace(value);
                _ready_bytes   = view.position();
                _held          = true;
                _line_scan.end = 0;
            } else {
                _state = State::READY;
            }
        } else if (type == type_id::BIG_NUMBER) {
            _line_scan.valid_big_number = detail::valid_big_number(*line);
            if (!_line_scan.valid_big_number)
                _state = State::READY;
        }
        return Answer::ready;
    }

    // A diagnostic already built by the general decoder during a probe.
    bool
    keep_error() const noexcept {
        _error.emplace(std::move(*_failure));
        _failure.reset();
        _held = true;
        return true;
    }

    // No part of a value is held any more: the next call starts a value at the first buffered byte.
    void
    forget_partial_value() noexcept {
        _stack.clear();
        _ready.reset();
        _error.reset();
        _held        = false;
        _resume      = 0;
        _line_scan   = {};
        _noted       = NO_OFFSET;
        _bulk_type   = 0;
        _bulk_len    = 0;
        _ready_bytes = 0;
        _state       = State::READY;
    }

public:
    /**
     * @brief Take another parser's configuration, buffered bytes and the part of a value it holds: this parser
     *        continues that value where the other left it.
     * @param other Left a new parser of its configuration: no byte buffered, no part of a value held, READY -- a
     *              faulted one too. Its buffer has no storage until its next feed() (InputBuffer's moved-from state).
     */
    RespParser(RespParser &&other) noexcept
        : _config(other._config)
        , _state(other._state)
        , _resume(other._resume)
        , _buffer(std::move(other._buffer))
        , _stack(std::move(other._stack))
        , _ready(std::move(other._ready))
        , _error(std::move(other._error))
        , _failure(std::move(other._failure))
        , _ready_bytes(other._ready_bytes)
        , _line_scan(other._line_scan)
        , _noted(other._noted)
        , _bulk_len(other._bulk_len)
        , _bulk_type(other._bulk_type)
        , _held(other._held)
        , _told(std::exchange(other._told, false)) {
        other.forget_partial_value();
    }

    /**
     * @brief Drop what this parser holds and take what @p other holds, as the move constructor does.
     * @param other Left a new parser of its configuration, as by the move constructor; a parser moved onto itself
     *              keeps all it holds.
     */
    RespParser &
    operator=(RespParser &&other) noexcept {
        if (this != &other) {
            _config      = other._config;
            _state       = other._state;
            _resume      = other._resume;
            _buffer      = std::move(other._buffer);
            _stack       = std::move(other._stack);
            _ready       = std::move(other._ready);
            _error       = std::move(other._error);
            _failure     = std::move(other._failure);
            _ready_bytes = other._ready_bytes;
            _line_scan   = other._line_scan;
            _noted       = other._noted;
            _bulk_len    = other._bulk_len;
            _bulk_type   = other._bulk_type;
            _held        = other._held;
            _told        = std::exchange(other._told, false);
            other.forget_partial_value();
        }
        return *this;
    }

    RespParser(const RespParser &)            = delete;
    RespParser &operator=(const RespParser &) = delete;

private:
    // Member variables. The two moves above take each of them: a member added here is taken there.
    ParserConfig   _config;
    mutable State  _state;  // mutable, as the members below: has_complete_value() continues the decode
    mutable size_t _resume; ///< Where decoding continues, from the first buffered byte.
    InputBuffer    _buffer;
    // A value that arrives in several reads (see above).
    mutable std::vector<Frame>        _stack;
    mutable std::optional<Value>      _ready;           ///< A value has_complete_value() decoded, not handed out yet.
    mutable std::optional<ParseError> _error;           ///< A protocol error it found, not handed out yet.
    mutable std::optional<ParseError> _failure;         ///< The protocol error a decode wrote, taken by the public call it ran in.
    mutable size_t                    _ready_bytes = 0; ///< Its bytes, from the first buffered byte.
    mutable detail::LineScan          _line_scan;
    mutable size_t                    _noted     = NO_OFFSET;
    mutable int64_t                   _bulk_len  = 0;
    mutable char                      _bulk_type = 0;     ///< The type byte of a bulk payload owed, or zero.
    mutable bool                      _held      = false; ///< Resume a stack, payload, cached Value or diagnostic.
    bool                              _told      = false; ///< parse() returned the protocol error at the front: see has_complete_value().
};

namespace detail {
/// Shared by the scalar probe and the consuming decoder. Only the decoder builds a diagnostic.
[[nodiscard]] inline ParseErrorCode
boolean_byte(const ViewBuffer &view) noexcept {
    const auto byte = view.peek();
    if (!byte)
        return ParseErrorCode::INCOMPLETE_DATA;
    if (*byte != 't' && *byte != 'f')
        return ParseErrorCode::INVALID_BOOLEAN;
    return ParseErrorCode::OK;
}

/// A lone wrong byte still needs a successor. This is the error position in 3.3.0.
[[nodiscard]] inline ParseErrorCode
fixed_terminator(const ViewBuffer &view) noexcept {
    if (view.remaining() < 2)
        return ParseErrorCode::INCOMPLETE_DATA;
    if (*view.peek() != '\r' || *view.peek(1) != '\n')
        return ParseErrorCode::PROTOCOL_ERROR;
    return ParseErrorCode::OK;
}

/// The sign alone is accepted, as in 3.3.0. Preserve that distinction from an empty line.
[[nodiscard]] inline bool
valid_big_number(std::string_view line) noexcept {
    if (line.empty())
        return false;
    if (line.front() == '-' || line.front() == '+')
        line.remove_prefix(1);
    return std::all_of(line.begin(), line.end(), [](unsigned char digit) { return std::isdigit(digit) != 0; });
}

/// Compare in the signed wire domain. A larger configured limit accepts every nonnegative int64_t.
/// For a bulk, room excludes the preceding reply bytes and the trailing CRLF.
template <typename Size>
[[nodiscard]] constexpr std::optional<Size>
checked_size(int64_t length, size_t limit, int64_t room) noexcept {
    // A user limit can exceed INT64_MAX. Clamp that limit before comparing the declaration.
    const auto bound = static_cast<int64_t>(std::min<uint64_t>(static_cast<uint64_t>(limit), std::numeric_limits<int64_t>::max()));
    if (length < 0 || length > bound || length > room)
        return std::nullopt;

    // A destination with at least 63 value bits holds every nonnegative wire length.
    if constexpr (std::numeric_limits<Size>::digits < std::numeric_limits<int64_t>::digits) {
        if (length > static_cast<int64_t>(std::numeric_limits<Size>::max()))
            return std::nullopt;
    }
    return static_cast<Size>(length);
}

/// The payload offset is within this reply, bounded by the input buffer.
[[nodiscard]] constexpr std::optional<size_t>
bulk_payload_size(int64_t length, size_t limit, size_t at) noexcept {
    const int64_t room = static_cast<int64_t>(InputBuffer::MAX_CAPACITY - 1) - static_cast<int64_t>(at) - 2;
    return checked_size(length, limit, room);
}

/// Explicit reserve for a full resumed vector. The estimate includes the child just decoded.
/// The geometric term may add more than 4096 slots. Both terms stop at the declared count.
[[nodiscard]] constexpr size_t
resumed_capacity(size_t size, size_t owed, size_t fit) noexcept {
    // fit counts additional minimum-width children in the remaining input. This
    // can include data from later replies. The estimate is bounded independently
    // of the request to double the size.
    const size_t estimate = std::min(1 + fit, MAX_AGGREGATE_RESERVE);
    const size_t added    = std::min(owed, std::max(size, estimate));
    return size + added;
}
} // namespace detail

// ============================================================================
// Simple non-streaming parser for complete data
// ============================================================================

/**
 * @brief Decode the first reply in a single input.
 *
 * The same length, depth and protocol checks apply as in the streaming decoder.
 * A nonnegative declaration must fit the configured limit, the available reply space
 * for a bulk and the destination size type before conversion. An unfinished reply
 * returns INCOMPLETE_DATA even in strict mode.
 *
 * In permissive mode trailing bytes are ignored. In strict mode a second reply
 * or even one trailing byte is a protocol error. Use @ref RespParser when a read
 * may contain several replies or when more bytes can arrive later.
 *
 * @code
 * ParserConfig options;
 * options.strict_mode = true;
 * auto reply = parse(":7\r\n", options);
 * @endcode
 *
 * @param data Complete RESP wire data
 * @param config Parser configuration (optional); `strict_mode` refuses bytes after the value
 * @return Parsed Value or ParseError
 */
template <typename Abi = ParseResult<Value>>
[[nodiscard]] inline ParseResult<Value>
parse(std::string_view data, const ParserConfig &config = {}) {
    RespParser parser(config);
    if (!parser.feed(data)) {
        return detail::error_without_message(ParseErrorCode::BUFFER_OVERFLOW);
    }
    if (!config.strict_mode) [[likely]] {
        return parser.parse(); // constructed in place, as the permissive default always was
    }
    // The input is complete here, so this is where ParserConfig::strict_mode applies (Huly
    // QB-633): a byte left after the value is a second value or garbage. The streaming
    // RespParser never applies it -- there the next bytes are the next pipelined reply.
    auto result = parser.parse();
    if (result.has_value() && !parser.unparsed_data().empty()) {
        return make_parse_error(ParseErrorCode::PROTOCOL_ERROR, "Trailing data after the value");
    }
    return result;
}

} // namespace qb::redis::parser

#endif // QBM_REDIS_PARSER_PARSER_H
