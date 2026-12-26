/**
 * @file qbm/redis/commands/function_commands.h
 * @brief Redis Functions (server-side Lua) command mixin for the qb Redis module.
 *
 * Provides the @ref qb::redis::function_commands CRTP mixin exposing the Redis
 * FUNCTION management commands (LIST, LOAD, DELETE, FLUSH, KILL, STATS, DUMP,
 * RESTORE, HELP) together with FCALL / FCALL_RO function invocation. Each command
 * is offered in both a coroutine-awaitable form and an asynchronous
 * callback-based form.
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * @author qb - C++ Actor Framework
 * @copyright Copyright (c) 2011-2026 qb - isndev (cpp.actor)
 * Licensed under the Apache License, Version 2.0 (http://www.apache.org/licenses/LICENSE-2.0)
 * @ingroup Redis
 */
#ifndef QBM_REDIS_FUNCTION_COMMANDS_H
#define QBM_REDIS_FUNCTION_COMMANDS_H
#include "../reply.h"
#include "../stats.h"

namespace qb::redis {

/**
 * @class function_commands
 * @brief Provides Redis Function command implementations.
 *
 * This class implements Redis commands for working with the Functions feature,
 * which allows management of server-side Lua functions.
 *
 * @tparam Derived The derived class type (CRTP pattern)
 * @ingroup Redis
 */
template <typename Derived>
class function_commands {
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
     * @brief List all functions (coroutine awaitable)
     *
     * Returns a list of all functions stored in the function library as a structured JSON object.
     * Each entry contains information about a function, including name, code, and other details.
     *
     * @param library Optional library name to filter the results
     * @return redis_awaiter yielding Reply<qb::json>
     * @see https://redis.io/commands/function-list
     */
    auto
    function_list(const std::optional<std::string> &library = std::nullopt) {
        return derived().template make_coro_command<qb::json>([self = detail::awaited_on(this), library = library](auto &&callback) mutable {
            self->function_list(std::move(callback), library);
        });
    }

    /**
     * @brief Asynchronous version of function_list
     *
     * @param func Callback function to handle the result
     * @param library Optional library name to filter the results
     * @return Reference to the derived class
     * @see https://redis.io/commands/function-list
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<qb::json> &&>, Derived &>
    function_list(Func &&func, const std::optional<std::string> &library = std::nullopt) {
        if (library) {
            return derived().template command<qb::json>(std::forward<Func>(func), detail::verb<"FUNCTION">, "LIST", "LIBRARYNAME", *library);
        } else {
            return derived().template command<qb::json>(std::forward<Func>(func), detail::verb<"FUNCTION">, "LIST");
        }
    }

    /**
     * @brief Load a library into the function library (coroutine awaitable)
     *
     * Loads a library into the functions library. The code must contain a Lua script
     * that defines a table containing at least one function.
     *
     * @param code Lua code for the library
     * @param options Optional parameters (REPLACE, CONFIG)
     * @return redis_awaiter yielding Reply<status>
     * @see https://redis.io/commands/function-load
     */
    template <typename... Args>
    auto
    function_load(const std::string &code, Args &&...options) {
        return derived().template make_coro_command<status>(
            [self = detail::awaited_on(this), code = code,
             ... options = detail::kept_argument(std::forward<Args>(options))](auto &&callback) mutable {
                // forward the CAPTURED copies (decltype), not the original Args&& — re-applying the
                // original reference type to the value-captured pack is ill-formed (see acl_setuser).
                self->function_load(std::move(callback), code, std::forward<decltype(options)>(options)...);
            });
    }

    /**
     * @brief Asynchronous version of function_load
     *
     * @param func Callback function to handle the result
     * @param code Lua code for the library
     * @param options Optional parameters (REPLACE, CONFIG)
     * @return Reference to the derived class
     * @see https://redis.io/commands/function-load
     */
    template <typename Func, typename... Args>
    std::enable_if_t<std::is_invocable_v<Func, Reply<status> &&>, Derived &>
    function_load(Func &&func, const std::string &code, Args &&...options) {
        return derived().template command<status>(std::forward<Func>(func), detail::verb<"FUNCTION">, "LOAD", std::forward<Args>(options)...,
                                                  code);
    }

    /**
     * @brief Delete a function from the library (coroutine awaitable)
     *
     * Deletes a library and all its functions from the function library.
     *
     * @param library Name of the library to delete
     * @return redis_awaiter yielding Reply<status>
     * @see https://redis.io/commands/function-delete
     */
    auto
    function_delete(const std::string &library) {
        return derived().template make_coro_command<status>(
            [self = detail::awaited_on(this), library = library](auto &&callback) { self->function_delete(std::move(callback), library); });
    }

    /**
     * @brief Asynchronous version of function_delete
     *
     * @param func Callback function to handle the result
     * @param library Name of the library to delete
     * @return Reference to the derived class
     * @see https://redis.io/commands/function-delete
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<status> &&>, Derived &>
    function_delete(Func &&func, const std::string &library) {
        return derived().template command<status>(std::forward<Func>(func), detail::verb<"FUNCTION">, "DELETE", library);
    }

    /**
     * @brief Remove all libraries from the function library (coroutine awaitable)
     *
     * Deletes all libraries and functions from the function library.
     *
     * @param mode Optional flush mode: ASYNC or SYNC (default SYNC)
     * @return redis_awaiter yielding Reply<status>
     * @see https://redis.io/commands/function-flush
     */
    auto
    function_flush(const std::string &mode = "SYNC") {
        return derived().template make_coro_command<status>(
            [self = detail::awaited_on(this), mode = mode](auto &&callback) { self->function_flush(std::move(callback), mode); });
    }

    /**
     * @brief Asynchronous version of function_flush
     *
     * @param func Callback function to handle the result
     * @param mode Optional flush mode: ASYNC or SYNC (default SYNC)
     * @return Reference to the derived class
     * @see https://redis.io/commands/function-flush
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<status> &&>, Derived &>
    function_flush(Func &&func, const std::string &mode = "SYNC") {
        return derived().template command<status>(std::forward<Func>(func), detail::verb<"FUNCTION">, "FLUSH", mode);
    }

    /**
     * @brief Kill a function that is currently executing (coroutine awaitable)
     *
     * Kills a function that is currently executing. Works only on scripts that
     * are currently running.
     *
     * @return redis_awaiter yielding Reply<status>
     * @see https://redis.io/commands/function-kill
     */
    auto
    function_kill() {
        return derived().template make_coro_command<status>(
            [self = detail::awaited_on(this)](auto &&callback) { self->function_kill(std::move(callback)); });
    }

    /**
     * @brief Asynchronous version of function_kill
     *
     * @param func Callback function to handle the result
     * @return Reference to the derived class
     * @see https://redis.io/commands/function-kill
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<status> &&>, Derived &>
    function_kill(Func &&func) {
        return derived().template command<status>(std::forward<Func>(func), detail::verb<"FUNCTION">, "KILL");
    }

    /**
     * @brief Get statistics about the function runtime (coroutine awaitable)
     *
     * Returns information about the function runtime environment.
     *
     * @return redis_awaiter yielding Reply<qb::json>
     * @see https://redis.io/commands/function-stats
     */
    auto
    function_stats() {
        return derived().template make_coro_command<qb::json>(
            [self = detail::awaited_on(this)](auto &&callback) { self->function_stats(std::move(callback)); });
    }

    /**
     * @brief Asynchronous version of function_stats
     *
     * @param func Callback function to handle the result
     * @return Reference to the derived class
     * @see https://redis.io/commands/function-stats
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<qb::json> &&>, Derived &>
    function_stats(Func &&func) {
        return derived().template command<qb::json>(std::forward<Func>(func), detail::verb<"FUNCTION">, "STATS");
    }

    /**
     * @brief Dump all functions (coroutine awaitable)
     *
     * Returns a serialized payload representing all the functions stored in the function library.
     * This payload can be used with the FUNCTION RESTORE command to restore the libraries.
     *
     * @return redis_awaiter yielding Reply<qb::json>
     * @see https://redis.io/commands/function-dump
     */
    auto
    function_dump() {
        return derived().template make_coro_command<qb::json>(
            [self = detail::awaited_on(this)](auto &&callback) { self->function_dump(std::move(callback)); });
    }

    /**
     * @brief Asynchronous version of function_dump
     *
     * @param func Callback function to handle the result
     * @return Reference to the derived class
     * @see https://redis.io/commands/function-dump
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<qb::json> &&>, Derived &>
    function_dump(Func &&func) {
        return derived().template command<qb::json>(std::forward<Func>(func), detail::verb<"FUNCTION">, "DUMP");
    }

    /**
     * @brief Restore functions from the serialized payload (coroutine awaitable)
     *
     * Restores the libraries represented by the given serialized payload.
     * The payload should have been created using the FUNCTION DUMP command.
     *
     * @param payload Serialized payload from function_dump
     * @param policy Optional restore policy: APPEND, REPLACE or FLUSH (default APPEND)
     * @return redis_awaiter yielding Reply<status>
     * @see https://redis.io/commands/function-restore
     */
    auto
    function_restore(const std::string &payload, const std::string &policy = "APPEND") {
        return derived().template make_coro_command<status>(
            [self = detail::awaited_on(this), payload = payload, policy = policy](auto &&callback) {
                self->function_restore(std::move(callback), payload, policy);
            });
    }

    /**
     * @brief Asynchronous version of function_restore
     *
     * @param func Callback function to handle the result
     * @param payload Serialized payload from function_dump
     * @param policy Optional restore policy: APPEND, REPLACE or FLUSH (default APPEND)
     * @return Reference to the derived class
     * @see https://redis.io/commands/function-restore
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<status> &&>, Derived &>
    function_restore(Func &&func, const std::string &payload, const std::string &policy = "APPEND") {
        return derived().template command<status>(std::forward<Func>(func), detail::verb<"FUNCTION">, "RESTORE", payload, policy);
    }

    /**
     * @brief Get help information about function commands (coroutine awaitable)
     *
     * Returns an array of strings with help information about Redis FUNCTION commands.
     *
     * @return redis_awaiter yielding Reply<std::vector<std::string>>
     * @see https://redis.io/commands/function-help
     */
    auto
    function_help() {
        return derived().template make_coro_command<std::vector<std::string>>(
            [self = detail::awaited_on(this)](auto &&callback) { self->function_help(std::move(callback)); });
    }

    /**
     * @brief Asynchronous version of function_help
     *
     * @param func Callback function to handle the result
     * @return Reference to the derived class
     * @see https://redis.io/commands/function-help
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<std::vector<std::string>> &&>, Derived &>
    function_help(Func &&func) {
        return derived().template command<std::vector<std::string>>(std::forward<Func>(func), detail::verb<"FUNCTION">, "HELP");
    }

    /**
     * @brief Invoke a function (coroutine awaitable)
     *
     * Calls a Redis function previously loaded with FUNCTION LOAD.
     *
     * @tparam Ret Expected return type (e.g. std::string, long long, qb::json)
     * @param name Function name (e.g. "mylib::myfunc")
     * @param keys Key arguments passed to the function
     * @param args Additional arguments passed to the function
     * @return redis_awaiter yielding Reply<Ret>
     * @see https://redis.io/commands/fcall
     */
    template <typename Ret>
    auto
    fcall(const std::string &name, const std::vector<std::string> &keys = {}, const std::vector<std::string> &args = {}) {
        return derived().template make_coro_command<Ret>(
            [self = detail::awaited_on(this), name = name, keys = keys, args = args](auto &&callback) mutable {
                self->template fcall<Ret>(std::move(callback), name, keys, args);
            });
    }

    /**
     * @brief Asynchronous version of fcall
     *
     * @tparam Ret Expected return type
     * @tparam Func Callback function type
     * @param func Callback function to handle the result
     * @param name Function name
     * @param keys Key arguments
     * @param args Additional arguments
     * @return Reference to the derived class
     * @see https://redis.io/commands/fcall
     */
    template <typename Ret, typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<Ret> &&>, Derived &>
    fcall(Func &&func, const std::string &name, const std::vector<std::string> &keys = {}, const std::vector<std::string> &args = {}) {
        return derived().template command<Ret>(std::forward<Func>(func), detail::verb<"FCALL">, name, keys.size(), keys, args);
    }

    /**
     * @brief Read-only variant of FCALL - function cannot perform writes (coroutine awaitable)
     *
     * Calls a Redis function in read-only mode. The function cannot perform any write operations.
     *
     * @tparam Ret Expected return type
     * @param name Function name (e.g. "mylib::myfunc")
     * @param keys Key arguments passed to the function
     * @param args Additional arguments passed to the function
     * @return redis_awaiter yielding Reply<Ret>
     * @see https://redis.io/commands/fcall_ro
     */
    template <typename Ret>
    auto
    fcallRo(const std::string &name, const std::vector<std::string> &keys = {}, const std::vector<std::string> &args = {}) {
        return derived().template make_coro_command<Ret>(
            [self = detail::awaited_on(this), name = name, keys = keys, args = args](auto &&callback) mutable {
                self->template fcallRo<Ret>(std::move(callback), name, keys, args);
            });
    }

    /**
     * @brief Asynchronous version of fcallRo
     *
     * @tparam Ret Expected return type
     * @tparam Func Callback function type
     * @param func Callback function to handle the result
     * @param name Function name
     * @param keys Key arguments
     * @param args Additional arguments
     * @return Reference to the derived class
     * @see https://redis.io/commands/fcall_ro
     */
    template <typename Ret, typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<Ret> &&>, Derived &>
    fcallRo(Func &&func, const std::string &name, const std::vector<std::string> &keys = {}, const std::vector<std::string> &args = {}) {
        return derived().template command<Ret>(std::forward<Func>(func), detail::verb<"FCALL_RO">, name, keys.size(), keys, args);
    }
};

} // namespace qb::redis

#endif // QBM_REDIS_FUNCTION_COMMANDS_H
