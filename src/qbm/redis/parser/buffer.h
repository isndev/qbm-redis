/**
 * @file qbm/redis/parser/buffer.h
 * @brief Streaming byte buffers for RESP parsing.
 *
 * Provides two complementary buffer types used by the RESP parser:
 *   - @ref qb::redis::parser::InputBuffer : an owning buffer that accumulates
 *     inbound bytes across socket reads and keeps them in one contiguous run.
 *   - @ref qb::redis::parser::ViewBuffer : a non-owning cursor over contiguous
 *     external memory, enabling zero-copy line/byte extraction.
 *
 * @author qb - C++ Actor Framework
 * @copyright Copyright (c) 2011-2026 qb - isndev (cpp.actor)
 * Licensed under the Apache License, Version 2.0 (http://www.apache.org/licenses/LICENSE-2.0)
 * @ingroup Redis
 */
#ifndef QBM_REDIS_PARSER_BUFFER_H
#define QBM_REDIS_PARSER_BUFFER_H

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <qb/utility/branch_hints.h>

namespace qb::redis::parser {

// ============================================================================
// Contiguous buffer for streaming RESP data
// ============================================================================

namespace detail {
/**
 * @brief The storage a request of @p needed more bytes takes when the tail of @p capacity cannot: @p size bytes are
 *        held, one byte stays free, under @p limit.
 * @return 0 if `size + needed + 1 > limit`, computed without wrapping: refused, whatever @p capacity is. @p capacity
 *         -- the held bytes slide to the front -- if `size + needed + 1` is at most half of it. Else twice
 *         `size + needed + 1`, at most @p limit: at the limit the held bytes slide whenever they fit.
 */
[[nodiscard]] constexpr size_t
input_capacity_for(size_t size, size_t needed, size_t capacity, size_t limit) noexcept {
    if (needed >= limit || size >= limit - needed)
        return 0;
    const size_t required = size + needed + 1;
    if (required <= capacity / 2)
        return capacity;
    return required <= limit / 2 ? 2 * required : limit;
}

/// The storage a buffer constructed for @p requested bytes takes: at least one byte, at most @p limit.
[[nodiscard]] constexpr size_t
initial_capacity(size_t requested, size_t limit) noexcept {
    return requested == 0 ? 1 : requested < limit ? requested : limit;
}
} // namespace detail

/**
 * @class InputBuffer
 * @brief Owning buffer for streaming RESP data ingestion: the buffered bytes are always one contiguous run.
 *
 * Accumulates inbound bytes across socket reads and exposes them for parsing through @ref readable_span, @ref peek,
 * @ref find_crlf, @ref extract_line and @ref extract_bytes. The bytes never wrap around the end of the storage: when
 * its tail cannot take a read, @ref append slides the unread bytes to the front in place if they fill at most half
 * of the storage with the read, else grows the storage to twice what they and the read need, up to @ref MAX_CAPACITY
 * (detail::input_capacity_for() says which). Either way at least as many bytes as it moved fit behind them before the
 * next move: below MAX_CAPACITY the bytes moved stay under twice the bytes appended. Once the buffer is empty -- every
 * byte consumed, or @ref reset -- storage larger than @ref DEFAULT_CAPACITY is given back. One byte of the storage
 * stays free: the buffer holds at most MAX_CAPACITY - 1 bytes. A view from @ref readable_span stays valid until the
 * next call that is not `const`.
 *
 * The type is move-only (non-copyable, movable). Zero storage -- what a moved-from buffer holds -- is a valid empty
 * buffer that the next append grows (Huly QB-631).
 */
class InputBuffer {
public:
    /// Default initial storage capacity, in bytes (16 KiB).
    static constexpr size_t DEFAULT_CAPACITY = 16 * 1024;
    /// Hard upper bound on storage capacity, in bytes (512 MiB).
    static constexpr size_t MAX_CAPACITY = 512 * 1024 * 1024;

    /**
     * @brief Construct a buffer with the given initial storage capacity.
     * @param initial_capacity Number of bytes to pre-allocate (defaults to @ref DEFAULT_CAPACITY), at least one and
     *                         at most @ref MAX_CAPACITY.
     */
    explicit InputBuffer(size_t initial_capacity = DEFAULT_CAPACITY)
        : _capacity(detail::initial_capacity(initial_capacity, MAX_CAPACITY))
        , _buffer(new char[_capacity])
        , _read_pos(0)
        , _write_pos(0) {}

    InputBuffer(const InputBuffer &)            = delete;
    InputBuffer &operator=(const InputBuffer &) = delete;

    /// Take the storage; the source is left empty (cursors at zero) over no storage.
    InputBuffer(InputBuffer &&other) noexcept
        : _capacity(std::exchange(other._capacity, 0))
        , _buffer(std::move(other._buffer))
        , _read_pos(std::exchange(other._read_pos, 0))
        , _write_pos(std::exchange(other._write_pos, 0)) {}

    /// Take the storage; the source is left empty whatever storage it keeps.
    InputBuffer &
    operator=(InputBuffer &&other) noexcept {
        if (this != &other) {
            _capacity  = std::exchange(other._capacity, 0);
            _buffer    = std::move(other._buffer);
            _read_pos  = std::exchange(other._read_pos, 0);
            _write_pos = std::exchange(other._write_pos, 0);
        }
        return *this;
    }

    /**
     * @brief Discard all buffered data; storage allocated past @ref DEFAULT_CAPACITY is given back.
     */
    void
    reset() noexcept {
        _read_pos  = 0;
        _write_pos = 0;
        if (_capacity > DEFAULT_CAPACITY) [[unlikely]]
            release_storage();
    }

    /**
     * @brief The storage's size, in bytes: what the bytes may fill, one byte kept free, before the storage grows.
     * @return The size of the storage the buffer holds.
     */
    [[nodiscard]] size_t
    capacity() const noexcept {
        return _capacity;
    }

    /**
     * @brief Number of bytes currently readable.
     * @return Count of unconsumed bytes.
     */
    [[nodiscard]] size_t
    size() const noexcept {
        return _write_pos - _read_pos;
    }

    /**
     * @brief Whether the buffer holds no readable data.
     * @return @c true if there is nothing to read.
     */
    [[nodiscard]] bool
    empty() const noexcept {
        return _read_pos == _write_pos;
    }

    /**
     * @brief Usable space for appending without growing storage.
     * @return Free bytes once the unread ones are at the front, the one kept free excluded; 0 without storage.
     */
    [[nodiscard]] size_t
    available() const noexcept {
        return _capacity == 0 ? 0 : _capacity - size() - 1;
    }

    /**
     * @brief Append a block of bytes, moving the unread bytes to the front or growing storage as needed.
     * @param data Bytes to copy into the buffer (may be empty).
     * @return @c true on success; @c false if the required capacity would
     *         exceed @ref MAX_CAPACITY.
     */
    bool
    append(std::span<const char> data) {
        if (data.empty())
            return true;

        // The tail takes the bytes when one byte of it stays free; otherwise ensure_space() moves the unread bytes to
        // the front, or grows the storage (zero storage has no tail: it grows, without a branch of its own here).
        if (data.size() >= _capacity - _write_pos) {
            if (!ensure_space(data.size())) {
                return false;
            }
        }
        std::memcpy(_buffer.get() + _write_pos, data.data(), data.size());
        _write_pos += data.size();
        return true;
    }

    /**
     * @brief Every readable byte, as one contiguous run.
     * @return A view over the unconsumed bytes (possibly empty), valid until the next call that is not `const`.
     */
    [[nodiscard]] std::span<const char>
    readable_span() const noexcept {
        return std::span<const char>(_buffer.get() + _read_pos, _write_pos - _read_pos);
    }

    /**
     * @brief The bytes after the first run when data wraps: since 3.4 the bytes are always one run.
     * @return An empty span, always: a caller that reads both runs reads every byte through @ref readable_span.
     */
    [[nodiscard]] std::span<const char>
    readable_span_second() const noexcept {
        return {};
    }

    /**
     * @brief Advance the read position, discarding consumed bytes.
     * @param bytes Number of bytes to consume; clamped to @ref size(). An emptied buffer starts again at the front and
     *              gives back storage allocated past @ref DEFAULT_CAPACITY, as @ref reset() does: nothing waits there.
     */
    void
    consume(size_t bytes) noexcept {
        if (bytes < size()) {
            _read_pos += bytes;
            return;
        }
        _read_pos = _write_pos = 0;
        if (_capacity > DEFAULT_CAPACITY) [[unlikely]]
            release_storage();
    }

    /**
     * @brief Read a byte at the given offset without consuming it.
     * @param offset Distance from the current read position (default 0).
     * @return The byte, or @c std::nullopt if @p offset is out of range.
     */
    [[nodiscard]] std::optional<char>
    peek(size_t offset = 0) const noexcept {
        if (offset >= size())
            return std::nullopt;

        return _buffer[_read_pos + offset];
    }

    /**
     * @brief Locate the first CRLF (\\r\\n) sequence in the readable data.
     * @return Offset of the CR relative to the read position, or
     *         @c std::nullopt if no CRLF is present.
     */
    [[nodiscard]] std::optional<size_t>
    find_crlf() const noexcept {
        const auto bytes = readable_span();
        for (size_t i = 0; i + 1 < bytes.size(); ++i) {
            if (bytes[i] == '\r' && bytes[i + 1] == '\n') {
                return i; // Position of CR
            }
        }
        return std::nullopt;
    }

    /**
     * @brief Extract one CRLF-terminated line, consuming it and its CRLF.
     * @return The line contents without the trailing CRLF, or
     *         @c std::nullopt if no complete line is buffered yet.
     */
    [[nodiscard]] std::optional<std::string>
    extract_line() {
        auto crlf_pos = find_crlf();
        if (!crlf_pos)
            return std::nullopt;

        std::string result(readable_span().data(), *crlf_pos);
        consume(*crlf_pos + 2); // the line and its CRLF
        return result;
    }

    /**
     * @brief Extract exactly @p n bytes, consuming them.
     * @param n Number of bytes to extract.
     * @return The extracted bytes, or @c std::nullopt if fewer than @p n bytes
     *         are buffered.
     */
    [[nodiscard]] std::optional<std::string>
    extract_bytes(size_t n) {
        if (n > size())
            return std::nullopt;

        std::string result = n == 0 ? std::string() : std::string(readable_span().data(), n);
        consume(n);
        return result;
    }

    /**
     * @brief Move the unread bytes to the front of the storage.
     *
     * The bytes are one run already: nothing needs it before a read, and neither the parser nor the client calls it.
     * On an empty buffer it gives storage larger than @ref DEFAULT_CAPACITY back, as emptying the buffer did. A view
     * from @ref readable_span does not outlive it.
     */
    void
    compact() noexcept {
        if (empty()) { // both cursors are at 0: emptying the buffer put them there
            if (_capacity > DEFAULT_CAPACITY) [[unlikely]]
                release_storage();
            return;
        }
        move_to_front();
    }

private:
    /// The storage allocated past the default, given back once the buffer is empty: a default-sized storage takes its
    /// place. If that allocation fails, the storage the buffer has is kept.
    QB_NOINLINE QB_COLD void
    release_storage() noexcept {
        try {
            _buffer.reset(new char[DEFAULT_CAPACITY]); // the old storage is freed once the new one exists
            _capacity = DEFAULT_CAPACITY;
        } catch (...) { // nothing to give back without new storage: the buffer keeps what it holds
        }
    }

    /// The unread bytes, moved in place to the front of the storage.
    void
    move_to_front() noexcept {
        if (_read_pos == 0)
            return;
        const size_t held = size();
        std::memmove(_buffer.get(), _buffer.get() + _read_pos, held);
        _read_pos  = 0;
        _write_pos = held;
    }

    /**
     * @brief Make room for @p needed more bytes -- the cold half of append(), kept out of line: the unread bytes slide
     *        to the front in place when they and the read fill at most half the storage, else the storage grows
     *        (detail::input_capacity_for()).
     * @return @c false if the request would take the storage past @ref MAX_CAPACITY.
     */
    QB_NOINLINE QB_COLD bool
    ensure_space(size_t needed) {
        const size_t grown = detail::input_capacity_for(size(), needed, _capacity, MAX_CAPACITY);
        if (grown == 0) {
            return false; // Exceeds max capacity, whatever capacity the storage has now
        }
        if (grown == _capacity) {
            move_to_front();
            return true;
        }

        // Fresh storage; only the unread bytes are copied, to its front.
        std::unique_ptr<char[]> storage(new char[grown]);
        const size_t            held = size();
        if (held != 0) // memcpy's source must not be null, even for zero bytes
            std::memcpy(storage.get(), _buffer.get() + _read_pos, held);
        _buffer    = std::move(storage);
        _capacity  = grown;
        _read_pos  = 0;
        _write_pos = held;
        return true;
    }

    // The storage: _capacity bytes from `new char[]`, default-initialized -- never filled with zeros. No byte of it is
    // read before it was written: the readable range is [_read_pos, _write_pos), which append() wrote, and a growth or
    // a slide copies that range only. Zero storage (a moved-from buffer) holds no allocation.
    size_t                  _capacity;
    std::unique_ptr<char[]> _buffer;
    size_t                  _read_pos;
    size_t                  _write_pos;
};

// ============================================================================
// View buffer for parsing from external memory (zero-copy where possible)
// ============================================================================

/**
 * @class ViewBuffer
 * @brief Non-owning cursor over contiguous data for zero-copy RESP parsing.
 *
 * Wraps an externally owned, contiguous byte range and tracks a read position
 * within it. Line and byte extraction return @c std::string_view aliases into
 * the underlying memory (no copy); convenience overloads producing owned
 * @c std::string copies are also provided.
 *
 * The caller must keep the referenced memory alive for the lifetime of any view
 * returned by this buffer.
 */
class ViewBuffer {
public:
    /**
     * @brief Construct a view over the given contiguous byte range.
     * @param data Externally owned bytes to parse; must outlive this buffer.
     */
    explicit ViewBuffer(std::span<const char> data) noexcept
        : _data(data)
        , _position(0) {}

    /**
     * @brief Rebind the view to a new byte range and rewind to its start.
     * @param data New externally owned bytes to parse.
     */
    void
    reset(std::span<const char> data) noexcept {
        _data     = data;
        _position = 0;
    }

    /**
     * @brief The full underlying byte range.
     * @return The complete span this view was constructed over.
     */
    [[nodiscard]] std::span<const char>
    data() const noexcept {
        return _data;
    }

    /**
     * @brief Total size of the underlying data, in bytes.
     * @return The size of the full span.
     */
    [[nodiscard]] size_t
    size() const noexcept {
        return _data.size();
    }

    /**
     * @brief Number of bytes left to read from the current position.
     * @return Count of unconsumed bytes.
     */
    [[nodiscard]] size_t
    remaining() const noexcept {
        return _data.size() - _position;
    }

    /**
     * @brief Whether the cursor has reached the end of the data.
     * @return @c true if no bytes remain.
     */
    [[nodiscard]] bool
    empty() const noexcept {
        return _position >= _data.size();
    }

    /**
     * @brief Current read position (offset from the start of the data).
     * @return The cursor offset.
     */
    [[nodiscard]] size_t
    position() const noexcept {
        return _position;
    }

    /**
     * @brief Advance the cursor by @p bytes.
     * @param bytes Number of bytes to skip; clamped to the end of the data.
     */
    void
    consume(size_t bytes) noexcept {
        _position += std::min(bytes, _data.size() - _position);
    }

    /**
     * @brief Read a byte at the given offset from the cursor without consuming.
     * @param offset Distance from the current position (default 0).
     * @return The byte, or @c std::nullopt if @p offset is out of range.
     */
    // Bounds checks are written as `offset >= remaining` rather than
    // `_position + offset >= size` so a huge offset cannot overflow size_t and wrap
    // past the guard into an out-of-bounds index. `_position <= _data.size()` always
    // holds (consume() clamps, reset() zeroes), so `size - _position` never underflows.
    [[nodiscard]] std::optional<char>
    peek(size_t offset = 0) const noexcept {
        if (offset >= _data.size() - _position)
            return std::nullopt;
        return _data[_position + offset];
    }

    /**
     * @brief View of all remaining bytes from the current position.
     * @return A span over the unconsumed bytes.
     */
    [[nodiscard]] std::span<const char>
    current() const noexcept {
        return _data.subspan(_position);
    }

    /**
     * @brief View of the next @p n bytes without consuming them.
     * @param n Number of bytes to view.
     * @return A span over the next @p n bytes, or an empty span if fewer than
     *         @p n bytes remain.
     */
    // Overflow-safe bound: see peek().
    [[nodiscard]] std::span<const char>
    get(size_t n) const noexcept {
        if (n > _data.size() - _position) {
            return {};
        }
        return _data.subspan(_position, n);
    }

    /**
     * @brief Locate the first CRLF (\\r\\n) at or after the current position.
     * @return Offset of the CR relative to the current position, or
     *         @c std::nullopt if no CRLF is found.
     */
    [[nodiscard]] std::optional<size_t>
    find_crlf() const noexcept {
        for (size_t i = _position; i + 1 < _data.size(); ++i) {
            if (_data[i] == '\r' && _data[i + 1] == '\n') {
                return i - _position; // Offset from current position
            }
        }
        return std::nullopt;
    }

    /**
     * @brief Extract one CRLF-terminated line as a zero-copy view.
     *
     * On success the cursor is advanced past the line and its CRLF.
     *
     * @return A view of the line contents without the trailing CRLF, or
     *         @c std::nullopt if no complete line is available. The view aliases
     *         the underlying data and is valid only while that data lives.
     */
    [[nodiscard]] std::optional<std::string_view>
    extract_line_view() {
        auto crlf_pos = find_crlf();
        if (!crlf_pos)
            return std::nullopt;

        auto result = _data.subspan(_position, *crlf_pos);
        consume(*crlf_pos + 2); // Skip CRLF

        return std::string_view(result.data(), result.size());
    }

    /**
     * @brief Extract one CRLF-terminated line as an owned copy.
     * @return The line contents without the trailing CRLF, or
     *         @c std::nullopt if no complete line is available.
     */
    [[nodiscard]] std::optional<std::string>
    extract_line() {
        auto view = extract_line_view();
        if (!view)
            return std::nullopt;
        return std::string(*view);
    }

    /**
     * @brief Extract exactly @p n bytes as a zero-copy view, advancing the cursor.
     * @param n Number of bytes to extract.
     * @return A view of the @p n bytes, or @c std::nullopt if fewer than @p n
     *         bytes remain. The view aliases the underlying data and is valid
     *         only while that data lives.
     */
    // Overflow-safe bound: see peek().
    [[nodiscard]] std::optional<std::string_view>
    extract_bytes_view(size_t n) {
        if (n > _data.size() - _position)
            return std::nullopt;

        auto result = _data.subspan(_position, n);
        consume(n);
        return std::string_view(result.data(), result.size());
    }

    /**
     * @brief Extract exactly @p n bytes as an owned copy, advancing the cursor.
     * @param n Number of bytes to extract.
     * @return The @p n bytes, or @c std::nullopt if fewer than @p n bytes remain.
     */
    [[nodiscard]] std::optional<std::string>
    extract_bytes(size_t n) {
        auto view = extract_bytes_view(n);
        if (!view)
            return std::nullopt;
        return std::string(*view);
    }

    /**
     * @brief Consume a CRLF (\\r\\n) at the current position if present.
     * @return @c true if a CRLF was found and consumed; @c false otherwise
     *         (the cursor is left unchanged on failure).
     */
    [[nodiscard]] bool
    skip_crlf() {
        if (_position + 2 > _data.size())
            return false;
        if (_data[_position] != '\r' || _data[_position + 1] != '\n')
            return false;
        consume(2);
        return true;
    }

private:
    std::span<const char> _data;
    size_t                _position;
};

} // namespace qb::redis::parser

#endif // QBM_REDIS_PARSER_BUFFER_H
