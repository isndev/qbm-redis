/**
 * @file qbm/redis/parser/parser.h
 * @brief Streaming RESP2/RESP3 wire-protocol parser.
 *
 * Defines @ref qb::redis::parser::RespParser, an incremental parser that turns a
 * byte stream of RESP2/RESP3 data into typed @ref qb::redis::parser::Value
 * objects. Data is appended with @ref qb::redis::parser::RespParser::feed and
 * decoded with @ref qb::redis::parser::RespParser::parse (one value) or @ref
 * qb::redis::parser::RespParser::parse_all (every buffered value). A value that arrives in several reads stays buffered
 * until it is whole, what is decoded of it is kept, and each read decodes only the bytes that follow -- but a value
 * nothing of which was decoded (a line alone), which each read decodes again until it ends, the bytes an earlier read
 * searched excepted: a byte is searched twice at most. Also provides @ref qb::redis::parser::ParserConfig (limits and
 * protocol selection) and the one-shot convenience entry point @ref
 * qb::redis::parser::parse.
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
#include <cstddef>

#include "buffer.h"
#include "types.h"

namespace qb::redis::parser {

// ============================================================================
// Parser configuration
// ============================================================================

/**
 * @brief Parser limits and protocol options.
 *
 * The size limits guard against hostile or corrupt input that would otherwise
 * cause unbounded allocation while decoding a single frame.
 */
struct ParserConfig {
    ProtocolVersion protocol_version  = ProtocolVersion::RESP3; ///< Wire protocol to accept.
    size_t          max_nesting_depth = 64;                     ///< Max aggregate nesting depth.
    size_t          max_bulk_size     = 512 * 1024 * 1024;      ///< Max bulk payload bytes (512MB).
    size_t          max_array_size    = 1'000'000;              ///< Max aggregate element count.
    bool            strict_mode       = false;                  ///< One-shot parse(): reject bytes after the value.
};

/**
 * @brief Upper bound on how many elements a DECLARED aggregate count may pre-reserve.
 * @details `max_array_size` bounds what a single aggregate may contain, but nothing bounds the
 *          PRODUCT of that cap and `max_nesting_depth`: reserving the full declared count at every
 *          level lets ~768 bytes of input (64 nested `*1000000\r\n` headers) commit ~512 MB before
 *          the depth limit rejects the frame. The declared count is a claim by the peer, not
 *          delivered data.
 *
 *          Capping the reservation keeps the optimisation where it pays — ordinary replies fit in
 *          one allocation — while making the commitment proportional to bytes actually received.
 *          Larger aggregates simply grow geometrically as their elements are parsed. The
 *          `max_array_size` validity check is unaffected.
 */
constexpr size_t MAX_AGGREGATE_RESERVE = 4096;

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
 * Append bytes with @ref feed(), then decode buffered values with @ref parse() (a single value) or @ref parse_all()
 * (every complete value). A value still incomplete is resumed: the aggregates it opened keep their elements, a bulk
 * payload waits for its declared length, and a line is searched for its CRLF in new bytes only. A value nothing of
 * which was decoded -- a line alone, as a status or an integer reply -- is decoded again from its first byte by each
 * read until it ends, as 3.3.0 did, the bytes an earlier read searched excepted: a byte is searched twice at most.
 * A fatal protocol error faults the parser (see @ref has_error) so the connection can be torn down rather than
 * spinning on corrupt input. Each @ref Value owns copies of the bytes it decodes.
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
        // forget_partial_value() returns the state to READY, a fault included; the buffered bytes go below.
        forget_partial_value();
        _buffer.reset();
    }

    /** @brief Current state-machine state. */
    [[nodiscard]] State
    state() const noexcept {
        return _state;
    }
    /** @brief @return `true` if the parser is idle, awaiting a new value. */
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
     * The buffered bytes are always one run, decoded where they are: no parse moves them, so replies buffered together
     * cost the same drained one parse() at a time or by @ref parse_all(). On @c INCOMPLETE_DATA nothing is consumed
     * and what is decoded of the value is kept: the next call decodes only the bytes after it. It frees and allocates
     * no storage: a view @ref unparsed_data() gave stays valid until the next @ref feed(), or compact() of held bytes.
     *
     * @return The parsed @ref Value on success; a @ref ParseError with @c INCOMPLETE_DATA if more bytes are required;
     *         or a @ref ParseError with another code on a protocol error.
     */
    template <typename Abi = ParseResult<Value>>
    [[nodiscard]] ParseResult<Value>
    parse() {
        if (has_error()) {
            return make_parse_error(ParseErrorCode::PROTOCOL_ERROR, "Parser in error state");
        }
        // The buffered bytes are one run: the decode reads them where they are, nothing is moved first.
        return try_parse_from_view();
    }

    /**
     * @brief Parse every complete value currently buffered.
     *
     * Decodes the buffered bytes, one run, where they are. A value still incomplete consumes no byte; the parser keeps
     * what it decoded of it (the aggregates it opened, a bulk payload's declared length) and the next call decodes only
     * the bytes that follow, so each element is decoded once however many reads carry it. Any other error code is a
     * fatal protocol error: the parser is faulted (see @ref has_error) so the driver tears the connection down instead
     * of spinning on the same corrupt byte forever. This holds for every RESP type, nested arrays, maps, sets, pushes
     * and attributes included. It frees and allocates no storage, as parse(), and moves no byte. A remainder it leaves is
     * an incomplete value's, which @ref feed() takes back to the start at most once, when a read does not fit behind it;
     * a caller that leaves whole values buffered (one parse() a read) pays that move on every such feed().
     *
     * @return The values decoded in this call (possibly empty); trailing
     *         incomplete bytes remain buffered for a later call.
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

            if (step != Step::DONE) {
                // INCOMPLETE_DATA: keep the bytes; the next call resumes the value.
                // Any other code is a fatal protocol error — fault the parser so
                // the driver tears the connection down instead of re-parsing the
                // same corrupt byte forever (a silent permanent stall).
                if (step == Step::FAILED) {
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
     * @brief Whether the next @ref parse() has an answer now; finds it if so.
     *
     * Continues the decode @ref parse() and @ref parse_all() resume and keeps what it finds -- a complete value (until
     * it is handed out @ref is_complete() reads `true`) or the protocol error -- for the next @ref parse() or
     * @ref parse_all(), which hand it out without decoding it again. A line alone nothing of which was decoded -- a
     * status, an error line, an integer -- it answers by where the line ends (for an integer, that it is one), as 3.3.0
     * did: the call that hands it out decodes it, once. A `const` member that writes the decode state (no concurrent call
     * on a parser) and moves no buffered byte. The question faults nothing: parse_all() faults on it.
     * @return `true` if a complete value or the protocol error the buffered bytes hold is there; `false` while more
     *         bytes are needed.
     */
    template <typename Abi = ParseResult<Value>>
    [[nodiscard]] bool
    has_complete_value() const {
        if (_state == State::COMPLETE || has_error()) // a faulted parser's parse() answers its error at once
            return true;
        if (_buffer.empty())
            return false;

        // What this call finds is kept for the calls that hand values out, so a caller that asks once per read decodes
        // each element once, as parse_all() alone does. The bytes are one run, read where they are: nothing of the
        // buffer is moved, freed or written, so a view unparsed_data() gave stays valid; the configuration is never
        // written either. The decode state is, which is why the members it uses are mutable.

        auto      &self = const_cast<RespParser &>(*this);
        ViewBuffer view(_buffer.readable_span());
        if (_held && _again && _line_scan != 0) [[unlikely]] { // a line alone an earlier read searched: by its end too
            if (const Answer answer = self.answer_held_line(view); answer != Answer::DECODE)
                return answer == Answer::YES;
        } else if (!_held || _again) { // nothing of the value decoded: a line alone is answered by where it ends
            if (const Answer answer = self.answer_line(view); answer != Answer::DECODE)
                return answer == Answer::YES;
        }
        Value      value;
        const Step step = self.resume_value(view, value);
        if (step != Step::DONE) // an error is kept, as a value is
            return step == Step::FAILED && keep_error();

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
    // The decode passes a status and writes the value where its caller says; the result type the public calls return
    // is built once, there. A protocol error is written to _failure, which the public call takes.
    enum class Step : unsigned char {
        DONE,  ///< The value is written (or, for expect_crlf(), the CRLF consumed).
        MORE,  ///< More bytes are needed: INCOMPLETE_DATA at the public calls.
        FAILED ///< A protocol error, in _failure.
    };

    QB_NOINLINE QB_COLD Step
    fail(ParseErrorCode code) noexcept {
        _failure.emplace(code);
        return Step::FAILED;
    }

    QB_NOINLINE QB_COLD Step
    fail(ParseErrorCode code, std::string_view message) {
        _failure.emplace(code, message);
        return Step::FAILED;
    }

    // The protocol error the decode wrote, handed out: nothing of it stays. Its type is the language mode's, so its
    // name is too, as the public calls' are.
    template <typename Abi = unexpected<ParseError>>
    [[nodiscard]] QB_NOINLINE QB_COLD unexpected<ParseError>
                                      take_failure() noexcept {
        unexpected<ParseError> failure(std::move(*_failure));
        _failure.reset();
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
            return make_parse_error(ParseErrorCode::INCOMPLETE_DATA);
        }

        ViewBuffer view(span1);
        Value      value;
        const Step step = resume_value(view, value);
        if (step == Step::DONE) {
            // Success - consume the value's bytes, from its first.
            _buffer.consume(view.position());
            return make_parse_result(std::move(value));
        }
        if (step == Step::MORE)
            return make_parse_error(ParseErrorCode::INCOMPLETE_DATA);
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
        const auto c0 = view.peek(0);
        const auto c1 = view.peek(1);
        if (!c0 || !c1) {
            return Step::MORE;
        }
        if (*c0 != '\r' || *c1 != '\n') {
            return fail(ParseErrorCode::PROTOCOL_ERROR, "Expected CRLF terminator");
        }
        view.consume(2);
        return Step::DONE;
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
            return Step::MORE;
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
            return Step::MORE;
        }

        return parse_bulk_or_aggregate(type, *line_opt, view, depth, out);
    }

    // Parse null: _\r\n
    template <typename Abi = ParseResult<Value>>
    [[nodiscard]] Step
    parse_null(ViewBuffer &view, Value &out) {
        if (const Step step = expect_crlf(view); step != Step::DONE) {
            return step;
        }
        out.emplace<Null>();
        return Step::DONE;
    }

    // Parse boolean: #t\r\n or #f\r\n
    template <typename Abi = ParseResult<Value>>
    [[nodiscard]] Step
    parse_boolean(ViewBuffer &view, Value &out) {
        auto val_opt = view.peek();
        if (!val_opt) {
            return Step::MORE;
        }

        bool value;
        if (*val_opt == 't') {
            value = true;
        } else if (*val_opt == 'f') {
            value = false;
        } else {
            return fail(ParseErrorCode::INVALID_BOOLEAN, qb::format_message("Invalid boolean value: ", *val_opt));
        }

        view.consume(1);

        if (const Step step = expect_crlf(view); step != Step::DONE) {
            return step;
        }

        out.emplace<Boolean>(Boolean{value});
        return Step::DONE;
    }

    // Parse simple string: +...\r\n
    template <typename Abi = ParseResult<Value>>
    [[nodiscard]] Step
    parse_simple_string(ViewBuffer &view, Value &out) {
        auto line_opt = line_of(view);
        if (!line_opt) {
            return Step::MORE;
        }

        out.emplace<SimpleString>(SimpleString{std::string(*line_opt)});
        return Step::DONE;
    }

    // Parse simple error: -...\r\n
    template <typename Abi = ParseResult<Value>>
    [[nodiscard]] Step
    parse_simple_error(ViewBuffer &view, Value &out) {
        auto line_opt = line_of(view);
        if (!line_opt) {
            return Step::MORE;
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
        return Step::DONE;
    }

    // Parse integer: :[+-]?\d+\r\n
    template <typename Abi = ParseResult<Value>>
    [[nodiscard]] Step
    parse_integer(ViewBuffer &view, Value &out) {
        auto line_opt = line_of(view);
        if (!line_opt) {
            return Step::MORE;
        }

        int64_t value = 0;
        if (!parse_integer(*line_opt, value)) {
            return fail(ParseErrorCode::INVALID_INTEGER, qb::format_message("Invalid integer: ", *line_opt));
        }

        out.emplace<Integer>(Integer{value});
        return Step::DONE;
    }

    // Parse double: ,[+-]?\d*\.?\d*(e[+-]?\d+)?\r\n
    template <typename Abi = ParseResult<Value>>
    [[nodiscard]] Step
    parse_double(ViewBuffer &view, Value &out) {
        auto line_opt = line_of(view);
        if (!line_opt) {
            return Step::MORE;
        }

        double value = 0.0;
        if (!parse_double(*line_opt, value)) {
            return fail(ParseErrorCode::INVALID_DOUBLE, qb::format_message("Invalid double: ", *line_opt));
        }

        out.emplace<Double>(Double{value});
        return Step::DONE;
    }

    // Parse big number: ([+-]?\d+)\r\n
    template <typename Abi = ParseResult<Value>>
    [[nodiscard]] Step
    parse_big_number(ViewBuffer &view, Value &out) {
        auto line_opt = line_of(view);
        if (!line_opt) {
            return Step::MORE;
        }

        if (line_opt->empty()) {
            return fail(ParseErrorCode::INVALID_BIG_NUMBER, "Empty big number");
        }

        bool   negative = false;
        size_t start    = 0;

        if ((*line_opt)[0] == '-') {
            negative = true;
            start    = 1;
        } else if ((*line_opt)[0] == '+') {
            start = 1;
        }

        // Validate digits
        for (size_t i = start; i < line_opt->size(); ++i) {
            if (!std::isdigit(static_cast<unsigned char>((*line_opt)[i]))) {
                return fail(ParseErrorCode::INVALID_BIG_NUMBER, "Big number contains non-digit characters");
            }
        }

        out.emplace<BigNumber>(BigNumber{std::string(*line_opt), negative});
        return Step::DONE;
    }

    // Parse bulk or aggregate types
    template <typename Abi = ParseResult<Value>>
    [[nodiscard]] Step
    parse_bulk_or_aggregate(char type, std::string_view length_str, ViewBuffer &view, size_t depth, Value &out) {
        int64_t len = 0;
        if (!parse_integer(length_str, len)) {
            return fail(ParseErrorCode::INVALID_LENGTH, qb::format_message("Invalid length: ", length_str));
        }

        // Only a length of exactly -1 denotes a null value (RESP2 $-1 / *-1 and
        // the RESP3 null aggregate forms). Any other negative length is a
        // protocol error, not a silent null — otherwise corrupt input like
        // "%-7\r\n" would be swallowed as a valid reply.
        if (len == -1) {
            out.emplace<Null>();
            return Step::DONE;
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
                return parse_array(static_cast<size_t>(len), view, depth, out);
            case type_id::SET:
                return parse_set(static_cast<size_t>(len), view, depth, out);
            case type_id::PUSH:
                return parse_push(static_cast<size_t>(len), view, depth, out);
            case type_id::MAP:
                return parse_map(static_cast<size_t>(len), view, depth, out);
            case type_id::ATTRIBUTE:
                return parse_attribute(static_cast<size_t>(len), view, depth, out);
            default:
                return fail(ParseErrorCode::INVALID_TYPE);
        }
    }

    [[nodiscard]] bool
    bulk_payload_exceeds_limit(int64_t len, size_t at) const noexcept { // `len` >= 0; `at`: the payload's offset in its reply
        // A reply is buffered whole, in at most MAX_CAPACITY - 1 bytes: its bulk must fit there with its CRLF.
        return static_cast<size_t>(len) > _config.max_bulk_size || at + static_cast<size_t>(len) + 2 > InputBuffer::MAX_CAPACITY - 1;
    }

    // Parse bulk string: $N\r\n<data>\r\n
    template <typename Abi = ParseResult<Value>>
    [[nodiscard]] Step
    parse_bulk_string(int64_t len, ViewBuffer &view, Value &out) {
        if (len < 0) {
            // Null bulk string in RESP2 mode
            out.emplace<Null>();
            return Step::DONE;
        }

        if (bulk_payload_exceeds_limit(len, view.position())) {
            return fail(ParseErrorCode::BUFFER_OVERFLOW, "Bulk string too large");
        }

        auto data_opt = view.extract_bytes_view(static_cast<size_t>(len));
        if (!data_opt) {
            return owe_payload(type_id::BULK_STRING, len, view.position());
        }

        if (const Step step = expect_crlf(view); step != Step::DONE) {
            return owe_payload_or(step, type_id::BULK_STRING, len, view.position() - static_cast<size_t>(len));
        }

        out.emplace<BulkString>(BulkString{std::string(*data_opt)});
        return Step::DONE;
    }

    // Parse bulk error: !N\r\n<error>\r\n
    template <typename Abi = ParseResult<Value>>
    [[nodiscard]] Step
    parse_bulk_error(int64_t len, ViewBuffer &view, Value &out) {
        if (len < 0) {
            return fail(ParseErrorCode::INVALID_LENGTH, "Negative bulk error length");
        }

        if (bulk_payload_exceeds_limit(len, view.position())) {
            return fail(ParseErrorCode::BUFFER_OVERFLOW, "Bulk error payload too large");
        }

        auto data_opt = view.extract_bytes_view(static_cast<size_t>(len));
        if (!data_opt) {
            return owe_payload(type_id::BULK_ERROR, len, view.position());
        }

        if (const Step step = expect_crlf(view); step != Step::DONE) {
            return owe_payload_or(step, type_id::BULK_ERROR, len, view.position() - static_cast<size_t>(len));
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
        return Step::DONE;
    }

    // Parse verbatim string: =N\r\n<encoding>:<data>\r\n
    template <typename Abi = ParseResult<Value>>
    [[nodiscard]] Step
    parse_verbatim_string(int64_t len, ViewBuffer &view, Value &out) {
        if (len < 4) { // Minimum: "xxx:" (3 chars encoding + colon + at least 1 char)
            return fail(ParseErrorCode::INVALID_VERBATIM_FORMAT, "Verbatim string too short");
        }

        if (bulk_payload_exceeds_limit(len, view.position())) {
            return fail(ParseErrorCode::BUFFER_OVERFLOW, "Verbatim string too large");
        }

        auto data_opt = view.extract_bytes_view(static_cast<size_t>(len));
        if (!data_opt) {
            return owe_payload(type_id::VERBATIM_STRING, len, view.position());
        }

        if (const Step step = expect_crlf(view); step != Step::DONE) {
            return owe_payload_or(step, type_id::VERBATIM_STRING, len, view.position() - static_cast<size_t>(len));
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
        return Step::DONE;
    }

    // Parse array: *N\r\n<elements...>
    template <typename Abi = ParseResult<Value>>
    [[nodiscard]] Step
    parse_array(size_t count, ViewBuffer &view, size_t depth, Value &out) {
        if (count > _config.max_array_size) {
            return fail(ParseErrorCode::BUFFER_OVERFLOW, "Array too large");
        }

        Array result;
        result.elements.reserve(std::min(count, MAX_AGGREGATE_RESERVE));

        Value elem;
        for (size_t i = 0; i < count; ++i) {
            if (const Step step = parse_child(view, depth + 1, elem); step != Step::DONE) {
                return keep_elements(type_id::ARRAY, depth, count - i, result.elements, step);
            }
            result.elements.push_back(std::make_unique<Value>(std::move(elem)));
        }

        out.emplace<Array>(std::move(result));
        return Step::DONE;
    }

    // Parse set: ~N\r\n<elements...>
    template <typename Abi = ParseResult<Value>>
    [[nodiscard]] Step
    parse_set(size_t count, ViewBuffer &view, size_t depth, Value &out) {
        if (count > _config.max_array_size) {
            return fail(ParseErrorCode::BUFFER_OVERFLOW, "Set too large");
        }

        Set result;
        result.elements.reserve(std::min(count, MAX_AGGREGATE_RESERVE));

        Value elem;
        for (size_t i = 0; i < count; ++i) {
            if (const Step step = parse_child(view, depth + 1, elem); step != Step::DONE) {
                return keep_elements(type_id::SET, depth, count - i, result.elements, step);
            }
            result.elements.push_back(std::make_unique<Value>(std::move(elem)));
        }

        out.emplace<Set>(std::move(result));
        return Step::DONE;
    }

    // Parse push: >N\r\n<elements...>
    template <typename Abi = ParseResult<Value>>
    [[nodiscard]] Step
    parse_push(size_t count, ViewBuffer &view, size_t depth, Value &out) {
        if (count > _config.max_array_size) {
            return fail(ParseErrorCode::BUFFER_OVERFLOW, "Push too large");
        }

        Push result;
        result.elements.reserve(std::min(count, MAX_AGGREGATE_RESERVE));

        Value elem;
        for (size_t i = 0; i < count; ++i) {
            if (const Step step = parse_child(view, depth + 1, elem); step != Step::DONE) {
                return keep_elements(type_id::PUSH, depth, count - i, result.elements, step);
            }
            result.elements.push_back(std::make_unique<Value>(std::move(elem)));
        }

        out.emplace<Push>(std::move(result));
        return Step::DONE;
    }

    // Parse map: %N\r\n<key1><value1><key2><value2>...
    template <typename Abi = ParseResult<Value>>
    [[nodiscard]] Step
    parse_map(size_t count, ViewBuffer &view, size_t depth, Value &out) {
        if (count > _config.max_array_size / 2) { // N pairs = 2N elements; bound by the element cap
            return fail(ParseErrorCode::BUFFER_OVERFLOW, "Map too large");
        }

        Map result;
        result.entries.reserve(std::min(count, MAX_AGGREGATE_RESERVE));

        Value key, val;
        for (size_t i = 0; i < count; ++i) {
            if (const Step step = parse_child(view, depth + 1, key); step != Step::DONE) {
                return keep_entries(type_id::MAP, depth, 2 * (count - i), result.entries, nullptr, step);
            }

            if (const Step step = parse_child(view, depth + 1, val); step != Step::DONE) {
                return keep_entries(type_id::MAP, depth, 2 * (count - i) - 1, result.entries, &key, step);
            }

            result.entries.emplace_back(std::make_unique<Value>(std::move(key)), std::make_unique<Value>(std::move(val)));
        }

        out.emplace<Map>(std::move(result));
        return Step::DONE;
    }

    // Parse attribute: |N\r\n<key1><value1>...<keyN><valueN><actual-reply>
    //
    // Per the RESP3 spec the attribute block PRECEDES the real reply.
    // We must parse both the N metadata pairs AND the following value so
    // that the whole thing is returned as a single logical Value.
    template <typename Abi = ParseResult<Value>>
    [[nodiscard]] Step
    parse_attribute(size_t count, ViewBuffer &view, size_t depth, Value &out) {
        if (count > _config.max_array_size / 2) { // N pairs = 2N elements; bound by the element cap
            return fail(ParseErrorCode::BUFFER_OVERFLOW, "Attribute too large");
        }

        Attribute result;
        result.data.entries.reserve(std::min(count, MAX_AGGREGATE_RESERVE));

        Value key, val;
        for (size_t i = 0; i < count; ++i) {
            if (const Step step = parse_child(view, depth + 1, key); step != Step::DONE)
                return keep_entries(type_id::ATTRIBUTE, depth, 2 * (count - i) + 1, result.data.entries, nullptr, step);

            if (const Step step = parse_child(view, depth + 1, val); step != Step::DONE)
                return keep_entries(type_id::ATTRIBUTE, depth, 2 * (count - i), result.data.entries, &key, step);

            result.data.entries.emplace_back(std::make_unique<Value>(std::move(key)), std::make_unique<Value>(std::move(val)));
        }

        // Parse the actual reply that the attribute decorates. Recurse at depth+1
        // (like the key/value entries above): a RESP3 attribute legally decorates
        // another value, so a chain of attributes is nesting and MUST be bounded by
        // max_nesting_depth. Recursing at the same depth here let an attribute chain
        // bypass the depth guard entirely and exhaust the stack (DoS from a hostile
        // or MITM'd server).
        if (const Step step = parse_child(view, depth + 1, key); step != Step::DONE)
            return keep_entries(type_id::ATTRIBUTE, depth, 1, result.data.entries, nullptr, step);
        result.value = std::make_unique<Value>(std::move(key));

        out.emplace<Attribute>(std::move(result));
        return Step::DONE;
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

    // A value that arrives in several reads stays buffered until it is whole. Between calls the parser keeps how far it
    // got (_resume, _stack, an owed bulk, _line_scan) and a call decodes only what follows; the descent above saves it,
    // out of line, only on its way out of an incomplete value. The code that writes it where an allocation can fail
    // (resume_held, keep_elements, keep_entries) forgets it all on its way out by exception: the bytes stay buffered.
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

    // The next top-level value: continued if the parser holds part of one, decoded from the view's first byte if not.
    template <typename Abi = ParseResult<Value>>
    [[nodiscard]] Step
    resume_value(ViewBuffer &view, Value &out) {
        const Step step = _held ? continue_held(view, out) : parse_value(view, 0, out);
        if (step == Step::MORE && !_held) [[unlikely]]
            hold_first(view);
        return step;
    }

    // A value nothing of which was decoded -- no aggregate opened, no payload owed: a line, or the few bytes of a
    // boolean or a null --, continued by each read until it ends: decoded again from its first byte, as 3.3.0 did, its
    // bytes costing less to decode again than the state a continuation keeps. From the second read on the line's CRLF
    // is searched only in the bytes after where the read before stopped (_line_scan), and the line is decoded once it
    // is found, its end known -- a byte is searched twice at most, as it arrives and once more by the read after the
    // first (or, a read's last, by the next read).
    template <typename Abi = ParseResult<Value>>
    [[nodiscard]] QB_NOINLINE Step
    decode_again(ViewBuffer &view, Value &out) {
        if (_line_scan != 0) [[unlikely]] { // a line an earlier read searched up to _line_scan: the bytes after it only
            ViewBuffer unsearched(view.data());
            unsearched.consume(_line_scan);
            const auto crlf = unsearched.find_crlf();
            if (!crlf) {
                _line_scan = view.size() - 1;
                return Step::MORE;
            }
            _line_end  = unsearched.position() + *crlf; // the decode below takes the line without searching it again
            _line_scan = 0;
        }
        _again          = false;
        _held           = false;
        _state          = State::READY;
        const Step step = parse_value(view, 0, out);
        if (step == Step::MORE) [[unlikely]]
            hold_again(view);
        return step;
    }

    // decode_again() read the value from its first byte and it is still not ended. A line alone -- no aggregate opened,
    // no payload owed (either notes where the next read resumes: _noted), a line's type byte -- stays to be decoded again,
    // its search kept: where it resumes (its first byte), what was noted and where a line's end was found are what the
    // end of the previous value left, what hold() would write. Any other -- a boolean's or a null's few bytes among
    // them -- is held by hold().
    void
    hold_again(const ViewBuffer &view) noexcept {
        const char type = view.data()[0];
        if (_stack.empty() && _noted == NO_OFFSET && type != type_id::BOOLEAN && type != type_id::NULL_) {
            _line_scan = view.size() - 1;
            _state     = continued_by(type);
            _held      = true;
            _again     = true;
            return;
        }
        hold(view, 0, 0);
    }

    // The held value, continued: decoded again from its first byte when nothing of it was decoded, else resumed where
    // it was left. Small and out of line, both its calls are jumps: a read that decodes a value again does not pay
    // resume_held()'s frame.
    template <typename Abi = ParseResult<Value>>
    [[nodiscard]] QB_NOINLINE Step
    continue_held(ViewBuffer &view, Value &out) {
        if (_again)
            return decode_again(view, out);
        return resume_held(view, out);
    }

    // The held value, continued: the value has_complete_value() decoded, or the owed bulk payload or the line not ended,
    // then the children each open aggregate owes, innermost first; _resume moves to where each child starts.
    template <typename Abi = ParseResult<Value>>
    [[nodiscard]] QB_NOINLINE auto
    resume_held(ViewBuffer &view, Value &out) -> Step try {
        if (_error) [[unlikely]] { // the protocol error has_complete_value() found: handed out, not decoded again
            _failure.emplace(std::move(*_error));
            forget_partial_value();
            return Step::FAILED;
        }
        if (_state == State::COMPLETE) {
            view.consume(_ready_bytes);
            out = std::move(*_ready);
            forget_partial_value();
            return Step::DONE;
        }
        view.consume(_resume);
        std::optional<Value> done; // a value this call completed, for the innermost open aggregate
        if (_bulk_type != 0) {
            // Owed by count: nothing of the payload is read before all of it and its CRLF are buffered.
            if (view.remaining() < _bulk_len + 2)
                return Step::MORE;
            const bool alone = _stack.empty(); // the value itself: decoded where the caller wants it
            if (const Step step = parse_owed_payload(view, alone ? out : done.emplace()); step != Step::DONE) {
                forget_partial_value(); // a wrong terminator: nothing kept, as when the reply arrives whole
                return step;
            }
            _bulk_type = 0;
            if (alone) {
                forget_partial_value();
                return Step::DONE;
            }
        } else if (const auto type = view.peek(); type && *type != type_id::BOOLEAN && *type != type_id::NULL_ && is_valid_type_prefix(*type)
                                                  && !(_config.protocol_version == ProtocolVersion::RESP2 && is_resp3_type(*type))) {
            // A line not ended: its CRLF is searched in bytes no call searched; a refused type byte waits for none.
            ViewBuffer unsearched(view.data());
            unsearched.consume(std::max(_resume + 1, _line_scan));
            const auto crlf = unsearched.find_crlf();
            if (!crlf) {
                _line_scan = view.size() - 1;
                return Step::MORE;
            }
            _line_end = unsearched.position() + *crlf; // the decode below takes the line without searching it again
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
            if (step != Step::DONE) {
                if (step == Step::MORE)
                    hold(view, open, _resume);
                else
                    forget_partial_value(); // an error keeps nothing, as when the reply arrives whole
                return step;
            }
            if (open == 0) {
                forget_partial_value();
                return Step::DONE;
            }
        }
        out = std::move(*done);
        forget_partial_value();
        return Step::DONE;
    } catch (...) {
        forget_partial_value();
        throw;
    }

    // A line, up to its CRLF. The line a call found ended in bytes searched by earlier calls (_line_end) is taken as it
    // was found, not searched again; any other is searched from its first byte. A line never starts at offset 0.
    QB_GNU_ALWAYS_INLINE auto
    line_of(ViewBuffer &view) noexcept -> std::optional<std::string_view> {
        if (view.position() <= _line_end) [[unlikely]]
            return line_found_before(view);
        return view.extract_line_view();
    }

    QB_NOINLINE QB_COLD auto
    line_found_before(ViewBuffer &view) noexcept -> std::string_view {
        const auto line = view.data().subspan(view.position(), _line_end - view.position());
        view.consume(line.size() + 2);
        _line_end = 0;
        return std::string_view(line.data(), line.size());
    }

    // An aggregate's child. Where it starts is noted when it is the innermost value found incomplete.
    template <typename Abi = ParseResult<Value>>
    [[nodiscard]] Step
    parse_child(ViewBuffer &view, size_t depth, Value &out) {
        const size_t at   = view.position();
        const Step   step = parse_value(view, depth, out);
        if (step == Step::MORE && _noted == NO_OFFSET) [[unlikely]]
            _noted = at;
        return step;
    }

    // A child of an array, a set or a push is incomplete: the aggregate is kept with the children it has.
    template <typename Abi = ParseResult<Value>>
    [[nodiscard]] QB_NOINLINE QB_COLD Step
    keep_elements(char type, size_t depth, size_t owed, std::vector<std::unique_ptr<Value>> &elements, Step child) try {
        if (child == Step::MORE) {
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
        if (child == Step::MORE) {
            Frame frame{type, depth, owed, {}, {}, key ? std::make_unique<Value>(std::move(*key)) : nullptr};
            keep_children(entries, frame.entries);
            _stack.push_back(std::move(frame));
        }
        return child;
    } catch (...) {
        forget_partial_value();
        throw;
    }

    // The capacity an aggregate kept between reads gets for the children it holds: the least power of two that holds
    // them (none for none), so what it keeps follows the bytes that arrived, never the count it declared.
    static constexpr size_t
    kept_capacity(size_t children) noexcept {
        size_t capacity = children == 0 ? 0 : 1;
        while (capacity < children)
            capacity *= 2;
        return capacity;
    }

    // A frame takes an aggregate's children: the vector is moved, unless it is reserved for a declared count it is far
    // from (more than twice what it holds); then the children move into one of kept_capacity(). A vector the library
    // grew -- by doubling or by half -- holds more than half its capacity, and so does a kept one: a hold moves the
    // vector, and replaces it at most once an aggregate, for at most the 2048 children a 4096 reserve leaves room for.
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
        _bulk_len  = static_cast<size_t>(len);
        _noted     = at;
        return Step::MORE;
    }

    // The payload is all there but its CRLF is not (MORE: owed by count), or the CRLF is wrong (FAILED, as written).
    QB_NOINLINE QB_COLD Step
    owe_payload_or(Step crlf, char type, int64_t len, size_t at) noexcept {
        if (crlf == Step::MORE)
            return owe_payload(type, len, at);
        return crlf;
    }

    // The owed payload, now buffered with its CRLF.
    template <typename Abi = ParseResult<Value>>
    [[nodiscard]] Step
    parse_owed_payload(ViewBuffer &view, Value &out) {
        const auto len = static_cast<int64_t>(_bulk_len);
        if (_bulk_type == type_id::BULK_ERROR)
            return parse_bulk_error(len, view, out);
        if (_bulk_type == type_id::VERBATIM_STRING)
            return parse_verbatim_string(len, view, out);
        return parse_bulk_string(len, view, out);
    }

    // The read that started a value left it incomplete. When nothing of it was decoded -- no aggregate opened, no
    // payload owed --, the next read decodes it again (decode_again()): only what that and state() read is written,
    // where a continuation would resume is not; any other is held by hold(). Its own function, out of line: the full
    // hold's frame is not paid at every read that ends inside a short reply.
    QB_NOINLINE void
    hold_first(const ViewBuffer &view) noexcept {
        if (_stack.empty() && _bulk_type == 0) [[likely]] {
            _state = continued_by(view.data()[0]);
            _held  = true;
            _again = true;
            return;
        }
        hold(view, 0, 0);
    }

    // A value turned out incomplete: the aggregates its decode saved (from `open` on, innermost first) are put
    // outermost first, and where and what the next call continues is noted. It allocates nothing.
    void
    hold(const ViewBuffer &view, size_t open, size_t fallback) noexcept {
        const auto data = view.data();
        std::reverse(_stack.begin() + static_cast<std::ptrdiff_t>(open), _stack.end());
        _resume    = _noted != NO_OFFSET ? _noted : fallback;
        _noted     = NO_OFFSET;
        _line_scan = view.size() == 0 ? 0 : view.size() - 1; // a line at _resume was searched to the end
        _line_end  = 0;
        if (_bulk_type != 0) {
            _state = State::PARSING_BULK;
        } else if (_resume >= data.size()) { // the next byte continues an aggregate: a value's first byte is buffered
            _state = State::PARSING_AGGREGATE;
        } else {
            _state = continued_by(data[_resume]);
        }
        _held  = true;
        _again = false;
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

    // Room in a kept aggregate's full vector for the child it takes, `owed` with it still to come: for the `fit` more
    // children the bytes after it can hold too -- never for the declared count alone --, at most
    // MAX_AGGREGATE_RESERVE of them, and at least twice what it holds, as the vector's own growth would give; never past
    // the declared count. A reply whose header arrived alone so reserves once for what the next read brings.
    template <typename Children>
    static void
    room_for(Children &children, size_t owed, size_t fit) {
        if (children.size() < children.capacity()) [[likely]]
            return;
        const size_t by_bytes = std::min({owed, 1 + fit, MAX_AGGREGATE_RESERVE});
        children.reserve(children.size() + std::max(by_bytes, std::min(children.size(), owed)));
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

    // has_complete_value() on a line alone nothing of which was decoded -- a status, an error line, an integer: the
    // question finds where the line ends (for an integer, that it is one) and keeps that, not a value; the call that
    // hands it out decodes it once, its end known (decode_again(), line_found_before()). A line not ended is held as the
    // decode holds it; an integer that is not one is left to the decode, whose error the question keeps.
    enum class Answer : unsigned char {
        DECODE, ///< Not a line alone this answers: the decode answers.
        NO,     ///< The line is not ended: held.
        YES     ///< The line is whole: COMPLETE, decoded by the next parse() or parse_all().
    };

    // Whether parse_integer() takes the line: at most 18 digits after a sign cannot overflow, so their digits tell.
    static bool
    is_integer(std::string_view line) noexcept {
        const size_t sign = !line.empty() && (line[0] == '-' || line[0] == '+') ? 1 : 0;
        if (line.size() == sign || line.size() - sign > 18) {
            int64_t value = 0;
            return parse_integer(line, value);
        }
        for (size_t i = sign; i < line.size(); ++i) {
            if (line[i] < '0' || line[i] > '9')
                return false;
        }
        return true;
    }

    Answer
    answer_line(const ViewBuffer &whole) {
        ViewBuffer view(whole.data());
        const auto type = view.peek();
        if (!type || (*type != type_id::SIMPLE_STRING && *type != type_id::SIMPLE_ERROR && *type != type_id::INTEGER))
            return Answer::DECODE;
        view.consume(1);
        const auto line = view.extract_line_view();
        if (!line) {
            if (_again) { // decoded again by this read and not ended: held as decode_again() holds it
                _again = false;
                hold_again(view);
            } else {
                hold_first(view);
            }
            return Answer::NO;
        }
        if (*type == type_id::INTEGER && !is_integer(*line))
            return Answer::DECODE;
        _line_end = view.position() - 2;
        _held     = true;
        _again    = true;
        _state    = State::COMPLETE;
        return Answer::YES;
    }

    // A line alone an earlier read searched up to _line_scan, to be decoded again: the question searches only the bytes
    // after it and keeps the end it finds, as answer_line() does; not ended, the search is kept as the decode keeps it.
    QB_NOINLINE Answer
    answer_held_line(ViewBuffer view) {
        const char type = view.data()[0];
        if (type != type_id::SIMPLE_STRING && type != type_id::SIMPLE_ERROR && type != type_id::INTEGER)
            return Answer::DECODE;
        view.consume(std::max<size_t>(1, _line_scan));
        const auto crlf = view.find_crlf();
        if (!crlf) {
            _line_scan = view.size() - 1;
            return Answer::NO;
        }
        const size_t end = view.position() + *crlf; // where the line's CR is
        if (type == type_id::INTEGER && !is_integer(std::string_view(view.data().data() + 1, end - 1)))
            return Answer::DECODE;
        _line_end  = end;
        _line_scan = 0;
        _again     = true;
        _state     = State::COMPLETE;
        return Answer::YES;
    }

    // The protocol error has_complete_value() found, kept for the next parse() or parse_all() to hand out.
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
        _again       = false;
        _resume      = 0;
        _line_scan   = 0;
        _line_end    = 0;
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
        , _line_end(other._line_end)
        , _noted(other._noted)
        , _bulk_len(other._bulk_len)
        , _bulk_type(other._bulk_type)
        , _held(other._held)
        , _again(other._again) {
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
            _line_end    = other._line_end;
            _noted       = other._noted;
            _bulk_len    = other._bulk_len;
            _bulk_type   = other._bulk_type;
            _held        = other._held;
            _again       = other._again;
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
    mutable size_t                    _line_scan   = 0; ///< The line at _resume holds no CRLF before this offset.
    mutable size_t                    _line_end    = 0; ///< Where that line's CRLF was found; 0 if it was not.
    mutable size_t                    _noted       = NO_OFFSET;
    mutable size_t                    _bulk_len    = 0;
    mutable char                      _bulk_type   = 0;     ///< The type byte of a bulk payload owed; 0 if none.
    mutable bool                      _held        = false; ///< Part of a value is held, or a whole one (COMPLETE).
    mutable bool                      _again       = false; ///< Nothing of the held value decoded: decode_again() next.
};

// ============================================================================
// Simple non-streaming parser for complete data
// ============================================================================

/**
 * @brief One-shot parse of complete RESP data
 * @param data Complete RESP wire data
 * @param config Parser configuration (optional); `strict_mode` refuses bytes after the value
 * @return Parsed Value or ParseError
 */
template <typename Abi = ParseResult<Value>>
[[nodiscard]] inline ParseResult<Value>
parse(std::string_view data, const ParserConfig &config = {}) {
    RespParser parser(config);
    if (!parser.feed(data)) {
        return make_parse_error(ParseErrorCode::BUFFER_OVERFLOW);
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
