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
#include <cassert>
#include <cstddef>
#include <cstring>
#include <functional>
#include <memory>
#include <new>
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

/**
 * @class InputBuffer
 * @brief Owning buffer for streaming RESP data ingestion: the buffered bytes are always one contiguous run.
 *
 * Accumulates inbound bytes across socket reads and exposes them for parsing through @ref readable_span, @ref peek,
 * @ref find_crlf, @ref extract_line and @ref extract_bytes. The bytes never wrap around the end of the storage: when
 * its tail cannot take a read, @ref append brings the unread bytes back to the start of the storage if they fit there
 * with the read, else grows the storage to twice what they and the read need, up to @ref MAX_CAPACITY
 * (input_capacity_for() says which): an append that fits in the storage never grows it. A caller that leaves
 * unread bytes close to the capacity pays that move on every append; consuming every complete reply after each append
 * (RespParser::parse_all()), or a larger capacity, avoids it. The storage is decided at an append that does not fit
 * behind the unread bytes, and when an append finds the buffer empty over storage larger than its floor -- the
 * capacity asked of the constructor, at least @ref DEFAULT_CAPACITY --, on a measure of the most the buffer held that
 * loses an eighth at each decision: a storage whose measure is at most an eighth of it is replaced by twice the
 * measure, at least the floor: the storage is brought down to the floor, never below. A storage that starts below the
 * floor -- a smaller capacity asked of the constructor, a moved-from buffer's none -- grows as its appends need, as any
 * other. A storage grown for a reply stays through at least ten decisions without it, and a need that stays low
 * brings it down in steps.
 * Nothing else allocates or frees storage: @ref consume, @ref reset and @ref compact move cursors and bytes only. One
 * byte of the storage stays free: the buffer holds at most MAX_CAPACITY - 1 bytes. A view from @ref readable_span
 * stays valid until the next append, or @ref compact of a buffer that holds bytes.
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
    /// A storage above the floor whose measure (@ref DECAY_DIVISOR) is at most 1/SHRINK_DIVISOR of it is replaced by
    /// twice the measure: eight times below the point where it grows (full), so replies within a factor eight keep it.
    static constexpr size_t SHRINK_DIVISOR = 8;
    /// At each decision the measure -- the most the buffer held -- loses 1/DECAY_DIVISOR of itself, and the append it
    /// makes raises it to what the buffer then holds: a storage grown for a reply stays through at least ten decisions
    /// without it (7/8 to the 11th power is under 1/4), and a need that stays low brings it down in steps.
    static constexpr size_t DECAY_DIVISOR = 8;

    /**
     * @brief Construct a buffer with the given initial storage capacity.
     * @param initial_capacity Number of bytes the storage starts with (defaults to @ref DEFAULT_CAPACITY), at least
     *                         one and at most @ref MAX_CAPACITY. The floor is the larger of it and the default: a
     *                         storage brought down stops there; one that starts below it grows as its appends need.
     */
    explicit InputBuffer(size_t initial_capacity = DEFAULT_CAPACITY)
        : _capacity(starting_capacity(initial_capacity, MAX_CAPACITY))
        , _buffer(new char[_capacity])
        , _read_pos(0)
        , _write_pos(0)
        , _held_most(0)
        , _floor(std::max(_capacity, DEFAULT_CAPACITY)) {}

    InputBuffer(const InputBuffer &)            = delete;
    InputBuffer &operator=(const InputBuffer &) = delete;

    /// Take the storage and its floor; the source is left empty (cursors at zero) over no storage, its floor kept.
    InputBuffer(InputBuffer &&other) noexcept
        : _capacity(std::exchange(other._capacity, 0))
        , _buffer(std::move(other._buffer))
        , _read_pos(std::exchange(other._read_pos, 0))
        , _write_pos(std::exchange(other._write_pos, 0))
        , _held_most(std::exchange(other._held_most, 0))
        , _floor(other._floor) {}

    /// Take the storage and its floor; the source is left empty (cursors at zero) over no storage, its floor kept.
    InputBuffer &
    operator=(InputBuffer &&other) noexcept {
        if (this != &other) {
            _capacity  = std::exchange(other._capacity, 0);
            _buffer    = std::move(other._buffer);
            _read_pos  = std::exchange(other._read_pos, 0);
            _write_pos = std::exchange(other._write_pos, 0);
            _held_most = std::exchange(other._held_most, 0);
            _floor     = other._floor;
        }
        return *this;
    }

    /**
     * @brief Discard all buffered data: the cursors go back to the front, the storage stays.
     */
    void
    reset() noexcept {
        _read_pos  = 0;
        _write_pos = 0;
    }

    /**
     * @brief The storage's size, in bytes.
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
     * @brief The storage's free bytes once the unread ones are at the front, the one kept free excluded.
     * @return That count; 0 without storage. An append of at most that many bytes never grows the storage: when the
     *         tail cannot take it, the unread bytes go back to the start of the storage, which holds them and it.
     */
    [[nodiscard]] size_t
    available() const noexcept {
        return _capacity == 0 ? 0 : _capacity - size() - 1;
    }

    /**
     * @brief Append a block of bytes, moving the unread bytes to the front or growing storage as needed.
     * @param data Bytes to copy into the buffer (may be empty), never bytes of its own storage -- what @ref
     *             readable_span gave --: the append may move or free them before it copies them (asserted).
     * @return @c true on success; @c false if the required capacity would
     *         exceed @ref MAX_CAPACITY.
     */
    bool
    append(std::span<const char> data) {
        if (data.empty())
            return true;
        assert(!(std::less<const char *>{}(data.data(), _buffer.get() + _capacity)
                 && std::less<const char *>{}(_buffer.get(), data.data() + data.size()))
               && "InputBuffer::append() of the buffer's own bytes");

        // The tail takes the bytes when one byte of it stays free, unless the buffer is empty over storage above its
        // floor; otherwise make_room() decides the storage (zero storage has no tail: it grows, without a branch of
        // its own here). An empty buffer has both cursors at 0: emptying it put them there.
        if (data.size() >= _capacity - _write_pos || (_write_pos == 0 && _capacity > _floor)) [[unlikely]] {
            if (!make_room(data.size())) {
                return false;
            }
        }
        std::memcpy(_buffer.get() + _write_pos, data.data(), data.size());
        _write_pos += data.size();
        _held_most = std::max(_held_most, _write_pos - _read_pos);
        return true;
    }

    /**
     * @brief Every readable byte, as one contiguous run.
     * @return A view over the unconsumed bytes (possibly empty), valid until the next append, or @ref compact of
     *         a buffer that holds bytes: an append may move or free them, whatever @ref available said.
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
     * @param bytes Number of bytes to consume; clamped to @ref size(). An emptied buffer starts again at the front; its
     *              storage stays until the next append decides it.
     */
    void
    consume(size_t bytes) noexcept {
        if (bytes < size()) {
            _read_pos += bytes;
            return;
        }
        _read_pos = _write_pos = 0;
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
     * On a buffer that holds bytes it moves every one of them, at every call; on an empty buffer it does nothing. The
     * storage stays. A view from @ref readable_span of a buffer that holds bytes does not outlive it.
     */
    void
    compact() noexcept {
        move_to_front();
    }

protected:
    /**
     * @brief The storage a request of @p needed more bytes takes when the tail of @p capacity cannot: @p size bytes are
     *        held, one byte stays free, under @p limit.
     * @return 0 if `size + needed + 1 > limit`, computed without wrapping: refused, whatever @p capacity is. @p capacity
     *         -- the held bytes go back to the start -- if `size + needed + 1` fits in it: a request that fits never grows
     *         the storage. Else twice `size + needed + 1`, at most @p limit.
     */
    [[nodiscard]] static constexpr size_t
    input_capacity_for(size_t size, size_t needed, size_t capacity, size_t limit) noexcept {
        if (needed >= limit || size >= limit - needed)
            return 0;
        const size_t required = size + needed + 1;
        if (required <= capacity)
            return capacity;
        return required <= limit / 2 ? 2 * required : limit;
    }

    /// The storage a buffer constructed for @p requested bytes takes: at least one byte, at most @p limit.
    [[nodiscard]] static constexpr size_t
    starting_capacity(size_t requested, size_t limit) noexcept {
        return requested == 0 ? 1 : requested < limit ? requested : limit;
    }

private:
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
     * @brief Decide the storage for @p needed more bytes -- the cold half of append(), kept out of line, entered when
     *        the tail cannot take them or the buffer is empty over storage above its floor.
     *
     * The measure is the most the buffer held, the unread bytes with the request and the free byte included; it
     * loses 1/@ref DECAY_DIVISOR of itself at each decision, and append() raises it to what the buffer holds after.
     * A storage above the floor whose measure is at most 1/@ref SHRINK_DIVISOR of it is replaced by twice the measure,
     * at least the floor; if that allocation fails, the storage is kept and the rule below goes on. Otherwise, when the
     * tail cannot take the request, the unread bytes go back to the start of the storage in place if they and the
     * request fit there, else the storage grows (input_capacity_for()). A new storage receives the unread
     * bytes only.
     * @return @c false if the request would take the storage past @ref MAX_CAPACITY.
     */
    QB_NOINLINE QB_COLD bool
    make_room(size_t needed) {
        const size_t grown = input_capacity_for(size(), needed, _capacity, MAX_CAPACITY);
        if (grown == 0) {
            return false; // Exceeds max capacity, whatever capacity the storage has now
        }
        const size_t most = std::max(_held_most, size() + needed + 1);
        _held_most        = most - most / DECAY_DIVISOR; // the measure decays at every decision
        if (_capacity > _floor && most <= _capacity / SHRINK_DIVISOR) {
            try {
                replace_storage(std::max(_floor, 2 * most));
                return true;
            } catch (const std::bad_alloc &) { // an economy that cannot be made: the storage stays
            }
        }
        if (needed < _capacity - _write_pos)
            return true; // an empty buffer whose storage stays: the tail takes the request
        if (grown == _capacity)
            move_to_front();
        else
            replace_storage(grown);
        return true;
    }

    /// New storage of @p capacity bytes takes the unread bytes at its front; on std::bad_alloc nothing changed.
    void
    replace_storage(size_t capacity) {
        std::unique_ptr<char[]> storage(new char[capacity]);
        const size_t            held = size();
        if (held != 0) // memcpy's source must not be null, even for zero bytes
            std::memcpy(storage.get(), _buffer.get() + _read_pos, held);
        _buffer    = std::move(storage);
        _capacity  = capacity;
        _read_pos  = 0;
        _write_pos = held;
    }

    // The storage: _capacity bytes from `new char[]`, default-initialized -- never filled with zeros. No byte of it is
    // read before it was written: the readable range is [_read_pos, _write_pos), which append() wrote, and a growth or
    // a slide copies that range only. Zero storage (a moved-from buffer) holds no allocation.
    size_t                  _capacity;
    std::unique_ptr<char[]> _buffer;
    size_t                  _read_pos;
    size_t                  _write_pos;
    size_t                  _held_most; ///< The measure: the most the buffer held, decayed at each make_room().
    size_t                  _floor;     ///< A storage brought down stops there: the asked capacity, at least the default.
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
