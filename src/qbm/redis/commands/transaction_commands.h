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

template <typename Derived>
class connection_commands;

namespace detail {
/// What a client knows of the transaction on its link.
struct transaction_state {
    /// True from a MULTI's success until an EXEC, a DISCARD or a RESET is submitted (`is_in_multi()`, a client-side hint).
    bool in_multi = false;
    /// True from a MULTI's submission until an EXEC's, a DISCARD's or a RESET's, or until the MULTI fails without
    /// a transaction open: what is sent in between is queued by the server. The submissions' view, where
    /// `in_multi` is the replies'; a one-way batch is refused while it holds, and the retrying and
    /// redirect-following views pass a command through (Huly QB-902).
    bool multi_sent = false;
    /// Bumped by every boundary submitted (MULTI, EXEC, DISCARD, RESET): a MULTI's failure clears `multi_sent`
    /// only when nothing came after it.
    std::uint64_t multi_epoch = 0;
    /// Bumped by every EXEC, DISCARD and RESET submitted: a MULTI's `+OK` sets `in_multi` only when none came
    /// after it (`multi(); reset();` pipelined leaves no transaction open). A later MULTI does not close one.
    std::uint64_t close_epoch = 0;
    /// The epoch of the boundary whose call has not returned, 0 when there is none: a callback that runs then was
    /// told within the call, of a command that never left.
    std::uint64_t submitting = 0;
};

/// One boundary while the call that submits it runs, on the stack of that call.
struct transaction_boundary {
    transaction_state before;       ///< what was known as the call began
    std::uint64_t     epoch;        ///< the boundary's own
    bool              told = false; ///< refused within the call: its callback has run, and may have destroyed the client

    /// The command never left: the transaction is as it was, unless another boundary came since.
    void
    take_back(transaction_state &state) const noexcept {
        if (state.multi_epoch == epoch)
            state = before;
        else
            state.submitting = before.submitting;
    }
};
} // namespace detail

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
    friend class connection_commands<Derived>;

    /// A client's own. What stands for a client may end before its MULTI is answered: it shares the state with that answer.
    using kept_state =
        std::conditional_t<detail::stands_for_client_v<Derived>, std::shared_ptr<detail::transaction_state>, detail::transaction_state>;
    kept_state _transaction = [] {
        if constexpr (detail::stands_for_client_v<Derived>)
            return std::make_shared<detail::transaction_state>();
        else
            return detail::transaction_state{};
    }();

    /// The state, as an answer keeps it.
    [[nodiscard]] auto
    transaction_() noexcept {
        if constexpr (detail::stands_for_client_v<Derived>)
            return _transaction;
        else
            return &_transaction;
    }
    [[nodiscard]] detail::transaction_state const &
    transaction_() const noexcept {
        if constexpr (detail::stands_for_client_v<Derived>)
            return *_transaction;
        else
            return _transaction;
    }

    /// What the server did with a MULTI.
    enum class multi_outcome : std::uint8_t {
        opened,
        already_open, ///< a nested MULTI: refused, the transaction open before it left as it was
        not_opened,   ///< refused, failed or never sent
    };

    /// Read in the server's reply, not in the text made of it: that one may have been refused its memory (Huly QB-1284).
    [[nodiscard]] static multi_outcome
    outcome_of_(Reply<status> const &reply) noexcept {
        if (reply.ok())
            return multi_outcome::opened;
        if (!reply.raw())
            return multi_outcome::not_opened;
        auto const &value = reply::unwrap_attributes(*reply.raw());
        if (!value.is_error())
            return multi_outcome::opened;
        const std::string_view error = value.is_simple_error() ? value.as_simple_error().message : value.as_bulk_error().message;
        return error.find("MULTI calls can not be nested") != std::string_view::npos ? multi_outcome::already_open : multi_outcome::not_opened;
    }

    /// A command that opens or closes the transaction.
    enum class boundary : std::uint8_t {
        multi,   ///< opens it
        closing, ///< EXEC, DISCARD
        reset,   ///< closes it; its callback is owned and called as any command's, where the others' is a copy, called once
    };

    /**
     * @brief The callback of a boundary: what its answer says of the transaction is known first.
     * @details RESET's callback is owned by the rule of `qb/utility/owned_callable.h`, and handed on to the command's
     *          handler. Those of MULTI, EXEC and DISCARD are copied when they are given by name, whatever their class.
     */
    template <boundary Which, typename Func>
    class boundary_answer {
        static_assert(std::conditional_t<Which == boundary::reset, qb::detail::owns_callable<Func, Reply<status> &&>, std::true_type>::value);
        using kept_func = std::conditional_t<Which == boundary::reset, qb::detail::handed_callable_t<Func>, std::decay_t<Func>>;

        decltype(std::declval<transaction_commands &>().transaction_()) _state;
        detail::transaction_boundary                                   *_own; ///< there while the call runs
        std::uint64_t                                                   _epoch;
        std::uint64_t                                                   _closes;
        kept_func                                                       _func;

        void
        answered(Reply<status> const &reply) noexcept {
            // Only a SUCCESSFUL MULTI opens a transaction. A failed MULTI must NOT
            // clear the hint: the dominant failure mode is a *nested* MULTI ("ERR
            // MULTI calls can not be nested"), which Redis rejects while leaving the
            // already-open transaction intact (the queue survives and EXEC still
            // runs it). Clobbering in_multi to false here would desync the hint
            // from the server, falsely reporting the connection as out of MULTI.
            switch (outcome_of_(reply)) {
                case multi_outcome::opened:
                    if (_closes == _state->close_epoch) // an EXEC, a DISCARD or a RESET submitted since closed it
                        _state->in_multi = true;
                    break;
                case multi_outcome::already_open:
                    break;
                case multi_outcome::not_opened:
                    if (_epoch == _state->multi_epoch)
                        _state->multi_sent = false;
                    break;
            }
        }

    public:
        boundary_answer(transaction_commands &client, detail::transaction_boundary &own, Func &&func)
            : _state(client.transaction_())
            , _own(&own)
            , _epoch(own.epoch)
            , _closes(own.before.close_epoch)
            , _func(qb::detail::to_own<Func>(func)) {}

        template <typename Answer>
        void
        operator()(Answer &&reply) {
            if (_state->submitting == _epoch) [[unlikely]] { // within the call
                _own->told = true;
                _own->take_back(*_state);
            } else if constexpr (Which == boundary::multi)
                answered(reply);
            if constexpr (Which == boundary::reset)
                _func(std::forward<Answer>(reply));
            else
                std::move(_func)(std::forward<Answer>(reply));
        }
    };

    /**
     * @brief Submits a boundary by `submit(callback)`, which is the command.
     * @details The boundary is recorded first, and taken back when the command is refused within the call, by what is thrown
     *          or by its callback: it never left, and the server's transaction is as it was (Huly QB-1284). A callback told
     *          within the call may open or close another, or destroy the client: nothing of the client is read or written
     *          after it.
     */
    template <boundary Which, typename Func, typename Submit>
    void
    submit_boundary_(Func &&func, Submit const &submit) {
        const detail::client_life<Func> life{derived()};
        const auto                      state = transaction_();
        detail::transaction_boundary    own{*state, state->multi_epoch + 1};
        boundary_answer<Which, Func>    answer{*this, own, std::forward<Func>(func)};
        if (!life) [[unlikely]]
            return;
        state->submitting = state->multi_epoch = own.epoch;
        state->multi_sent                      = Which == boundary::multi;
        if constexpr (Which != boundary::multi) {
            state->in_multi = false;
            ++state->close_epoch;
        }
        try {
            submit(std::move(answer));
        } catch (...) {
            if (!own.told && life)
                own.take_back(*state);
            throw;
        }
        if (!own.told && life) [[likely]]
            state->submitting = own.before.submitting;
    }

protected:
    /// Whether a MULTI this client submitted may still be open on the server (`multi_sent`).
    [[nodiscard]] bool
    multi_submitted_() const noexcept {
        return transaction_().multi_sent;
    }

    /// Submits a RESET, by `submit(callback)`: what it closes is this client's transaction.
    template <typename Func, typename Submit>
    void
    close_transaction_(Func &&func, Submit const &submit) {
        submit_boundary_<boundary::reset>(std::forward<Func>(func), submit);
    }

    /// The link the transaction lived on is lost: the server forgot it. A boundary still held for the next link
    /// (`boundary_held`) keeps `multi_sent` as that boundary set it.
    void
    transaction_link_lost_(bool const boundary_held) noexcept {
        const auto state = transaction_();
        state->in_multi  = false;
        if (!boundary_held) {
            state->multi_sent = false;
            ++state->multi_epoch;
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
        return derived().template make_coro_command<status>(
            [self = detail::awaited_on(this)](auto &&callback) { self->multi(std::move(callback)); });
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
        submit_boundary_<boundary::multi>(std::forward<Func>(func), [this](auto &&told) {
            derived().template command<status>(std::forward<decltype(told)>(told), detail::verb<"MULTI">);
        });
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
        return derived().template make_coro_command<std::vector<Result>>(
            [self = detail::awaited_on(this)](auto &&callback) { self->template exec<Result>(std::move(callback)); });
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
        submit_boundary_<boundary::closing>(std::forward<Func>(func), [this](auto &&told) {
            derived().template command<std::vector<Result>>(std::forward<decltype(told)>(told), detail::verb<"EXEC">);
        });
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
        return derived().template make_coro_command<status>(
            [self = detail::awaited_on(this)](auto &&callback) { self->discard(std::move(callback)); });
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
        submit_boundary_<boundary::closing>(std::forward<Func>(func), [this](auto &&told) {
            derived().template command<status>(std::forward<decltype(told)>(told), detail::verb<"DISCARD">);
        });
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
        return derived().template make_coro_command<status>(
            [self = detail::awaited_on(this), key = key](auto &&callback) { self->watch(std::move(callback), key); });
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
        return derived().template make_coro_command<status>(
            [self = detail::awaited_on(this), keys = keys](auto &&callback) { self->watch(std::move(callback), keys); });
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
        return derived().template make_coro_command<status>(
            [self = detail::awaited_on(this)](auto &&callback) { self->unwatch(std::move(callback)); });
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
        return transaction_().in_multi;
    }

    /**
     * @brief Clear client-side MULTI state after disconnect or protocol reset
     *
     * The server no longer has a transaction open; this avoids stale is_in_multi().
     */
    void
    reset_transaction_state() noexcept {
        const auto state  = transaction_();
        state->in_multi   = false;
        state->multi_sent = false;
        ++state->multi_epoch;
        ++state->close_epoch;
    }
};

} // namespace qb::redis

#endif // QBM_REDIS_TRANSACTION_COMMANDS_H