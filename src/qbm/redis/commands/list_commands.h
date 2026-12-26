/**
 * @file qbm/redis/commands/list_commands.h
 * @brief Redis list command mixin for the qb Redis module.
 *
 * Provides the @ref qb::redis::list_commands CRTP mixin, which exposes the
 * Redis list command family (LPUSH/RPUSH, LPOP/RPOP, blocking pops, LMOVE,
 * LMPOP, LPOS, ...) in both coroutine-awaitable and callback-based forms.
 *
 * @author qb - C++ Actor Framework
 * @copyright Copyright (c) 2011-2026 qb - isndev (cpp.actor)
 * Licensed under the Apache License, Version 2.0 (http://www.apache.org/licenses/LICENSE-2.0)
 * @ingroup Redis
 */
#ifndef QBM_REDIS_LIST_COMMANDS_H
#define QBM_REDIS_LIST_COMMANDS_H

#include <chrono>
#include "../reply.h"
#include "../stats.h"

namespace qb::redis {

/**
 * @class list_commands
 * @brief Provides Redis list command implementations.
 *
 * This class implements Redis list operations, which provide an ordered collection
 * of strings. Commands return awaiters for coroutine-first async I/O.
 *
 * Redis lists are implemented as linked lists, which provide fast operations
 * when adding elements to the head or tail, as well as manipulating elements
 * at both ends.
 *
 * @tparam Derived The derived class type (CRTP pattern)
 */
template <typename Derived>
class list_commands {
private:
    constexpr Derived &
    derived() {
        return static_cast<Derived &>(*this);
    }

public:
    // =============== Basic List Operations ===============

    /**
     * @brief Get the length of the list (coroutine awaitable).
     * @param key Key where the list is stored.
     * @return redis_awaiter yielding Reply<long long>
     * @see https://redis.io/commands/llen
     */
    auto
    llen(const std::string &key) {
        return derived().template make_coro_command<long long>(
            [self = detail::awaited_on(this), key = key](auto &&callback) { self->llen(std::move(callback), key); });
    }

    /**
     * @brief Get the length of the list asynchronously.
     * @param func Callback function to handle the result.
     * @param key Key where the list is stored.
     * @return Reference to the derived class.
     * @see https://redis.io/commands/llen
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<long long> &&>, Derived &>
    llen(Func &&func, const std::string &key) {
        return derived().template command<long long>(std::forward<Func>(func), detail::verb<"LLEN">, key);
    }

    // =============== Push Operations ===============

    /**
     * @brief Push multiple elements to the beginning of the list (coroutine awaitable).
     * @param key Key where the list is stored.
     * @param values Values to be pushed.
     * @return redis_awaiter yielding Reply<long long>
     * @see https://redis.io/commands/lpush
     */
    template <typename... Args>
    auto
    lpush(const std::string &key, Args &&...args) {
        return derived().template make_coro_command<long long>(
            [self = detail::awaited_on(this), key = key, ... args = detail::kept_argument(std::forward<Args>(args))](auto &&callback) mutable {
                self->lpush(std::move(callback), key, std::forward<decltype(args)>(args)...);
            });
    }

    /**
     * @brief Push multiple elements to the beginning of the list asynchronously.
     * @param func Callback function to handle the result.
     * @param key Key where the list is stored.
     * @param values Values to be pushed.
     * @return Reference to the derived class.
     * @see https://redis.io/commands/lpush
     */
    template <typename Func, typename... Args>
    std::enable_if_t<std::is_invocable_v<Func, Reply<long long> &&>, Derived &>
    lpush(Func &&func, const std::string &key, Args &&...args) {
        if (key.empty() || sizeof...(args) == 0) {
            fail_client<long long>(std::forward<Func>(func), "LPUSH requires at least one value");
            return derived();
        }
        return derived().template command<long long>(std::forward<Func>(func), detail::verb<"LPUSH">, key, std::forward<Args>(args)...);
    }

    /**
     * @brief Push an element to the beginning of the list, only if the list already exists (coroutine awaitable).
     * @param key Key where the list is stored.
     * @param val Element to be pushed.
     * @return redis_awaiter yielding Reply<long long>
     * @see https://redis.io/commands/lpushx
     */
    template <typename... Args>
    auto
    lpushx(const std::string &key, Args &&...args) {
        return derived().template make_coro_command<long long>(
            [self = detail::awaited_on(this), key = key, ... args = detail::kept_argument(std::forward<Args>(args))](auto &&callback) mutable {
                self->lpushx(std::move(callback), key, std::forward<decltype(args)>(args)...);
            });
    }

    /**
     * @brief Push an element to the beginning of the list asynchronously, only if the list exists.
     * @param func Callback function to handle the result.
     * @param key Key where the list is stored.
     * @param val Element to be pushed.
     * @return Reference to the derived class.
     * @see https://redis.io/commands/lpushx
     */
    template <typename Func, typename... Args>
    std::enable_if_t<std::is_invocable_v<Func, Reply<long long> &&>, Derived &>
    lpushx(Func &&func, const std::string &key, Args &&...args) {
        if (key.empty() || sizeof...(args) == 0) {
            fail_client<long long>(std::forward<Func>(func), "LPUSHX requires at least one value");
            return derived();
        }
        return derived().template command<long long>(std::forward<Func>(func), detail::verb<"LPUSHX">, key, std::forward<Args>(args)...);
    }

    /**
     * @brief Push multiple elements to the end of the list (coroutine awaitable).
     * @param key Key where the list is stored.
     * @param values Values to be pushed.
     * @return redis_awaiter yielding Reply<long long>
     * @see https://redis.io/commands/rpush
     */
    template <typename... Args>
    auto
    rpush(const std::string &key, Args &&...args) {
        return derived().template make_coro_command<long long>(
            [self = detail::awaited_on(this), key = key, ... args = detail::kept_argument(std::forward<Args>(args))](auto &&callback) mutable {
                self->rpush(std::move(callback), key, std::forward<decltype(args)>(args)...);
            });
    }

    /**
     * @brief Push multiple elements to the end of the list asynchronously.
     * @param func Callback function to handle the result.
     * @param key Key where the list is stored.
     * @param values Values to be pushed.
     * @return Reference to the derived class.
     * @see https://redis.io/commands/rpush
     */
    template <typename Func, typename... Args>
    std::enable_if_t<std::is_invocable_v<Func, Reply<long long> &&>, Derived &>
    rpush(Func &&func, const std::string &key, Args &&...args) {
        if (key.empty() || sizeof...(args) == 0) {
            fail_client<long long>(std::forward<Func>(func), "RPUSH requires at least one value");
            return derived();
        }
        return derived().template command<long long>(std::forward<Func>(func), detail::verb<"RPUSH">, key, std::forward<Args>(args)...);
    }

    /**
     * @brief Push element(s) to the end of the list, only if the list already exists (coroutine awaitable).
     * @param key Key where the list is stored.
     * @param args Elements to be pushed.
     * @return redis_awaiter yielding Reply<long long>
     * @see https://redis.io/commands/rpushx
     */
    template <typename... Args>
    auto
    rpushx(const std::string &key, Args &&...args) {
        return derived().template make_coro_command<long long>(
            [self = detail::awaited_on(this), key = key, ... args = detail::kept_argument(std::forward<Args>(args))](auto &&callback) mutable {
                self->rpushx(std::move(callback), key, std::forward<decltype(args)>(args)...);
            });
    }

    /**
     * @brief Push an element to the end of the list asynchronously, only if the list exists.
     * @param func Callback function to handle the result.
     * @param key Key where the list is stored.
     * @param val Element to be pushed.
     * @return Reference to the derived class.
     * @see https://redis.io/commands/rpushx
     */
    template <typename Func, typename... Args>
    std::enable_if_t<std::is_invocable_v<Func, Reply<long long> &&>, Derived &>
    rpushx(Func &&func, const std::string &key, Args &&...args) {
        if (key.empty() || sizeof...(args) == 0) {
            fail_client<long long>(std::forward<Func>(func), "RPUSHX requires at least one value");
            return derived();
        }
        return derived().template command<long long>(std::forward<Func>(func), detail::verb<"RPUSHX">, key, std::forward<Args>(args)...);
    }

    // =============== Pop Operations ===============

    /**
     * @brief Pop the first element(s) of the list (coroutine awaitable).
     * @param key Key where the list is stored.
     * @param count Number of elements to pop (required). The single-element
     *              overload (no count argument) returns std::optional<std::string>;
     *              this count overload returns std::vector<std::string>.
     * @return redis_awaiter yielding Reply<std::vector<std::string>>; empty for a missing key (nil, kept in raw())
     * @see https://redis.io/commands/lpop
     */
    auto
    lpop(const std::string &key, long long count) {
        return derived().template make_coro_command<std::vector<std::string>>(
            [self = detail::awaited_on(this), key = key, count](auto &&callback) { self->lpop(std::move(callback), key, count); });
    }

    /**
     * @brief Pop the first element(s) of the list asynchronously.
     * @param func Callback function to handle the result.
     * @param key Key where the list is stored.
     * @param count Number of elements to pop (required). A missing key answers nil,
     *              delivered as an empty vector (raw() keeps the nil).
     * @return Reference to the derived class.
     * @see https://redis.io/commands/lpop
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<std::vector<std::string>> &&>, Derived &>
    lpop(Func &&func, const std::string &key, long long count) {
        const detail::client_life<Func> life{derived()};
        auto                            answer = nil_as_default<std::vector<std::string>>(std::forward<Func>(func));
        if (!life) [[unlikely]]
            return derived();
        return derived().template command<std::optional<std::vector<std::string>>>(std::move(answer), detail::verb<"LPOP">, key, count);
    }

    /**
     * @brief Pop a single element from the left of the list (coroutine awaitable).
     * @param key Key where the list is stored.
     * @return redis_awaiter yielding Reply<std::optional<std::string>>
     * @see https://redis.io/commands/lpop
     */
    auto
    lpop(const std::string &key) {
        return derived().template make_coro_command<std::optional<std::string>>(
            [self = detail::awaited_on(this), key = key](auto &&callback) { self->lpop(std::move(callback), key); });
    }

    /**
     * @brief Pop a single element from the left of the list asynchronously.
     * @param func Callback function to handle the result.
     * @param key Key where the list is stored.
     * @return Reference to the derived class.
     * @see https://redis.io/commands/lpop
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<std::optional<std::string>> &&>, Derived &>
    lpop(Func &&func, const std::string &key) {
        return derived().template command<std::optional<std::string>>(std::forward<Func>(func), detail::verb<"LPOP">, key);
    }

    /**
     * @brief Pop the last element(s) of the list (coroutine awaitable).
     * @param key Key where the list is stored.
     * @param count Number of elements to pop (required). The single-element
     *              overload (no count argument) returns std::optional<std::string>;
     *              this count overload returns std::vector<std::string>.
     * @return redis_awaiter yielding Reply<std::vector<std::string>>; empty for a missing key (nil, kept in raw())
     * @see https://redis.io/commands/rpop
     */
    auto
    rpop(const std::string &key, long long count) {
        return derived().template make_coro_command<std::vector<std::string>>(
            [self = detail::awaited_on(this), key = key, count](auto &&callback) { self->rpop(std::move(callback), key, count); });
    }

    /**
     * @brief Pop the last element(s) of the list asynchronously.
     * @param func Callback function to handle the result.
     * @param key Key where the list is stored.
     * @param count Number of elements to pop (required). A missing key answers nil,
     *              delivered as an empty vector (raw() keeps the nil).
     * @return Reference to the derived class.
     * @see https://redis.io/commands/rpop
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<std::vector<std::string>> &&>, Derived &>
    rpop(Func &&func, const std::string &key, long long count) {
        const detail::client_life<Func> life{derived()};
        auto                            answer = nil_as_default<std::vector<std::string>>(std::forward<Func>(func));
        if (!life) [[unlikely]]
            return derived();
        return derived().template command<std::optional<std::vector<std::string>>>(std::move(answer), detail::verb<"RPOP">, key, count);
    }

    /**
     * @brief Pop a single element from the right of the list (coroutine awaitable).
     * @param key Key where the list is stored.
     * @return redis_awaiter yielding Reply<std::optional<std::string>>
     * @see https://redis.io/commands/rpop
     */
    auto
    rpop(const std::string &key) {
        return derived().template make_coro_command<std::optional<std::string>>(
            [self = detail::awaited_on(this), key = key](auto &&callback) { self->rpop(std::move(callback), key); });
    }

    /**
     * @brief Pop a single element from the right of the list asynchronously.
     * @param func Callback function to handle the result.
     * @param key Key where the list is stored.
     * @return Reference to the derived class.
     * @see https://redis.io/commands/rpop
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<std::optional<std::string>> &&>, Derived &>
    rpop(Func &&func, const std::string &key) {
        return derived().template command<std::optional<std::string>>(std::forward<Func>(func), detail::verb<"RPOP">, key);
    }

    // =============== Blocking Operations ===============

    /**
     * @brief Pop the first element of the list in a blocking way (coroutine awaitable).
     * @param keys List of keys to check.
     * @param timeout Timeout in seconds. 0 means block forever.
     * @return redis_awaiter yielding Reply<std::optional<std::pair<std::string, std::string>>>
     * @see https://redis.io/commands/blpop
     */
    auto
    blpop(const std::vector<std::string> &keys, long long timeout = 0) {
        return derived().template make_coro_command<std::optional<std::pair<std::string, std::string>>>(
            [self = detail::awaited_on(this), keys = keys, timeout](auto &&callback) { self->blpop(std::move(callback), keys, timeout); });
    }

    /**
     * @brief Pop the first element of the list in a blocking way asynchronously.
     * @param func Callback function to handle the result.
     * @param keys List of keys to check.
     * @param timeout Timeout in seconds. 0 means block forever.
     * @return Reference to the derived class.
     * @see https://redis.io/commands/blpop
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<std::optional<std::pair<std::string, std::string>>> &&>, Derived &>
    blpop(Func &&func, const std::vector<std::string> &keys, long long timeout) {
        return derived().template command<std::optional<std::pair<std::string, std::string>>>(std::forward<Func>(func), detail::verb<"BLPOP">,
                                                                                              keys, timeout);
    }

    /**
     * @brief Pop the first element of the list in a blocking way (chrono version, coroutine awaitable).
     * @param keys List of keys to check.
     * @param timeout Timeout duration.
     * @return redis_awaiter yielding Reply<std::optional<std::pair<std::string, std::string>>>
     * @see https://redis.io/commands/blpop
     */
    auto
    blpop(const std::vector<std::string> &keys, const std::chrono::seconds &timeout) {
        return blpop(keys, timeout.count());
    }
    /**
     * @brief Pop the first element of the list in a blocking way asynchronously.
     * @param func Callback function to handle the result.
     * @param keys List of keys to check.
     * @param timeout Timeout duration.
     * @return Reference to the derived class.
     * @see https://redis.io/commands/blpop
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<std::optional<std::pair<std::string, std::string>>> &&>, Derived &>
    blpop(Func &&func, const std::vector<std::string> &keys, const std::chrono::seconds &timeout) {
        return blpop(std::forward<Func>(func), keys, timeout.count());
    }

    /**
     * @brief Pop the last element of the list in a blocking way (coroutine awaitable).
     * @param keys List of keys to check.
     * @param timeout Timeout in seconds. 0 means block forever.
     * @return redis_awaiter yielding Reply<std::optional<std::pair<std::string, std::string>>>
     * @see https://redis.io/commands/brpop
     */
    auto
    brpop(const std::vector<std::string> &keys, long long timeout = 0) {
        return derived().template make_coro_command<std::optional<std::pair<std::string, std::string>>>(
            [self = detail::awaited_on(this), keys = keys, timeout](auto &&callback) { self->brpop(std::move(callback), keys, timeout); });
    }

    /**
     * @brief Pop the last element of the list in a blocking way asynchronously.
     * @param func Callback function to handle the result.
     * @param keys List of keys to check.
     * @param timeout Timeout in seconds. 0 means block forever.
     * @return Reference to the derived class.
     * @see https://redis.io/commands/brpop
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<std::optional<std::pair<std::string, std::string>>> &&>, Derived &>
    brpop(Func &&func, const std::vector<std::string> &keys, long long timeout) {
        return derived().template command<std::optional<std::pair<std::string, std::string>>>(std::forward<Func>(func), detail::verb<"BRPOP">,
                                                                                              keys, timeout);
    }

    /**
     * @brief Pop the last element of the list in a blocking way (chrono version, coroutine awaitable).
     * @param keys List of keys to check.
     * @param timeout Timeout duration.
     * @return redis_awaiter yielding Reply<std::optional<std::pair<std::string, std::string>>>
     * @see https://redis.io/commands/brpop
     */
    auto
    brpop(const std::vector<std::string> &keys, const std::chrono::seconds &timeout) {
        return brpop(keys, timeout.count());
    }

    /**
     * @brief Pop the last element of the list in a blocking way asynchronously.
     * @param func Callback function to handle the result.
     * @param keys List of keys to check.
     * @param timeout Timeout duration.
     * @return Reference to the derived class.
     * @see https://redis.io/commands/brpop
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<std::optional<std::pair<std::string, std::string>>> &&>, Derived &>
    brpop(Func &&func, const std::vector<std::string> &keys, const std::chrono::seconds &timeout) {
        return brpop(std::forward<Func>(func), keys, timeout.count());
    }

    // =============== List Manipulation Operations ===============

    /**
     * @brief Get the element at the given index of the list (coroutine awaitable).
     * @param key Key where the list is stored.
     * @param index Zero-base index, and -1 means the last element.
     * @return redis_awaiter yielding Reply<std::optional<std::string>>
     * @see https://redis.io/commands/lindex
     */
    auto
    lindex(const std::string &key, long long index) {
        return derived().template make_coro_command<std::optional<std::string>>(
            [self = detail::awaited_on(this), key = key, index](auto &&callback) { self->lindex(std::move(callback), key, index); });
    }

    /**
     * @brief Get the element at the given index of the list asynchronously.
     * @param func Callback function to handle the result.
     * @param key Key where the list is stored.
     * @param index Zero-base index, and -1 means the last element.
     * @return Reference to the derived class.
     * @see https://redis.io/commands/lindex
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<std::optional<std::string>> &&>, Derived &>
    lindex(Func &&func, const std::string &key, long long index) {
        return derived().template command<std::optional<std::string>>(std::forward<Func>(func), detail::verb<"LINDEX">, key, index);
    }

    /**
     * @brief Insert an element to a list before or after the pivot element (coroutine awaitable).
     * @param key Key where the list is stored.
     * @param position Before or after the pivot element.
     * @param pivot The pivot value.
     * @param val Element to be inserted.
     * @return redis_awaiter yielding Reply<long long>
     * @see https://redis.io/commands/linsert
     */
    auto
    linsert(const std::string &key, InsertPosition position, const std::string &pivot, const std::string &val) {
        return derived().template make_coro_command<long long>(
            [self = detail::awaited_on(this), key = key, position, pivot = pivot, val = val](auto &&callback) {
                self->linsert(std::move(callback), key, position, pivot, val);
            });
    }

    /**
     * @brief Insert an element to a list asynchronously.
     * @param func Callback function to handle the result.
     * @param key Key where the list is stored.
     * @param position Before or after the pivot element.
     * @param pivot The pivot value.
     * @param val Element to be inserted.
     * @return Reference to the derived class.
     * @see https://redis.io/commands/linsert
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<long long> &&>, Derived &>
    linsert(Func &&func, const std::string &key, InsertPosition position, const std::string &pivot, const std::string &val) {
        return derived().template command<long long>(std::forward<Func>(func), detail::verb<"LINSERT">, key, to_string(position), pivot, val);
    }

    /**
     * @brief Get elements in the given range of the given list (coroutine awaitable).
     * @param key Key where the list is stored.
     * @param start Start index of the range.
     * @param stop End index of the range.
     * @return redis_awaiter yielding Reply<std::vector<std::string>>
     * @see https://redis.io/commands/lrange
     */
    auto
    lrange(const std::string &key, long long start, long long stop) {
        return derived().template make_coro_command<std::vector<std::string>>(
            [self = detail::awaited_on(this), key = key, start, stop](auto &&callback) {
                self->lrange(std::move(callback), key, start, stop);
            });
    }

    /**
     * @brief Get elements in the given range of the given list asynchronously.
     * @param func Callback function to handle the result.
     * @param key Key where the list is stored.
     * @param start Start index of the range.
     * @param stop End index of the range.
     * @return Reference to the derived class.
     * @see https://redis.io/commands/lrange
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<std::vector<std::string>> &&>, Derived &>
    lrange(Func &&func, const std::string &key, long long start, long long stop) {
        return derived().template command<std::vector<std::string>>(std::forward<Func>(func), detail::verb<"LRANGE">, key, start, stop);
    }

    /**
     * @brief Remove the first `count` occurrences of elements equal to `val`.
     * @param key Key where the list is stored.
     * @param count Number of occurrences to be removed.
     * @param val Value.
     * @return Number of elements removed.
     * @note `count` can be positive, negative and 0. Check the reference for detail.
     * @see https://redis.io/commands/lrem
     */
    auto
    lrem(const std::string &key, long long count, const std::string &val) {
        return derived().template make_coro_command<long long>([self = detail::awaited_on(this), key = key, count, val = val](auto &&callback) {
            self->lrem(std::move(callback), key, count, val);
        });
    }

    /**
     * @brief Remove the first `count` occurrences of elements equal to `val`
     * asynchronously.
     * @param func Callback function to handle the result.
     * @param key Key where the list is stored.
     * @param count Number of occurrences to be removed.
     * @param val Value.
     * @return Reference to the derived class.
     * @see https://redis.io/commands/lrem
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<long long> &&>, Derived &>
    lrem(Func &&func, const std::string &key, long long count, const std::string &val) {
        return derived().template command<long long>(std::forward<Func>(func), detail::verb<"LREM">, key, count, val);
    }

    /**
     * @brief Set the element at the given index to the specified value.
     * @param key Key where the list is stored.
     * @param index Index of the element to be set.
     * @param val Value.
     * @return status object indicating success or failure.
     * @see https://redis.io/commands/lset
     */
    auto
    lset(const std::string &key, long long index, const std::string &val) {
        return derived().template make_coro_command<status>([self = detail::awaited_on(this), key = key, index, val = val](auto &&callback) {
            self->lset(std::move(callback), key, index, val);
        });
    }

    /**
     * @brief Set the element at the given index to the specified value asynchronously.
     * @param func Callback function to handle the result.
     * @param key Key where the list is stored.
     * @param index Index of the element to be set.
     * @param val Value.
     * @return Reference to the derived class.
     * @see https://redis.io/commands/lset
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<status> &&>, Derived &>
    lset(Func &&func, const std::string &key, long long index, const std::string &val) {
        return derived().template command<status>(std::forward<Func>(func), detail::verb<"LSET">, key, index, val);
    }

    /**
     * @brief Trim a list to keep only element in the given range.
     * @param key Key where the key is stored.
     * @param start Start of the index.
     * @param stop End of the index.
     * @return status object indicating success or failure.
     * @see https://redis.io/commands/ltrim
     */
    auto
    ltrim(const std::string &key, long long start, long long stop) {
        return derived().template make_coro_command<status>(
            [self = detail::awaited_on(this), key = key, start, stop](auto &&callback) { self->ltrim(std::move(callback), key, start, stop); });
    }

    /**
     * @brief Trim a list to keep only element in the given range asynchronously.
     * @param func Callback function to handle the result.
     * @param key Key where the key is stored.
     * @param start Start of the index.
     * @param stop End of the index.
     * @return Reference to the derived class.
     * @see https://redis.io/commands/ltrim
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<status> &&>, Derived &>
    ltrim(Func &&func, const std::string &key, long long start, long long stop) {
        return derived().template command<status>(std::forward<Func>(func), detail::verb<"LTRIM">, key, start, stop);
    }

    // =============== Advanced List Operations ===============

    /**
     * @brief Pop last element of one list and push it to the left of another list.
     * @param source Key of the source list.
     * @param destination Key of the destination list.
     * @return The popped element.
     * @note If the source list does not exist, returns `std::nullopt`.
     * @see https://redis.io/commands/brpoplpush
     */
    auto
    rpoplpush(const std::string &source, const std::string &destination) {
        return derived().template make_coro_command<std::optional<std::string>>(
            [self = detail::awaited_on(this), source = source, destination = destination](auto &&callback) {
                self->rpoplpush(std::move(callback), source, destination);
            });
    }

    /**
     * @brief Pop last element of one list and push it to the left of another list
     * asynchronously.
     * @param func Callback function to handle the result.
     * @param source Key of the source list.
     * @param destination Key of the destination list.
     * @return Reference to the derived class.
     * @see https://redis.io/commands/brpoplpush
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<std::optional<std::string>> &&>, Derived &>
    rpoplpush(Func &&func, const std::string &source, const std::string &destination) {
        return derived().template command<std::optional<std::string>>(std::forward<Func>(func), detail::verb<"RPOPLPUSH">, source, destination);
    }

    /**
     * @brief Move an element from one list to another.
     * @param source Key of the source list.
     * @param destination Key of the destination list.
     * @param wherefrom Where to pop from (LEFT or RIGHT).
     * @param whereto Where to push to (LEFT or RIGHT).
     * @return The element being moved.
     * @note If source list is empty, returns `std::nullopt`.
     * @see https://redis.io/commands/lmove
     */
    auto
    lmove(const std::string &source, const std::string &destination, ListPosition wherefrom, ListPosition whereto) {
        return derived().template make_coro_command<std::optional<std::string>>(
            [self = detail::awaited_on(this), source = source, destination = destination, wherefrom, whereto](auto &&callback) {
                self->lmove(std::move(callback), source, destination, wherefrom, whereto);
            });
    }

    /**
     * @brief Move an element from one list to another asynchronously.
     * @param func Callback function to handle the result.
     * @param source Key of the source list.
     * @param destination Key of the destination list.
     * @param wherefrom Where to pop from (LEFT or RIGHT).
     * @param whereto Where to push to (LEFT or RIGHT).
     * @return Reference to the derived class.
     * @see https://redis.io/commands/lmove
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<std::optional<std::string>> &&>, Derived &>
    lmove(Func &&func, const std::string &source, const std::string &destination, ListPosition wherefrom, ListPosition whereto) {
        return derived().template command<std::optional<std::string>>(std::forward<Func>(func), detail::verb<"LMOVE">, source, destination,
                                                                      to_string(wherefrom), to_string(whereto));
    }

    /**
     * @brief Pop elements from the first non-empty list key from the list of provided
     * key names.
     * @param keys List of keys to check.
     * @param position Where to pop from (LEFT or RIGHT).
     * @param count Number of elements to pop (optional, default 1).
     * @return A pair containing the key name and the popped elements.
     * @note If all lists are empty, returns `std::nullopt`.
     * @see https://redis.io/commands/lmpop
     */
    auto
    lmpop(const std::vector<std::string> &keys, ListPosition position, long long count = 1) {
        return derived().template make_coro_command<std::optional<std::pair<std::string, std::vector<std::string>>>>(
            [self = detail::awaited_on(this), keys = keys, position, count](auto &&callback) {
                self->lmpop(std::move(callback), keys, position, count);
            });
    }

    /**
     * @brief Pop elements from the first non-empty list asynchronously.
     * @param func Callback function to handle the result.
     * @param keys List of keys to check.
     * @param position Where to pop from (LEFT or RIGHT).
     * @param count Number of elements to pop (optional, default 1).
     * @return Reference to the derived class.
     * @note If @p keys is empty no command is issued, but the callback (and the awaiter) is still resolved with a failed Reply -- never left
     * unfired.
     * @see https://redis.io/commands/lmpop
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<std::optional<std::pair<std::string, std::vector<std::string>>>> &&>, Derived &>
    lmpop(Func &&func, const std::vector<std::string> &keys, ListPosition position, long long count = 1) {
        if (keys.empty()) {
            fail_client<std::optional<std::pair<std::string, std::vector<std::string>>>>(std::forward<Func>(func),
                                                                                         "LMPOP requires at least one key");
            return derived();
        }
        std::vector<std::string> opt;
        if (count > 1) {
            opt.push_back("COUNT");
            opt.push_back(std::to_string(count));
        }
        return derived().template command<std::optional<std::pair<std::string, std::vector<std::string>>>>(
            std::forward<Func>(func), detail::verb<"LMPOP">, keys.size(), keys, to_string(position), opt);
    }

    /**
     * @brief Blocking variant of LMPOP (coroutine awaitable).
     * @param keys List of keys to check.
     * @param position Where to pop from (LEFT or RIGHT).
     * @param timeout Timeout in seconds. 0 means block forever.
     * @param count Number of elements to pop (optional, default 1).
     * @return redis_awaiter yielding
     *         Reply<std::optional<std::pair<std::string, std::vector<std::string>>>>
     * @see https://redis.io/commands/blmpop
     */
    auto
    blmpop(const std::vector<std::string> &keys, ListPosition position, long long timeout, long long count = 1) {
        return derived().template make_coro_command<std::optional<std::pair<std::string, std::vector<std::string>>>>(
            [self = detail::awaited_on(this), keys = keys, position, timeout, count](auto &&callback) {
                self->blmpop(std::move(callback), keys, position, timeout, count);
            });
    }

    /**
     * @brief Blocking variant of LMPOP asynchronously.
     * @param func Callback function to handle the result.
     * @param keys List of keys to check.
     * @param position Where to pop from (LEFT or RIGHT).
     * @param timeout Timeout in seconds. 0 means block forever.
     * @param count Number of elements to pop (optional, default 1).
     * @return Reference to the derived class.
     * @note If @p keys is empty no command is issued, but the callback (and the awaiter) is still resolved with a failed Reply -- never left
     * unfired.
     * @see https://redis.io/commands/blmpop
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<std::optional<std::pair<std::string, std::vector<std::string>>>> &&>, Derived &>
    blmpop(Func &&func, const std::vector<std::string> &keys, ListPosition position, long long timeout, long long count = 1) {
        if (keys.empty()) {
            fail_client<std::optional<std::pair<std::string, std::vector<std::string>>>>(std::forward<Func>(func),
                                                                                         "BLMPOP requires at least one key");
            return derived();
        }
        std::vector<std::string> opt;
        if (count > 1) {
            opt.push_back("COUNT");
            opt.push_back(std::to_string(count));
        }
        return derived().template command<std::optional<std::pair<std::string, std::vector<std::string>>>>(
            std::forward<Func>(func), detail::verb<"BLMPOP">, timeout, keys.size(), keys, to_string(position), opt);
    }

    /**
     * @brief Blocking variant of LMOVE (coroutine awaitable).
     * @param source Source list key.
     * @param destination Destination list key.
     * @param wherefrom Where to pop from (LEFT or RIGHT).
     * @param whereto Where to push to (LEFT or RIGHT).
     * @param timeout Timeout in seconds. 0 means block forever.
     * @see https://redis.io/commands/blmove
     */
    auto
    blmove(const std::string &source, const std::string &destination, ListPosition wherefrom, ListPosition whereto, long long timeout) {
        return derived().template make_coro_command<std::optional<std::string>>(
            [self = detail::awaited_on(this), source = source, destination = destination, wherefrom, whereto, timeout](auto &&callback) {
                self->blmove(std::move(callback), source, destination, wherefrom, whereto, timeout);
            });
    }

    /**
     * @brief Blocking variant of LMOVE asynchronously.
     * @param func Callback function to handle the result.
     * @param source Source list key.
     * @param destination Destination list key.
     * @param wherefrom Where to pop from (LEFT or RIGHT).
     * @param whereto Where to push to (LEFT or RIGHT).
     * @param timeout Timeout in seconds. 0 means block forever.
     * @return Reference to the derived class.
     * @see https://redis.io/commands/blmove
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<std::optional<std::string>> &&>, Derived &>
    blmove(Func &&func, const std::string &source, const std::string &destination, ListPosition wherefrom, ListPosition whereto,
           long long timeout) {
        return derived().template command<std::optional<std::string>>(std::forward<Func>(func), detail::verb<"BLMOVE">, source, destination,
                                                                      to_string(wherefrom), to_string(whereto), timeout);
    }

    /**
     * @brief Pop the last element of a list and push it to another list, blocking
     *        until an element is available or the timeout elapses (coroutine awaitable).
     * @param source Key of the source list.
     * @param destination Key of the destination list.
     * @param timeout Timeout in seconds. 0 means block forever.
     * @return redis_awaiter yielding Reply<std::optional<std::string>>
     * @deprecated Use blmove instead.
     * @see https://redis.io/commands/brpoplpush
     */
    auto
    brpoplpush(const std::string &source, const std::string &destination, long long timeout) {
        return derived().template make_coro_command<std::optional<std::string>>(
            [self = detail::awaited_on(this), source = source, destination = destination, timeout](auto &&callback) {
                self->brpoplpush(std::move(callback), source, destination, timeout);
            });
    }

    /**
     * @brief Blocking BRPOPLPUSH asynchronously.
     * @param func Callback function to handle the result.
     * @param source Key of the source list.
     * @param destination Key of the destination list.
     * @param timeout Timeout in seconds. 0 means block forever.
     * @return Reference to the derived class.
     * @deprecated Use blmove instead.
     * @see https://redis.io/commands/brpoplpush
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<std::optional<std::string>> &&>, Derived &>
    brpoplpush(Func &&func, const std::string &source, const std::string &destination, long long timeout) {
        return derived().template command<std::optional<std::string>>(std::forward<Func>(func), detail::verb<"BRPOPLPUSH">, source, destination,
                                                                      timeout);
    }

    /**
     * @brief Get the position of an element in a list.
     * @param key Key where the list is stored.
     * @param element Element to search for.
     * @param rank Rank of the element (optional).
     * @param count Number of matches to return (optional).
     * @param maxlen Maximum number of elements to scan (optional).
     * @return Vector of positions where the element was found.
     * @note If element is not found, returns empty vector.
     * @see https://redis.io/commands/lpos
     */
    auto
    lpos(const std::string &key, const std::string &element, std::optional<long long> rank = std::nullopt,
         std::optional<long long> count = std::nullopt, std::optional<long long> maxlen = std::nullopt) {
        return derived().template make_coro_command<std::vector<long long>>(
            [self = detail::awaited_on(this), key = key, element = element, rank, count, maxlen](auto &&callback) mutable {
                self->lpos(std::move(callback), key, element, std::move(rank), std::move(count), std::move(maxlen));
            });
    }

    /**
     * @brief Get the position of an element in a list asynchronously.
     * @param func Callback function to handle the result.
     * @param key Key where the list is stored.
     * @param element Element to search for.
     * @param rank Rank of the element (optional).
     * @param count Number of matches to return (optional).
     * @param maxlen Maximum number of elements to scan (optional).
     * @return Reference to the derived class.
     * @see https://redis.io/commands/lpos
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<std::vector<long long>> &&>, Derived &>
    lpos(Func &&func, const std::string &key, const std::string &element, std::optional<long long> rank = std::nullopt,
         std::optional<long long> count = std::nullopt, std::optional<long long> maxlen = std::nullopt) {
        // Never a silent no-op: a bare `return` leaves the callback unfired, and on the coroutine
        // form the awaiter parks forever waiting for a reply that was never sent (a hang).
        // Resolve it the way every other argument guard in this module does.
        if (key.empty() || element.empty()) {
            fail_client<std::vector<long long>>(std::forward<Func>(func), "LPOS requires a non-empty key and element");
            return derived();
        }
        std::vector<std::string> args;
        args.reserve(6); // Reserve space for all possible arguments

        if (rank) {
            args.push_back("RANK");
            args.push_back(std::to_string(*rank));
        }
        args.push_back("COUNT");
        args.push_back(count ? std::to_string(*count) : "0");
        if (maxlen) {
            args.push_back("MAXLEN");
            args.push_back(std::to_string(*maxlen));
        }

        return derived().template command<std::vector<long long>>(std::forward<Func>(func), detail::verb<"LPOS">, key, element, args);
    }
};

} // namespace qb::redis

#endif // QBM_REDIS_LIST_COMMANDS_H