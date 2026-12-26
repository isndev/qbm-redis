/**
 * @file qbm/redis/commands/scripting_commands.h
 * @brief Redis Lua scripting command mixin for the qb Redis module.
 *
 * Provides the @ref qb::redis::scripting_commands CRTP mixin exposing the Redis
 * EVAL family (EVAL, EVALSHA, EVAL_RO, EVALSHA_RO) for running Lua scripts on the
 * server, together with the SCRIPT management subcommands (EXISTS, FLUSH, KILL,
 * LOAD, DEBUG). Each command is offered in both a coroutine-awaitable form and an
 * asynchronous callback-based form.
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * @author qb - C++ Actor Framework
 * @copyright Copyright (c) 2011-2026 qb - isndev (cpp.actor)
 * Licensed under the Apache License, Version 2.0 (http://www.apache.org/licenses/LICENSE-2.0)
 * @ingroup Redis
 */
#ifndef QBM_REDIS_SCRIPTING_COMMANDS_H
#define QBM_REDIS_SCRIPTING_COMMANDS_H
#include "../reply.h"
#include "../stats.h"

namespace qb::redis {

/**
 * @class scripting_commands
 * @brief Provides Redis Lua scripting command implementations.
 *
 * This class implements Redis Lua scripting commands for executing scripts
 * on the Redis server. Lua scripting allows for more complex operations
 * to be performed atomically and can reduce network roundtrips.
 *
 * @tparam Derived The derived class type (CRTP pattern)
 * @ingroup Redis
 */
template <typename Derived>
class scripting_commands {
private:
    /**
     * @brief Access the CRTP-derived instance.
     * @return Reference to the derived class.
     */
    constexpr Derived &
    derived() {
        return static_cast<Derived &>(*this);
    }

public:
    /**
     * @brief Executes a Lua script on the Redis server (coroutine awaitable)
     *
     * @tparam Ret Return type of the script execution
     * @param script Lua script to execute
     * @param keys Vector of key names that the script will access
     * @param args Vector of additional arguments to the script
     * @return redis_awaiter yielding Reply<Ret>
     * @see https://redis.io/commands/eval
     */
    template <typename Ret>
    auto
    eval(const std::string &script, const std::vector<std::string> &keys = {}, const std::vector<std::string> &args = {}) {
        return derived().template make_coro_command<Ret>(
            [self = detail::awaited_on(this), script = script, keys = keys, args = args](auto &&callback) mutable {
                self->template eval<Ret>(std::move(callback), script, keys, args);
            });
    }

    /**
     * @brief Asynchronous version of eval
     *
     * @tparam Func Callback function type
     * @tparam Ret Return type of the script execution
     * @param func Callback function
     * @param script Lua script to execute
     * @param keys Vector of key names that the script will access
     * @param args Vector of additional arguments to the script
     * @return Reference to the Redis handler for chaining
     * @see https://redis.io/commands/eval
     */
    template <typename Ret, typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<Ret> &&>, Derived &>
    eval(Func &&func, const std::string &script, const std::vector<std::string> &keys = {}, const std::vector<std::string> &args = {}) {
        return derived().template command<Ret>(std::forward<Func>(func), detail::verb<"EVAL">, script, keys.size(), keys, args);
    }

    /**
     * @brief Executes a pre-loaded Lua script on the Redis server using its SHA1 hash (coroutine awaitable)
     *
     * @tparam Ret Return type of the script execution
     * @param script SHA1 hash of the script previously loaded with SCRIPT LOAD
     * @param keys Vector of key names that the script will access
     * @param args Vector of additional arguments to the script
     * @return redis_awaiter yielding Reply<Ret>
     * @see https://redis.io/commands/evalsha
     */
    template <typename Ret>
    auto
    evalsha(const std::string &script, const std::vector<std::string> &keys = {}, const std::vector<std::string> &args = {}) {
        return derived().template make_coro_command<Ret>(
            [self = detail::awaited_on(this), script = script, keys = keys, args = args](auto &&callback) mutable {
                self->template evalsha<Ret>(std::move(callback), script, keys, args);
            });
    }

    /**
     * @brief Asynchronous version of evalsha
     *
     * @tparam Func Callback function type
     * @tparam Ret Return type of the script execution
     * @param func Callback function
     * @param script SHA1 hash of the script previously loaded with SCRIPT LOAD
     * @param keys Vector of key names that the script will access
     * @param args Vector of additional arguments to the script
     * @return Reference to the Redis handler for chaining
     * @see https://redis.io/commands/evalsha
     */
    template <typename Ret, typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<Ret> &&>, Derived &>
    evalsha(Func &&func, const std::string &script, const std::vector<std::string> &keys = {}, const std::vector<std::string> &args = {}) {
        return derived().template command<Ret>(std::forward<Func>(func), detail::verb<"EVALSHA">, script, keys.size(), keys, args);
    }

    /**
     * @brief Checks if scripts exist in the script cache by their SHA1 hashes (coroutine awaitable)
     *
     * @tparam Keys Variadic types for script SHA1 hashes
     * @param keys SHA1 hashes of scripts to check
     * @return redis_awaiter yielding Reply<std::vector<bool>>
     * @see https://redis.io/commands/script-exists
     */
    template <typename... Keys>
    auto
    script_exists(Keys &&...keys) {
        return derived().template make_coro_command<std::vector<bool>>(
            [self = detail::awaited_on(this), ... keys = detail::kept_argument(std::forward<Keys>(keys))](auto &&callback) mutable {
                self->script_exists(std::move(callback), std::forward<decltype(keys)>(keys)...);
            });
    }

    /**
     * @brief Asynchronous version of script_exists
     *
     * @tparam Func Callback function type
     * @tparam Keys Variadic types for script SHA1 hashes
     * @param func Callback function
     * @param keys SHA1 hashes of scripts to check
     * @return Reference to the Redis handler for chaining
     * @see https://redis.io/commands/script-exists
     */
    template <typename Func, typename... Keys>
    std::enable_if_t<std::is_invocable_v<Func, Reply<std::vector<bool>> &&>, Derived &>
    script_exists(Func &&func, Keys &&...keys) {
        if (sizeof...(keys) == 0) {
            fail_client<std::vector<bool>>(std::forward<Func>(func), "SCRIPT EXISTS requires at least one sha1");
            return derived();
        }
        return derived().template command<std::vector<bool>>(std::forward<Func>(func), detail::verb<"SCRIPT">, "EXISTS",
                                                             std::forward<Keys>(keys)...);
    }

    /**
     * @brief Removes all scripts from the script cache (coroutine awaitable)
     *
     * @return redis_awaiter yielding Reply<status>
     * @see https://redis.io/commands/script-flush
     */
    auto
    script_flush() {
        return derived().template make_coro_command<status>(
            [self = detail::awaited_on(this)](auto &&callback) mutable { self->script_flush(std::move(callback)); });
    }

    /**
     * @brief Asynchronous version of script_flush
     *
     * @tparam Func Callback function type
     * @param func Callback function
     * @return Reference to the Redis handler for chaining
     * @see https://redis.io/commands/script-flush
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<status> &&>, Derived &>
    script_flush(Func &&func) {
        return derived().template command<status>(std::forward<Func>(func), detail::verb<"SCRIPT">, "FLUSH");
    }

    /**
     * @brief Kills the currently executing Lua script (coroutine awaitable)
     *
     * @return redis_awaiter yielding Reply<status>
     * @see https://redis.io/commands/script-kill
     */
    auto
    script_kill() {
        return derived().template make_coro_command<status>(
            [self = detail::awaited_on(this)](auto &&callback) mutable { self->script_kill(std::move(callback)); });
    }

    /**
     * @brief Asynchronous version of script_kill
     *
     * @tparam Func Callback function type
     * @param func Callback function
     * @return Reference to the Redis handler for chaining
     * @see https://redis.io/commands/script-kill
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<status> &&>, Derived &>
    script_kill(Func &&func) {
        return derived().template command<status>(std::forward<Func>(func), detail::verb<"SCRIPT">, "KILL");
    }

    /**
     * @brief Loads a Lua script into the script cache (coroutine awaitable)
     *
     * @param script Lua script to load
     * @return redis_awaiter yielding Reply<std::string> (SHA1 hash of loaded script)
     * @see https://redis.io/commands/script-load
     */
    auto
    script_load(std::string const &script) {
        return derived().template make_coro_command<std::string>(
            [self = detail::awaited_on(this), script = script](auto &&callback) mutable { self->script_load(std::move(callback), script); });
    }

    /**
     * @brief Asynchronous version of script_load
     *
     * @tparam Func Callback function type
     * @param func Callback function
     * @param script Lua script to load
     * @return Reference to the Redis handler for chaining
     * @see https://redis.io/commands/script-load
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<std::string> &&>, Derived &>
    script_load(Func &&func, std::string const &script) {
        return derived().template command<std::string>(std::forward<Func>(func), detail::verb<"SCRIPT">, "LOAD", script);
    }

    /**
     * @brief Read-only variant of EVAL - script cannot perform writes (coroutine awaitable)
     *
     * @tparam Ret Return type of the script execution
     * @param script Lua script to execute
     * @param keys Vector of key names that the script will access
     * @param args Vector of additional arguments to the script
     * @return redis_awaiter yielding Reply<Ret>
     * @see https://redis.io/commands/eval_ro
     */
    template <typename Ret>
    auto
    evalRo(const std::string &script, const std::vector<std::string> &keys = {}, const std::vector<std::string> &args = {}) {
        return derived().template make_coro_command<Ret>(
            [self = detail::awaited_on(this), script = script, keys = keys, args = args](auto &&callback) mutable {
                self->template evalRo<Ret>(std::move(callback), script, keys, args);
            });
    }

    /**
     * @brief Asynchronous version of evalRo
     *
     * @tparam Ret Return type of the script execution
     * @tparam Func Callback function type
     * @param func Callback function
     * @param script Lua script to execute
     * @param keys Vector of key names that the script will access
     * @param args Vector of additional arguments to the script
     * @return Reference to the Redis handler for chaining
     * @see https://redis.io/commands/eval_ro
     */
    template <typename Ret, typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<Ret> &&>, Derived &>
    evalRo(Func &&func, const std::string &script, const std::vector<std::string> &keys = {}, const std::vector<std::string> &args = {}) {
        return derived().template command<Ret>(std::forward<Func>(func), detail::verb<"EVAL_RO">, script, keys.size(), keys, args);
    }

    /**
     * @brief Read-only variant of EVALSHA - script cannot perform writes (coroutine awaitable)
     *
     * @tparam Ret Return type of the script execution
     * @param sha1 SHA1 hash of the script previously loaded with SCRIPT LOAD
     * @param keys Vector of key names that the script will access
     * @param args Vector of additional arguments to the script
     * @return redis_awaiter yielding Reply<Ret>
     * @see https://redis.io/commands/evalsha_ro
     */
    template <typename Ret>
    auto
    evalshaRo(const std::string &sha1, const std::vector<std::string> &keys = {}, const std::vector<std::string> &args = {}) {
        return derived().template make_coro_command<Ret>(
            [self = detail::awaited_on(this), sha1 = sha1, keys = keys, args = args](auto &&callback) mutable {
                self->template evalshaRo<Ret>(std::move(callback), sha1, keys, args);
            });
    }

    /**
     * @brief Asynchronous version of evalshaRo
     *
     * @tparam Ret Return type of the script execution
     * @tparam Func Callback function type
     * @param func Callback function
     * @param sha1 SHA1 hash of the script previously loaded with SCRIPT LOAD
     * @param keys Vector of key names that the script will access
     * @param args Vector of additional arguments to the script
     * @return Reference to the Redis handler for chaining
     * @see https://redis.io/commands/evalsha_ro
     */
    template <typename Ret, typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<Ret> &&>, Derived &>
    evalshaRo(Func &&func, const std::string &sha1, const std::vector<std::string> &keys = {}, const std::vector<std::string> &args = {}) {
        return derived().template command<Ret>(std::forward<Func>(func), detail::verb<"EVALSHA_RO">, sha1, keys.size(), keys, args);
    }

    /**
     * @brief Set the debug mode for Lua scripts (coroutine awaitable)
     *
     * @param mode Debug mode: "YES", "SYNC", or "NO"
     * @return redis_awaiter yielding Reply<status>
     * @see https://redis.io/commands/script-debug
     */
    auto
    scriptDebug(const std::string &mode) {
        return derived().template make_coro_command<status>(
            [self = detail::awaited_on(this), mode = mode](auto &&callback) { self->scriptDebug(std::move(callback), mode); });
    }

    /**
     * @brief Asynchronous version of scriptDebug
     *
     * @tparam Func Callback function type
     * @param func Callback function
     * @param mode Debug mode: "YES", "SYNC", or "NO"
     * @return Reference to the Redis handler for chaining
     * @see https://redis.io/commands/script-debug
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<status> &&>, Derived &>
    scriptDebug(Func &&func, const std::string &mode) {
        return derived().template command<status>(std::forward<Func>(func), detail::verb<"SCRIPT">, "DEBUG", mode);
    }
};

} // namespace qb::redis

#endif // QBM_REDIS_SCRIPTING_COMMANDS_H
