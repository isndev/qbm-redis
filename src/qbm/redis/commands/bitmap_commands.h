/**
 * @file qbm/redis/commands/bitmap_commands.h
 * @brief Redis bitmap command mixin (BITCOUNT, BITFIELD, BITOP, BITPOS, GETBIT,
 *
 *        SETBIT, BITFIELD_RO) providing both coroutine and callback interfaces.
 *
 *            SPDX-License-Identifier: Apache-2.0
 *
 * @author qb - C++ Actor Framework
 * @copyright Copyright (c) 2011-2026 qb - isndev (cpp.actor)
 * Licensed under the Apache License, Version 2.0 (http://www.apache.org/licenses/LICENSE-2.0)
 * @ingroup Redis
 */
#ifndef QBM_REDIS_BITMAP_COMMANDS_H
#define QBM_REDIS_BITMAP_COMMANDS_H

#include "../reply.h"
#include "../stats.h"

// <sys/param.h> defines a macro setbit(a, i): it is set aside while a command has its name, and put back at the end.
#pragma push_macro("setbit")
#undef setbit

namespace qb::redis {

/**
 * @class bitmap_commands
 * @brief Provides Redis bitmap command implementations.
 *
 * This class implements Redis bitmap operations, which provide a way to manipulate
 * string values as arrays of bits. Each command has both coroutine and asynchronous
 * versions.
 *
 * Redis bitmaps are implemented as strings, where each byte represents 8 bits.
 * They are very space efficient and provide fast operations for counting bits,
 * finding bit positions, and performing bitwise operations.
 *
 * @tparam Derived The derived class type (CRTP pattern)
 */
template <typename Derived>
class bitmap_commands {
private:
    constexpr Derived &
    derived() {
        return static_cast<Derived &>(*this);
    }

public:
    /**
     * @brief Count the number of set bits (population counting) in a string (coroutine awaitable).
     *
     * By default all the bytes contained in the string are examined. It is possible
     * to specify the counting operation only in an interval passing the additional
     * arguments start and end.
     *
     * @param key The key storing the string value
     * @param start Start offset (inclusive), 0-based. Negative values count from the end
     * of the string
     * @param end End offset (inclusive). Negative values count from the end of the
     * string
     * @return redis_awaiter yielding Reply<long long>
     * @note If start and end are not specified, the entire string is examined
     * @note Time complexity: O(N) where N is the number of bytes examined
     * @see https://redis.io/commands/bitcount
     */
    auto
    bitcount(const std::string &key, long long start = 0, long long end = -1) {
        return derived().template make_coro_command<long long>([self = detail::awaited_on(this), key = key, start, end](auto &&callback) {
            self->bitcount(std::move(callback), key, start, end);
        });
    }

    /**
     * @brief Asynchronous version of the BITCOUNT command.
     *
     * @param func Callback function to handle the result
     * @param key The key storing the string value
     * @param start Start offset (inclusive), 0-based. Negative values count from the end
     * of the string
     * @param end End offset (inclusive). Negative values count from the end of the
     * string
     * @return Reference to the derived class
     * @see https://redis.io/commands/bitcount
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<long long> &&>, Derived &>
    bitcount(Func &&func, const std::string &key, long long start = 0, long long end = -1) {
        return derived().template command<long long>(std::forward<Func>(func), detail::verb<"BITCOUNT">, key, start, end);
    }

    /**
     * @brief Perform arbitrary bitfield integer operations on strings (coroutine awaitable).
     *
     * The command treats a Redis string as an array of bits, and is capable of
     * addressing specific integer fields of varying bit widths and arbitrary
     * non (necessarily) aligned offset.
     *
     * @param key The key storing the string value
     * @param operations Vector of operations to perform
     * @return redis_awaiter yielding Reply<std::vector<std::optional<long long>>>
     * @note Time complexity: O(1) for each operation
     * @see https://redis.io/commands/bitfield
     */
    auto
    bitfield(const std::string &key, const std::vector<std::string> &operations) {
        return derived().template make_coro_command<std::vector<std::optional<long long>>>(
            [self = detail::awaited_on(this), key = key, operations = operations](auto &&callback) {
                self->bitfield(std::move(callback), key, operations);
            });
    }

    /**
     * @brief Asynchronous version of the BITFIELD command.
     *
     * @param func Callback function to handle the result
     * @param key The key storing the string value
     * @param operations Vector of operations to perform
     * @return Reference to the derived class
     * @see https://redis.io/commands/bitfield
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<std::vector<std::optional<long long>>> &&>, Derived &>
    bitfield(Func &&func, const std::string &key, const std::vector<std::string> &operations) {
        return derived().template command<std::vector<std::optional<long long>>>(std::forward<Func>(func), detail::verb<"BITFIELD">, key,
                                                                                 operations);
    }

    /**
     * @brief Perform bitwise operations between strings (coroutine awaitable).
     *
     * Performs a bitwise operation between multiple keys (containing string values)
     * and stores the result in the destination key.
     *
     * @param operation The bitwise operation to perform (AND, OR, XOR, NOT)
     * @param destkey The key to store the result
     * @param keys Vector of keys to perform the operation on
     * @return redis_awaiter yielding Reply<long long>
     * @note Time complexity: O(N) where N is the size of the longest string
     * @see https://redis.io/commands/bitop
     */
    auto
    bitop(const std::string &operation, const std::string &destkey, const std::vector<std::string> &keys) {
        return derived().template make_coro_command<long long>(
            [self = detail::awaited_on(this), operation = operation, destkey = destkey, keys = keys](auto &&callback) {
                self->bitop(std::move(callback), operation, destkey, keys);
            });
    }

    /**
     * @brief Asynchronous version of the BITOP command.
     *
     * @param func Callback function to handle the result
     * @param operation The bitwise operation to perform (AND, OR, XOR, NOT)
     * @param destkey The key to store the result
     * @param keys Vector of keys to perform the operation on
     * @return Reference to the derived class
     * @see https://redis.io/commands/bitop
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<long long> &&>, Derived &>
    bitop(Func &&func, const std::string &operation, const std::string &destkey, const std::vector<std::string> &keys) {
        return derived().template command<long long>(std::forward<Func>(func), detail::verb<"BITOP">, operation, destkey, keys);
    }

    /**
     * @brief Find first bit set or cleared in a string (coroutine awaitable).
     *
     * Returns the position of the first bit set to 1 or 0 in a string.
     *
     * @param key The key storing the string value
     * @param bit The bit value to search for (0 or 1)
     * @param start Start offset (inclusive), 0-based. Negative values count from the end
     * of the string
     * @param end End offset (inclusive). Negative values count from the end of the
     * string
     * @return redis_awaiter yielding Reply<long long>
     * @note Returns -1 if no bit is found
     * @note Time complexity: O(N) where N is the number of bytes examined
     * @see https://redis.io/commands/bitpos
     */
    auto
    bitpos(const std::string &key, bool bit, std::optional<long long> start = std::nullopt, std::optional<long long> end = std::nullopt) {
        return derived().template make_coro_command<long long>([self = detail::awaited_on(this), key = key, bit, start, end](auto &&callback) {
            self->bitpos(std::move(callback), key, bit, start, end);
        });
    }

    /**
     * @brief Asynchronous version of the BITPOS command.
     *
     * @param func Callback function to handle the result
     * @param key The key storing the string value
     * @param bit The bit value to search for (0 or 1)
     * @param start Start offset (inclusive), 0-based. Negative values count from the end
     * of the string
     * @param end End offset (inclusive). Negative values count from the end of the
     * string
     * @return Reference to the derived class
     * @see https://redis.io/commands/bitpos
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<long long> &&>, Derived &>
    bitpos(Func &&func, const std::string &key, bool bit, std::optional<long long> start = std::nullopt,
           std::optional<long long> end = std::nullopt) {
        // BITPOS key bit [start [end [BYTE|BIT]]]. The open-ended search — finding the first CLEAR
        // bit in the implicit zero-padding PAST the end of the string — applies ONLY when `end` is
        // omitted. Forcing a default `end = -1` silently broke it: e.g. bitpos(key, 0) on an
        // all-ones value returned -1 instead of the bit position just past the last stored byte.
        // So emit start/end only when the caller supplied them, and never emit `end` without
        // `start` (Redis reads a lone trailing value as `start`). A nullopt optional is dropped
        // from both the argument count and the payload by put_in_pipe.
        // Built by an explicit guarded assignment rather than `start.has_value() ? end
        // : std::nullopt`, and that is deliberate — do not "simplify" it back. The
        // ternary merges `end` (whose payload is genuinely uninitialised while
        // disengaged) with a nullopt_t temporary; GCC 14 at -O3 loses the
        // engaged-implies-initialised correlation across the awaiter frame and reports
        //     error: '*(const long long int*)((char*)&emit_end + offsetof(...))' may be
        //            used uninitialized [-Werror=maybe-uninitialized]
        // in the earlier optional decoder; current code: qbm/redis/src/qbm/redis/reply.h:945-948,
        // inside to_redis_string's `if (opt) ... opt.value()`. It is a false positive, but QB_TESTS_WERROR
        // defaults to QB_CI so it is fatal on every runner and invisible on the
        // maintainer's clang. This spelling writes the payload only from a value GCC
        // can see initialised, and is the same set of emitted arguments.
        std::optional<long long> emit_end;
        if (start.has_value() && end.has_value()) {
            emit_end = *end;
        }
        return derived().template command<long long>(std::forward<Func>(func), detail::verb<"BITPOS">, key, bit ? 1 : 0, start, emit_end);
    }

    /**
     * @brief Get the value of a bit at offset in the string value stored at key (coroutine awaitable).
     *
     * Returns the bit value at offset in the string value stored at key.
     *
     * @param key The key storing the string value
     * @param offset The bit offset
     * @return redis_awaiter yielding Reply<long long> (0 or 1)
     * @note Time complexity: O(1)
     * @see https://redis.io/commands/getbit
     */
    auto
    getbit(const std::string &key, long long offset) {
        return derived().template make_coro_command<long long>(
            [self = detail::awaited_on(this), key = key, offset](auto &&callback) { self->getbit(std::move(callback), key, offset); });
    }

    /**
     * @brief Asynchronous version of the GETBIT command.
     *
     * @param func Callback function to handle the result
     * @param key The key storing the string value
     * @param offset The bit offset
     * @return Reference to the derived class
     * @see https://redis.io/commands/getbit
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<long long> &&>, Derived &>
    getbit(Func &&func, const std::string &key, long long offset) {
        return derived().template command<long long>(std::forward<Func>(func), detail::verb<"GETBIT">, key, offset);
    }

    /**
     * @brief Set or clear the bit at offset in the string value stored at key (coroutine awaitable).
     *
     * Sets or clears the bit at offset in the string value stored at key.
     *
     * @param key The key storing the string value
     * @param offset The bit offset
     * @param value The bit value to set (0 or 1)
     * @return redis_awaiter yielding Reply<long long> with the original bit value
     * @note Time complexity: O(1)
     * @note A program that includes `<sys/param.h>`, whose macro `setbit(a, i)` has this name, calls
     *       `(client.setbit)(key, offset, value)`.
     * @see https://redis.io/commands/setbit
     */
    auto
    setbit(const std::string &key, long long offset, bool value) {
        return derived().template make_coro_command<long long>([self = detail::awaited_on(this), key = key, offset, value](auto &&callback) {
            self->setbit(std::move(callback), key, offset, value);
        });
    }

    /**
     * @brief Asynchronous version of the SETBIT command.
     *
     * @param func Callback function to handle the result
     * @param key The key storing the string value
     * @param offset The bit offset
     * @param value The bit value to set (0 or 1)
     * @return Reference to the derived class
     * @see https://redis.io/commands/setbit
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<long long> &&>, Derived &>
    setbit(Func &&func, const std::string &key, long long offset, bool value) {
        return derived().template command<long long>(std::forward<Func>(func), detail::verb<"SETBIT">, key, offset, static_cast<int>(value));
    }

    /**
     * @brief Read-only variant of BITFIELD - only GET operations (coroutine awaitable)
     *
     * Performs read-only bitfield operations. Only GET subcommands are allowed.
     *
     * @param key The key storing the string value
     * @param operations Vector of GET operations (e.g. "i8", "0" for signed 8-bit at offset 0)
     * @return redis_awaiter yielding Reply<std::vector<std::optional<long long>>>
     * @note Time complexity: O(1) for each operation
     * @see https://redis.io/commands/bitfield_ro
     */
    auto
    bitfieldRo(const std::string &key, const std::vector<std::string> &operations) {
        return derived().template make_coro_command<std::vector<std::optional<long long>>>(
            [self = detail::awaited_on(this), key = key, operations = operations](auto &&callback) {
                self->bitfieldRo(std::move(callback), key, operations);
            });
    }

    /**
     * @brief Asynchronous version of bitfieldRo
     *
     * @tparam Func Callback function type
     * @param func Callback function to handle the result
     * @param key The key storing the string value
     * @param operations Vector of GET operations
     * @return Reference to the derived class
     * @see https://redis.io/commands/bitfield_ro
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<std::vector<std::optional<long long>>> &&>, Derived &>
    bitfieldRo(Func &&func, const std::string &key, const std::vector<std::string> &operations) {
        return derived().template command<std::vector<std::optional<long long>>>(std::forward<Func>(func), detail::verb<"BITFIELD_RO">, key,
                                                                                 operations);
    }
};

} // namespace qb::redis

#pragma pop_macro("setbit")

#endif // QBM_REDIS_BITMAP_COMMANDS_H
