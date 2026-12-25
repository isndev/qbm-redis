/**
 * @file qbm/redis/commands/transaction_commands.h
 * @brief Redis transaction command mixin (MULTI/EXEC/DISCARD/WATCH/UNWATCH).
 *
 * Provides the CRTP command mixin used by the Redis client to issue
 * transaction-control commands. Each command exposes both a coroutine-awaitable
 * form and a callback-based asynchronous form, and the mixin keeps a client-side
 * hint of whether a MULTI block is currently open.
 *
 * @author qb - C++ Actor Framework
 * @copyright Copyright (c) 2011-2026 qb - isndev (cpp.actor)
 * Licensed under the Apache License, Version 2.0 (http://www.apache.org/licenses/LICENSE-2.0)
 * @ingroup Redis
 */
#ifndef QBM_REDIS_TRANSACTION_COMMANDS_H
#define QBM_REDIS_TRANSACTION_COMMANDS_H

#include "../reply.h"
#include "../stats.h"

namespace qb::redis {

/**
 * @class transaction_commands
 * @brief Provides Redis transaction command implementations.
 *
 * This class implements Redis commands for handling transactions, including
 * MULTI, EXEC, DISCARD, WATCH, and UNWATCH. Each command has both synchronous
 * and asynchronous versions.
 *
 * Redis transactions allow the execution of a group of commands in a single step,
 * with two important guarantees:
 * 1. All commands in a transaction are serialized and executed sequentially
 * 2. Either all of the commands or none are processed
 *
 * @tparam Derived The derived class type (CRTP pattern)
 */
template <typename Derived>
class transaction_commands {
private:
    constexpr Derived &
    derived() {
        return static_cast<Derived &>(*this);
    }
    /// True after successful MULTI until EXEC or DISCARD completes (client-side hint only).
    bool in_multi_ = false;
    /// True from a MULTI's submission until an EXEC's, a DISCARD's or a RESET's, or until the MULTI fails without
    /// a transaction open: what is sent in between is queued by the server. The submissions' view, where
    /// `in_multi_` is the replies'; a one-way batch is refused while it holds, and the retrying and
    /// redirect-following views pass a command through (Huly QB-902).
    bool multi_sent_ = false;
    /// Bumped by every boundary submitted (MULTI, EXEC, DISCARD) and by a reset: a MULTI's failure clears
    /// `multi_sent_` only when nothing came after it.
    std::uint64_t multi_epoch_ = 0;
    /// Bumped by every EXEC, DISCARD and reset submitted: a MULTI's `+OK` sets `in_multi_` only when none came
    /// after it (`multi(); reset();` pipelined leaves no transaction open). A later MULTI does not close one.
    std::uint64_t close_epoch_ = 0;

    /// The server's refusal of a nested MULTI, which leaves the transaction already open as it was.
    [[nodiscard]] static bool
    nested_multi_error_(std::string_view const error) noexcept {
        return error.find("MULTI calls can not be nested") != std::string_view::npos;
    }

    /// An EXEC or a DISCARD joined the client's commands: what comes next is no longer queued by the server.
    void
    transaction_closed_() noexcept {
        in_multi_   = false;
        multi_sent_ = false;
        ++multi_epoch_;
        ++close_epoch_;
    }

protected:
    /// Whether a MULTI this client submitted may still be open on the server (`multi_sent_`).
    [[nodiscard]] bool
    multi_submitted_() const noexcept {
        return multi_sent_;
    }

    /// The link the transaction lived on is lost: the server forgot it. A boundary still held for the next link
    /// (`boundary_held`) keeps `multi_sent_` as that boundary set it.
    void
    transaction_link_lost_(bool const boundary_held) noexcept {
        in_multi_ = false;
        if (!boundary_held) {
            multi_sent_ = false;
            ++multi_epoch_;
        }
    }

public:
    /**
     * @brief Marks the start of a transaction block (coroutine awaitable).
     *
     * All commands after this call will be queued for atomic execution using EXEC.
     *
     * @return Awaitable that yields Reply<status>
     * @note Time complexity: O(1)
     * @see https://redis.io/commands/multi
     */
    auto
    multi() {
        return derived().template make_coro_command<status>([this](auto &&callback) { this->multi(std::move(callback)); });
    }

    /**
     * @brief Asynchronous version of multi.
     *
     * @param func Callback function to handle the result
     * @return Reference to the derived class
     * @see https://redis.io/commands/multi
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<status> &&>, Derived &>
    multi(Func &&func) {
        const auto                      epoch  = multi_epoch_ + 1;
        const auto                      closes = close_epoch_;
        const detail::client_life<Func> life{derived()};
        auto                            answer = [this, epoch, closes, func = std::forward<Func>(func)](auto &&reply) mutable {
            // Only a SUCCESSFUL MULTI opens a transaction. A failed MULTI must NOT
            // clear the hint: the dominant failure mode is a *nested* MULTI ("ERR
            // MULTI calls can not be nested"), which Redis rejects while leaving the
            // already-open transaction intact (the queue survives and EXEC still
            // runs it). Clobbering in_multi_ to false here would desync the hint
            // from the server, falsely reporting the connection as out of MULTI.
            if (reply.ok()) {
                if (closes == close_epoch_) // an EXEC, a DISCARD or a RESET submitted since closed it
                    in_multi_ = true;
            } else if (epoch == multi_epoch_ && !nested_multi_error_(reply.error()))
                multi_sent_ = false; // refused, failed or never sent: no transaction was opened
            std::move(func)(std::forward<decltype(reply)>(reply));
        };
        if (!life) [[unlikely]]
            return derived();
        const bool sent = std::exchange(multi_sent_, true); // first: a MULTI refused at once says so within the call
        multi_epoch_    = epoch;
        try {
            derived().template command<status>(std::move(answer), detail::verb<"MULTI">);
        } catch (...) { // it did not leave, and this tells its caller
            if (life && epoch == multi_epoch_) {
                multi_sent_ = sent;
                --multi_epoch_;
            }
            throw;
        }
        return derived();
    }

    /**
     * @brief Executes all commands issued after MULTI (coroutine awaitable).
     *
     * Executes all previously queued commands in a transaction and restores
     * the connection state to normal.
     *
     * @tparam Result Result type for the transaction commands
     * @return Awaitable that yields Reply<std::vector<Result>>
     * @note Time complexity: O(N) where N is the number of commands in the transaction
     * @see https://redis.io/commands/exec
     */
    template <typename Result>
    auto
    exec() {
        return derived().template make_coro_command<std::vector<Result>>([this](auto &&callback) { this->exec<Result>(std::move(callback)); });
    }

    /**
     * @brief Asynchronous version of exec.
     *
     * @tparam Result Result type for the transaction commands
     * @param func Callback function to handle the result
     * @return Reference to the derived class
     * @see https://redis.io/commands/exec
     */
    template <typename Result, typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<std::vector<Result>> &&>, Derived &>
    exec(Func &&func) {
        const detail::client_life<Func> life{derived()};
        auto                            answer = [this, func = std::forward<Func>(func)](auto &&reply) mutable {
            in_multi_ = false;
            std::move(func)(std::forward<decltype(reply)>(reply));
        };
        if (!life) [[unlikely]]
            return derived();
        derived().template command<std::vector<Result>>(std::move(answer), detail::verb<"EXEC">);
        if (life) [[likely]]
            transaction_closed_();
        return derived();
    }

    /**
     * @brief Discards all commands issued after MULTI (coroutine awaitable).
     *
     * Flushes all previously queued commands in a transaction and restores
     * the connection state to normal.
     *
     * @return Awaitable that yields Reply<status>
     * @note Time complexity: O(1)
     * @see https://redis.io/commands/discard
     */
    auto
    discard() {
        return derived().template make_coro_command<status>([this](auto &&callback) { this->discard(std::move(callback)); });
    }

    /**
     * @brief Asynchronous version of discard.
     *
     * @param func Callback function to handle the result
     * @return Reference to the derived class
     * @see https://redis.io/commands/discard
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<status> &&>, Derived &>
    discard(Func &&func) {
        const detail::client_life<Func> life{derived()};
        auto                            answer = [this, func = std::forward<Func>(func)](auto &&reply) mutable {
            in_multi_ = false;
            std::move(func)(std::forward<decltype(reply)>(reply));
        };
        if (!life) [[unlikely]]
            return derived();
        derived().template command<status>(std::move(answer), detail::verb<"DISCARD">);
        if (life) [[likely]]
            transaction_closed_();
        return derived();
    }

    /**
     * @brief Watches the given keys for changes (coroutine awaitable).
     *
     * Marks the given keys to be watched for conditional execution of a transaction.
     *
     * @param key Key to watch
     * @return Awaitable that yields Reply<status>
     * @note Time complexity: O(1) for every key
     * @see https://redis.io/commands/watch
     */
    auto
    watch(const std::string &key) {
        return derived().template make_coro_command<status>([this, key](auto &&callback) { this->watch(std::move(callback), key); });
    }

    /**
     * @brief Asynchronous version of watch for a single key.
     *
     * @param func Callback function to handle the result
     * @param key Key to watch
     * @return Reference to the derived class
     * @note Invokes callback with Reply ok()=false and error() set if key is empty
     * @see https://redis.io/commands/watch
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<status> &&>, Derived &>
    watch(Func &&func, const std::string &key) {
        if (key.empty()) {
            Reply<status> reply;
            reply.ok()    = false;
            reply.error() = "Key cannot be empty";
            func(std::move(reply));
            return derived();
        }
        return derived().template command<status>(std::forward<Func>(func), detail::verb<"WATCH">, key);
    }

    /**
     * @brief Watches multiple keys for changes (coroutine awaitable).
     *
     * @param keys Vector of keys to watch
     * @return Awaitable that yields Reply<status>
     * @note Time complexity: O(N) where N is the number of keys to watch
     * @see https://redis.io/commands/watch
     */
    auto
    watch(const std::vector<std::string> &keys) {
        return derived().template make_coro_command<status>([this, keys](auto &&callback) { this->watch(std::move(callback), keys); });
    }

    /**
     * @brief Asynchronous version of watch for multiple keys.
     *
     * @param func Callback function to handle the result
     * @param keys Vector of keys to watch
     * @return Reference to the derived class
     * @note Invokes callback with Reply ok()=false and error() set if keys is empty
     * @see https://redis.io/commands/watch
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<status> &&>, Derived &>
    watch(Func &&func, const std::vector<std::string> &keys) {
        if (keys.empty()) {
            Reply<status> reply;
            reply.ok()    = false;
            reply.error() = "Key list cannot be empty";
            func(std::move(reply));
            return derived();
        }
        return derived().template command<status>(std::forward<Func>(func), detail::verb<"WATCH">, keys);
    }

    /**
     * @brief Unwatches all previously watched keys (coroutine awaitable).
     *
     * Flushes all the watched keys for a transaction.
     *
     * @return Awaitable that yields Reply<status>
     * @note Time complexity: O(1)
     * @see https://redis.io/commands/unwatch
     */
    auto
    unwatch() {
        return derived().template make_coro_command<status>([this](auto &&callback) { this->unwatch(std::move(callback)); });
    }

    /**
     * @brief Asynchronous version of unwatch.
     *
     * @param func Callback function to handle the result
     * @return Reference to the derived class
     * @see https://redis.io/commands/unwatch
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<status> &&>, Derived &>
    unwatch(Func &&func) {
        return derived().template command<status>(std::forward<Func>(func), detail::verb<"UNWATCH">);
    }

    /**
     * @brief Checks if currently in a transaction.
     *
     * @return true if in a transaction, false otherwise
     * @note Time complexity: O(1)
     */
    bool
    is_in_multi() const {
        return in_multi_;
    }

    /**
     * @brief Clear client-side MULTI state after disconnect or protocol reset
     *
     * The server no longer has a transaction open; this avoids stale is_in_multi().
     */
    void
    reset_transaction_state() noexcept {
        in_multi_   = false;
        multi_sent_ = false;
        ++multi_epoch_;
        ++close_epoch_;
    }
};

} // namespace qb::redis

#endif // QBM_REDIS_TRANSACTION_COMMANDS_H