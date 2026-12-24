/**
 * @file qbm/redis/commands/server_commands.h
 * @brief Redis server-administration command mixin (CLIENT, CONFIG, COMMAND,
 *
 *        MEMORY, LATENCY, SLOWLOG, persistence, replication, ...)
 *
 * Defines the @ref qb::redis::server_commands CRTP mixin, which exposes the
 * Redis server-management command family. Each command is offered in two forms:
 * a coroutine-awaitable overload returning a @c redis_awaiter, and a callback
 * overload returning a reference to the derived handler for chaining.
 *
 *            SPDX-License-Identifier: Apache-2.0
 *
 * @author qb - C++ Actor Framework
 * @copyright Copyright (c) 2011-2026 qb - isndev (cpp.actor)
 * Licensed under the Apache License, Version 2.0 (http://www.apache.org/licenses/LICENSE-2.0)
 * @ingroup Redis
 */
#ifndef QBM_REDIS_SERVER_COMMANDS_H
#define QBM_REDIS_SERVER_COMMANDS_H
#include <charconv>
#include <map>
#include <sstream>
#include <string>
#include <tuple>
#include <vector>
#include <qb/system/parse.h>
#include <qb/system/time.h> // qb::duration / qb::detail::to_ev_seconds — debug_sleep() takes one
#include "../reply.h"
#include "../stats.h"

namespace qb::redis {

/**
 * @class server_commands
 * @brief Provides Redis server administration command implementations.
 *
 * Commands return awaiters for coroutine-first async I/O.
 * Callback overloads are preserved for compatibility.
 *
 * @tparam Derived The derived class type (CRTP pattern)
 */
template <typename Derived>
class server_commands {
private:
    constexpr Derived &
    derived() {
        return static_cast<Derived &>(*this);
    }

    /**
     * @brief Helper method to parse INFO command output into memory_info structure
     *
     * @param info_str The raw INFO command output
     * @return Structured memory_info object with parsed data
     */
    static qb::redis::memory_info
    parse_info_to_memory_info(const std::string &info_str) {
        qb::redis::memory_info info;
        std::istringstream     iss(info_str);
        std::string            line;

        while (std::getline(iss, line)) {
            // Redis INFO is CRLF-terminated, but std::getline only strips the
            // '\n'; drop the trailing '\r' so each field value is the clean whole
            // token. Otherwise "1048576\r" fails a strict numeric parse — the old
            // std::stoull silently tolerated the stray '\r' by stopping at the
            // first non-digit; stripping it keeps strict parsing exact instead.
            if (!line.empty() && line.back() == '\r') {
                line.pop_back();
            }

            // Skip empty lines and comments
            if (line.empty() || line[0] == '#') {
                continue;
            }

            // Parse key-value pairs
            size_t pos = line.find(':');
            if (pos != std::string::npos) {
                std::string key = line.substr(0, pos);
                std::string val = line.substr(pos + 1);

                // INFO values are best-effort whole numeric fields: a missing or
                // malformed field defaults to 0 (struct members are 0-initialized),
                // it never aborts parsing of the rest of the report. qb::to_number is
                // strict (whole field, no trailing data) and noexcept, so the former
                // try/catch swallow of std::stoull is no longer needed.
                if (key == "used_memory") {
                    info.used_memory = qb::to_number<unsigned long long>(val).value_or(0);
                } else if (key == "used_memory_peak") {
                    info.used_memory_peak = qb::to_number<unsigned long long>(val).value_or(0);
                } else if (key == "used_memory_lua") {
                    info.used_memory_lua = qb::to_number<unsigned long long>(val).value_or(0);
                } else if (key == "used_memory_scripts") {
                    info.used_memory_scripts = qb::to_number<unsigned long long>(val).value_or(0);
                } else if (key == "connected_clients") {
                    info.number_of_connected_clients = qb::to_number<unsigned long long>(val).value_or(0);
                } else if (key == "connected_slaves") {
                    info.number_of_slaves   = qb::to_number<unsigned long long>(val).value_or(0);
                    info.number_of_replicas = qb::to_number<unsigned long long>(val).value_or(0);
                } else if (key == "total_commands_processed") {
                    info.total_commands_processed     = qb::to_number<unsigned long long>(val).value_or(0);
                    info.number_of_commands_processed = qb::to_number<unsigned long long>(val).value_or(0);
                } else if (key == "total_connections_received") {
                    info.total_connections_received = qb::to_number<unsigned long long>(val).value_or(0);
                } else if (key == "instantaneous_ops_per_sec") {
                    info.instantaneous_ops_per_sec = qb::to_number<unsigned long long>(val).value_or(0);
                } else if (key == "total_net_input_bytes") {
                    info.total_net_input_bytes = qb::to_number<unsigned long long>(val).value_or(0);
                } else if (key == "total_net_output_bytes") {
                    info.total_net_output_bytes = qb::to_number<unsigned long long>(val).value_or(0);
                } else if (key == "instantaneous_input_kbps") {
                    info.instantaneous_input_kbps = qb::to_number<unsigned long long>(val).value_or(0);
                } else if (key == "instantaneous_output_kbps") {
                    info.instantaneous_output_kbps = qb::to_number<unsigned long long>(val).value_or(0);
                } else if (key.find("db") == 0 && key.length() > 2) {
                    // Extract number of keys from db0:keys=1,expires=0,avg_ttl=0
                    size_t key_pos = val.find("keys=");
                    if (key_pos != std::string::npos) {
                        size_t      comma_pos  = val.find(',', key_pos);
                        std::string keys_count = val.substr(key_pos + 5, comma_pos - (key_pos + 5));
                        info.number_of_keys += qb::to_number<unsigned long long>(keys_count).value_or(0);
                    }

                    // Extract number of expires from db0:keys=1,expires=0,avg_ttl=0
                    size_t expires_pos = val.find("expires=");
                    if (expires_pos != std::string::npos) {
                        size_t      comma_pos     = val.find(',', expires_pos);
                        std::string expires_count = val.substr(expires_pos + 8, comma_pos - (expires_pos + 8));
                        info.number_of_expires += qb::to_number<unsigned long long>(expires_count).value_or(0);
                    }
                }
            }
        }

        return info;
    }

public:
    // =============== Client Management Commands ===============

    /**
     * @brief Kills client connections matching the given filters.
     *
     * @param addr Client address to kill (`ADDR` filter); empty to not filter on address
     * @param id Client ID to kill (`ID` filter); 0 to not filter on id
     * @param type Client type to kill (`TYPE` filter); empty to not filter on type
     * @param skipme Whether to skip killing the current client (`SKIPME` filter)
     * @return The NUMBER of connections killed.
     * @see https://redis.io/commands/client-kill
     *
     * @note Redis has two reply shapes for `CLIENT KILL`: the legacy positional form
     *       (`CLIENT KILL addr:port`) answers `+OK`, and the filter form
     *       (`CLIENT KILL ADDR … / ID … / TYPE … / SKIPME …`) answers with an integer count.
     *       This function always emits the FILTER form — `skipme` defaults to `true`, so even
     *       `client_kill()` with no arguments sends `SKIPME yes` — so the reply is always an
     *       integer. It was declared `Reply<status>`, which cannot decode one: every call, on
     *       every argument combination, failed with "STRING or ERROR required for status".
     *       Found by qbm/redis/tests/integration/resilience/, which is the first test to call it.
     */
    auto
    client_kill(const std::string &addr = "", long long id = 0, const std::string &type = "", bool skipme = true) {
        return derived().template make_coro_command<long long>(
            [this, addr, id, type, skipme](auto &&callback) { this->client_kill(std::move(callback), addr, id, type, skipme); });
    }

    /**
     * @brief Asynchronous version of client_kill
     *
     * @tparam Func Callback function type
     * @param func Callback function to handle the result (the number of connections killed)
     * @param addr Client address to kill
     * @param id Client ID to kill
     * @param type Client type to kill
     * @param skipme Whether to skip killing the current client
     * @return Reference to the derived class
     * @see https://redis.io/commands/client-kill
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<long long> &&>, Derived &>
    client_kill(Func &&func, const std::string &addr = "", long long id = 0, const std::string &type = "", bool skipme = true) {
        std::vector<std::string> args;
        if (!addr.empty()) {
            args.push_back("ADDR");
            args.push_back(addr);
        }
        if (id != 0) {
            args.push_back("ID");
            args.push_back(std::to_string(id));
        }
        if (!type.empty()) {
            args.push_back("TYPE");
            args.push_back(type);
        }
        args.push_back("SKIPME");
        args.push_back(skipme ? "yes" : "no");
        return derived().template command<long long>(std::forward<Func>(func), detail::verb<"CLIENT">, "KILL", args);
    }

    /**
     * @brief Returns the client ID for the current connection (coroutine awaitable)
     *
     * @return redis_awaiter yielding Reply<long long>
     * @see https://redis.io/commands/client-id
     */
    auto
    client_id() {
        return derived().template make_coro_command<long long>([this](auto &&callback) { this->client_id(std::move(callback)); });
    }

    /**
     * @brief Asynchronous version of client_id
     * @see https://redis.io/commands/client-id
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<long long> &&>, Derived &>
    client_id(Func &&func) {
        return derived().template command<long long>(std::forward<Func>(func), detail::verb<"CLIENT">, "ID");
    }

    /**
     * @brief Gets the current client name (coroutine awaitable)
     *
     * @return redis_awaiter yielding Reply<std::optional<std::string>>
     * @see https://redis.io/commands/client-getname
     */
    auto
    client_getname() {
        return derived().template make_coro_command<std::optional<std::string>>(
            [this](auto &&callback) { this->client_getname(std::move(callback)); });
    }

    /**
     * @brief Asynchronous version of client_getname
     * @see https://redis.io/commands/client-getname
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<std::optional<std::string>> &&>, Derived &>
    client_getname(Func &&func) {
        return derived().template command<std::optional<std::string>>(std::forward<Func>(func), detail::verb<"CLIENT">, "GETNAME");
    }

    /**
     * @brief Sets the current client name (coroutine awaitable)
     *
     * @param name New client name
     * @return redis_awaiter yielding Reply<status>
     * @see https://redis.io/commands/client-setname
     */
    auto
    client_setname(const std::string &name) {
        return derived().template make_coro_command<status>([this, name](auto &&callback) { this->client_setname(std::move(callback), name); });
    }

    /**
     * @brief Asynchronous version of client_setname
     * @see https://redis.io/commands/client-setname
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<status> &&>, Derived &>
    client_setname(Func &&func, const std::string &name) {
        return derived().template command<status>(std::forward<Func>(func), detail::verb<"CLIENT">, "SETNAME", name);
    }

    /**
     * @brief Stops processing commands from clients for specified milliseconds (coroutine awaitable)
     *
     * @param timeout Time in milliseconds to block commands
     * @param mode Type of commands to block (WRITE or ALL)
     * @return redis_awaiter yielding Reply<status>
     * @see https://redis.io/commands/client-pause
     */
    auto
    client_pause(long long timeout, const std::string &mode = "ALL") {
        return derived().template make_coro_command<status>(
            [this, timeout, mode](auto &&callback) { this->client_pause(std::move(callback), timeout, mode); });
    }

    /**
     * @brief Asynchronous version of client_pause
     *
     * @tparam Func Callback function type
     * @param func Callback function to handle the result
     * @param timeout Time in milliseconds to block commands
     * @param mode Type of commands to block (WRITE or ALL)
     * @return Reference to the derived class
     * @see https://redis.io/commands/client-pause
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<status> &&>, Derived &>
    client_pause(Func &&func, long long timeout, const std::string &mode = "ALL") {
        return derived().template command<status>(std::forward<Func>(func), detail::verb<"CLIENT">, "PAUSE", timeout, mode);
    }

    /**
     * @brief Enables or disables client tracking (coroutine awaitable)
     *
     * @param enabled Whether to enable tracking
     * @return redis_awaiter yielding Reply<status>
     * @see https://redis.io/commands/client-tracking
     */
    auto
    client_tracking(bool enabled = true) {
        return derived().template make_coro_command<status>(
            [this, enabled](auto &&callback) { this->client_tracking(std::move(callback), enabled); });
    }

    /**
     * @brief Asynchronous version of client_tracking
     * @see https://redis.io/commands/client-tracking
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<status> &&>, Derived &>
    client_tracking(Func &&func, bool enabled = true) {
        return derived().template command<status>(std::forward<Func>(func), detail::verb<"CLIENT">, "TRACKING", enabled ? "ON" : "OFF");
    }

    /**
     * @brief Unblocks a client by ID (coroutine awaitable)
     *
     * @param client_id ID of client to unblock
     * @param error Unblock with the UNBLOCKED error instead of as a timeout (default: false)
     * @return redis_awaiter yielding Reply<bool>: true if the client was blocked (`:1`), else false (`:0`)
     * @see https://redis.io/commands/client-unblock
     */
    auto
    client_unblock(long long client_id, bool error = false) {
        return derived().template make_coro_command<bool>(
            [this, client_id, error](auto &&callback) { this->client_unblock(std::move(callback), client_id, error); });
    }

    /**
     * @brief Asynchronous version of client_unblock
     *
     * @tparam Func Callback function type
     * @param func Callback function to handle the result
     * @param client_id ID of client to unblock
     * @param error Whether to unblock with an error (default: false)
     * @return Reference to the derived class
     * @see https://redis.io/commands/client-unblock
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<bool> &&>, Derived &>
    client_unblock(Func &&func, long long client_id, bool error = false) {
        std::vector<std::string> args{"UNBLOCK", std::to_string(client_id)};
        if (error) {
            args.push_back("ERROR");
        }
        return derived().template command<bool>(std::forward<Func>(func), detail::verb<"CLIENT">, args);
    }

    // =============== Configuration Commands ===============

    /**
     * @brief Gets a configuration parameter (coroutine awaitable)
     *
     * @param parameter Parameter name
     * @return redis_awaiter yielding Reply<std::vector<std::pair<std::string, std::string>>>
     * @see https://redis.io/commands/config-get
     */
    auto
    config_get(const std::string &parameter) {
        return derived().template make_coro_command<std::vector<std::pair<std::string, std::string>>>(
            [this, parameter](auto &&callback) { this->config_get(std::move(callback), parameter); });
    }

    /**
     * @brief Asynchronous version of config_get
     *
     * @param func Callback function to handle the result
     * @param parameter Parameter name
     * @return Reference to the derived class
     * @see https://redis.io/commands/config-get
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<std::vector<std::pair<std::string, std::string>>> &&>, Derived &>
    config_get(Func &&func, const std::string &parameter) {
        const detail::client_life<Func> life{derived()};
        auto                            answer = [f = std::forward<Func>(func)](auto &&reply) mutable {
            Reply<std::vector<std::pair<std::string, std::string>>> r{reply.ok(), {}, std::move(reply.raw()), std::move(reply.error())};
            if (reply.ok()) {
                for (size_t i = 0; i < reply.result().size(); i += 2) {
                    if (i + 1 < reply.result().size()) {
                        r.result().emplace_back(reply.result()[i], reply.result()[i + 1]);
                    }
                }
            }
            f(std::move(r));
        };
        if (!life) [[unlikely]]
            return derived();
        return derived().template command<std::vector<std::string>>(std::move(answer), detail::verb<"CONFIG">, "GET", parameter);
    }

    /**
     * @brief Sets a configuration parameter (coroutine awaitable)
     *
     * @param parameter Parameter name
     * @param value Parameter value
     * @return redis_awaiter yielding Reply<status>
     * @see https://redis.io/commands/config-set
     */
    auto
    config_set(const std::string &parameter, const std::string &value) {
        return derived().template make_coro_command<status>(
            [this, parameter, value](auto &&callback) { this->config_set(std::move(callback), parameter, value); });
    }

    /**
     * @brief Asynchronous version of config_set
     * @see https://redis.io/commands/config-set
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<status> &&>, Derived &>
    config_set(Func &&func, const std::string &parameter, const std::string &value) {
        return derived().template command<status>(std::forward<Func>(func), detail::verb<"CONFIG">, "SET", parameter, value);
    }

    /**
     * @brief Resets server statistics (coroutine awaitable)
     *
     * @return redis_awaiter yielding Reply<status>
     * @see https://redis.io/commands/config-resetstat
     */
    auto
    config_resetstat() {
        return derived().template make_coro_command<status>([this](auto &&callback) { this->config_resetstat(std::move(callback)); });
    }

    /**
     * @brief Asynchronous version of config_resetstat
     * @see https://redis.io/commands/config-resetstat
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<status> &&>, Derived &>
    config_resetstat(Func &&func) {
        return derived().template command<status>(std::forward<Func>(func), detail::verb<"CONFIG">, "RESETSTAT");
    }

    /**
     * @brief Rewrites the configuration file (coroutine awaitable)
     *
     * @return redis_awaiter yielding Reply<status>
     * @see https://redis.io/commands/config-rewrite
     */
    auto
    config_rewrite() {
        return derived().template make_coro_command<status>([this](auto &&callback) { this->config_rewrite(std::move(callback)); });
    }

    /**
     * @brief Asynchronous version of config_rewrite
     * @see https://redis.io/commands/config-rewrite
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<status> &&>, Derived &>
    config_rewrite(Func &&func) {
        return derived().template command<status>(std::forward<Func>(func), detail::verb<"CONFIG">, "REWRITE");
    }

    // =============== Command Information Commands ===============

    /**
     * @brief Gets the metadata of Redis commands, one JSON object per name (coroutine awaitable)
     *
     * COMMAND INFO answers each name with a positional array -- name, arity, flags, first key,
     * last key, step, then ACL categories (Redis 6.0), tips, key specifications and subcommands
     * (7.0) -- or a nil for a name the server does not know (Huly QB-653). The reply is a JSON
     * array with one object per name, its positions named `name`, `arity`, `flags`, `first_key`,
     * `last_key`, `step`, `acl_categories`, `tips`, `key_specifications` and `subcommands` (each
     * subcommand the same object) and their native types kept: integers stay integers, flags and
     * tips stay strings, a key specification is an object in RESP2 and RESP3 alike. A server that
     * sends fewer positions yields fewer fields; positions a later server appends stay in `raw()`.
     * An unknown name is `null`. A failure keeps its reason and the raw reply.
     *
     * @param command_names Command names; empty asks for every command
     * @return redis_awaiter yielding Reply<qb::json>: an array, one object or null per name
     * @see https://redis.io/commands/command-info
     */
    auto
    command_info(const std::vector<std::string> &command_names = {}) {
        return derived().template make_coro_command<qb::json>(
            [this, command_names](auto &&callback) { this->command_info(std::move(callback), command_names); });
    }

    /**
     * @brief Asynchronous version of command_info
     *
     * @param func Callback function to handle the result
     * @param command_names Command names; empty asks for every command
     * @return Reference to the derived class
     * @see https://redis.io/commands/command-info
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<qb::json> &&>, Derived &>
    command_info(Func &&func, const std::vector<std::string> &command_names = {}) {
        // Decoded by its command-local tag, then delivered as Reply<qb::json> with ok, the
        // decoded value, the raw reply and the reason all carried across -- the former reshape
        // copied ok() alone and dropped the reason of a failed reply.
        const detail::client_life<Func> life{derived()};
        auto                            answer =
            [f = std::tuple<detail::kept_callable_t<Func>>{std::forward<Func>(func)}](Reply<reply::command_info_json_reply> &&reply) mutable {
                std::get<0>(f)(Reply<qb::json>{reply.ok(), std::move(reply.result().value), std::move(reply.raw()), std::move(reply.error())});
            };
        if (!life) [[unlikely]]
            return derived();
        return derived().template command<reply::command_info_json_reply>(std::move(answer), detail::verb<"COMMAND">, "INFO", command_names);
    }

    /**
     * @brief Get the number of commands in the command list (coroutine awaitable)
     *
     * @return redis_awaiter yielding Reply<long long>
     * @see https://redis.io/commands/command-count
     */
    auto
    command_count() {
        return derived().template make_coro_command<long long>([this](auto &&callback) { this->command_count(std::move(callback)); });
    }

    /**
     * @brief Asynchronous version of command_count
     *
     * @tparam Func Callback function type
     * @param func Callback function to handle the result
     * @return Reference to the derived class
     * @see https://redis.io/commands/command-count
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<long long> &&>, Derived &>
    command_count(Func &&func) {
        return derived().template command<long long>(std::forward<Func>(func), detail::verb<"COMMAND">, "COUNT");
    }

    /**
     * @brief Gets the keys from a command (coroutine awaitable)
     *
     * @param command Command to get keys from
     * @param args Command arguments
     * @return redis_awaiter yielding Reply<std::vector<std::string>>
     * @see https://redis.io/commands/command-getkeys
     */
    auto
    command_getkeys(const std::string &command, const std::vector<std::string> &args) {
        return derived().template make_coro_command<std::vector<std::string>>(
            [this, command, args](auto &&callback) { this->command_getkeys(std::move(callback), command, args); });
    }

    /**
     * @brief Asynchronous version of command_getkeys
     * @see https://redis.io/commands/command-getkeys
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<std::vector<std::string>> &&>, Derived &>
    command_getkeys(Func &&func, const std::string &command, const std::vector<std::string> &args) {
        return derived().template command<std::vector<std::string>>(std::forward<Func>(func), detail::verb<"COMMAND">, "GETKEYS", command,
                                                                    args);
    }

    /**
     * @brief Gets information about Redis commands as JSON
     *
     * This command returns detailed information about all Redis commands
     * as a structured JSON object.
     *
     * @return Structured qb::json with command information
     * @see https://redis.io/commands/command
     */
    auto
    command() {
        return derived().template make_coro_command<qb::json>([this](auto &&callback) { this->command(std::move(callback)); });
    }

    /**
     * @brief Gets information about Redis commands as JSON
     *
     * This command returns detailed information about specific Redis commands
     * as a structured JSON object.
     *
     * @param command_names List of command names to get info about
     * @return Structured qb::json with command information
     * @see https://redis.io/commands/command
     */
    auto
    command(const std::vector<std::string> &command_names) {
        return derived().template make_coro_command<qb::json>(
            [this, command_names](auto &&callback) { this->command(std::move(callback), command_names); });
    }

    /**
     * @brief Asynchronous version of command (all commands)
     *
     * @param func Callback function to handle the result
     * @return Reference to the derived class
     * @see https://redis.io/commands/command
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<qb::json> &&>, Derived &>
    command(Func &&func) {
        return derived().template command<qb::json>(std::forward<Func>(func), detail::verb<"COMMAND">);
    }

    /**
     * @brief Asynchronous version of command (specific commands)
     *
     * @param func Callback function to handle the result
     * @param command_names List of command names to get info about
     * @return Reference to the derived class
     * @see https://redis.io/commands/command
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<qb::json> &&>, Derived &>
    command(Func &&func, const std::vector<std::string> &command_names) {
        if (command_names.empty()) { // Should ideally not happen
            return command(std::forward<Func>(func));
        }
        return derived().template command<qb::json>(std::forward<Func>(func), detail::verb<"COMMAND">, "INFO", command_names);
    }

    /**
     * @brief Gets statistics about command usage as JSON
     *
     * Reads INFO commandstats into a JSON object. Each native cmdstat_* key maps
     * to its complete textual value; individual counter fields are not coerced.
     *
     * @return Structured qb::json with command statistics
     * @see https://redis.io/commands/info
     */
    auto
    command_stats() {
        return derived().template make_coro_command<qb::json>([this](auto &&callback) { this->command_stats(std::move(callback)); });
    }

    /**
     * @brief Asynchronous version of command_stats
     *
     * @param func Callback function to handle the result
     * @return Reference to the derived class
     * @see https://redis.io/commands/info
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<qb::json> &&>, Derived &>
    command_stats(Func &&func) {
        const detail::client_life<Func> life{derived()};
        auto                            answer =
            [f = std::tuple<detail::kept_callable_t<Func>>{std::forward<Func>(func)}](Reply<reply::command_stats_json_reply> &&reply) mutable {
                std::get<0>(f)(Reply<qb::json>{reply.ok(), std::move(reply.result().value), std::move(reply.raw()), std::move(reply.error())});
            };
        if (!life) [[unlikely]]
            return derived();
        return derived().template command<reply::command_stats_json_reply>(std::move(answer), detail::verb<"INFO">, "commandstats");
    }

    // =============== Debug Commands ===============

    /**
     * @brief Gets debugging information about a key
     *
     * @param key Key to debug
     * @return Debug information
     * @see https://redis.io/commands/debug-object
     */
    auto
    debug_object(const std::string &key) {
        return derived().template make_coro_command<std::string>(
            [this, key](auto &&callback) { this->debug_object(std::move(callback), key); });
    }

    /**
     * @brief Asynchronous version of debug_object
     *
     * @param func Callback function to handle the result
     * @param key Key to debug
     * @return Reference to the derived class
     * @see https://redis.io/commands/debug-object
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<std::string> &&>, Derived &>
    debug_object(Func &&func, const std::string &key) {
        return derived().template command<std::string>(std::forward<Func>(func), detail::verb<"DEBUG">, "OBJECT", key);
    }

    /**
     * @brief Forces a segfault (for testing) (coroutine awaitable)
     *
     * @return redis_awaiter yielding Reply<status>
     * @see https://redis.io/commands/debug-segfault
     */
    auto
    debug_segfault() {
        return derived().template make_coro_command<status>([this](auto &&callback) { this->debug_segfault(std::move(callback)); });
    }

    /**
     * @brief Asynchronous version of debug_segfault
     * @see https://redis.io/commands/debug-segfault
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<status> &&>, Derived &>
    debug_segfault(Func &&func) {
        return derived().template command<status>(std::forward<Func>(func), detail::verb<"DEBUG">, "SEGFAULT");
    }

    /**
     * @brief Sleeps for a specified time (for testing) (coroutine awaitable)
     *
     * @param delay Delay as a qb::duration
     * @return redis_awaiter yielding Reply<status>
     * @see https://redis.io/commands/debug-sleep
     */
    auto
    debug_sleep(qb::duration delay) {
        return derived().template make_coro_command<status>([this, delay](auto &&callback) { this->debug_sleep(std::move(callback), delay); });
    }

    /**
     * @brief Asynchronous version of debug_sleep
     * @see https://redis.io/commands/debug-sleep
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<status> &&>, Derived &>
    debug_sleep(Func &&func, qb::duration delay) {
        return derived().template command<status>(std::forward<Func>(func), detail::verb<"DEBUG">, "SLEEP", qb::detail::to_ev_seconds(delay));
    }

    // =============== Memory Commands ===============

    /**
     * @brief Gets a report about memory usage
     *
     * @return Memory report
     * @see https://redis.io/commands/memory-doctor
     */
    auto
    memory_doctor() {
        return derived().template make_coro_command<std::string>([this](auto &&callback) { this->memory_doctor(std::move(callback)); });
    }

    /**
     * @brief Asynchronous version of memory_doctor
     *
     * @param func Callback function to handle the result
     * @return Reference to the derived class
     * @see https://redis.io/commands/memory-doctor
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<std::string> &&>, Derived &>
    memory_doctor(Func &&func) {
        return derived().template command<std::string>(std::forward<Func>(func), detail::verb<"MEMORY">, "DOCTOR");
    }

    /**
     * @brief Gets help about memory commands (coroutine awaitable)
     *
     * @return redis_awaiter yielding Reply<std::vector<std::string>>
     * @see https://redis.io/commands/memory-help
     */
    auto
    memory_help() {
        return derived().template make_coro_command<std::vector<std::string>>(
            [this](auto &&callback) { this->memory_help(std::move(callback)); });
    }

    /**
     * @brief Asynchronous version of memory_help
     * @see https://redis.io/commands/memory-help
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<std::vector<std::string>> &&>, Derived &>
    memory_help(Func &&func) {
        return derived().template command<std::vector<std::string>>(std::forward<Func>(func), detail::verb<"MEMORY">, "HELP");
    }

    /**
     * @brief Gets malloc statistics (coroutine awaitable)
     *
     * @return redis_awaiter yielding Reply<std::string>
     * @see https://redis.io/commands/memory-malloc-stats
     */
    auto
    memory_malloc_stats() {
        return derived().template make_coro_command<std::string>([this](auto &&callback) { this->memory_malloc_stats(std::move(callback)); });
    }

    /**
     * @brief Asynchronous version of memory_malloc_stats
     * @see https://redis.io/commands/memory-malloc-stats
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<std::string> &&>, Derived &>
    memory_malloc_stats(Func &&func) {
        return derived().template command<std::string>(std::forward<Func>(func), detail::verb<"MEMORY">, "MALLOC-STATS");
    }

    /**
     * @brief Purges memory (coroutine awaitable)
     *
     * @return redis_awaiter yielding Reply<status>
     * @see https://redis.io/commands/memory-purge
     */
    auto
    memory_purge() {
        return derived().template make_coro_command<status>([this](auto &&callback) { this->memory_purge(std::move(callback)); });
    }

    /**
     * @brief Asynchronous version of memory_purge
     * @see https://redis.io/commands/memory-purge
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<status> &&>, Derived &>
    memory_purge(Func &&func) {
        return derived().template command<status>(std::forward<Func>(func), detail::verb<"MEMORY">, "PURGE");
    }

    /**
     * @brief Gets memory usage of a key (coroutine awaitable)
     *
     * @param key Key to check
     * @param samples Number of samples for sampling
     * @return redis_awaiter yielding Reply<long long>: bytes; 0 for a missing key (nil, kept in raw())
     * @see https://redis.io/commands/memory-usage
     */
    auto
    memory_usage(const std::string &key, long long samples = 0) {
        return derived().template make_coro_command<long long>(
            [this, key, samples](auto &&callback) { this->memory_usage(std::move(callback), key, samples); });
    }

    /**
     * @brief Asynchronous version of memory_usage
     * @see https://redis.io/commands/memory-usage
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<long long> &&>, Derived &>
    memory_usage(Func &&func, const std::string &key, long long samples = 0) {
        std::vector<std::string> args;
        if (samples > 0)
            args = {"SAMPLES", std::to_string(samples)};
        // A missing key answers nil: zero bytes, not a decode failure (Huly QB-655).
        const detail::client_life<Func> life{derived()};
        auto                            answer = nil_as_default<long long>(std::forward<Func>(func));
        if (!life) [[unlikely]]
            return derived();
        return derived().template command<std::optional<long long>>(std::move(answer), detail::verb<"MEMORY">, "USAGE", key, args);
    }

    // =============== Role Commands ===============

    /**
     * @brief Gets the replication role of the server (coroutine awaitable).
     *
     * @return redis_awaiter yielding Reply<qb::json>
     * @note ROLE replies with a HETEROGENEOUS array whose shape depends on the role —
     *       it is NOT a flat string list:
     *         - master:  ["master",  <repl_offset:int>, [[ip, port, offset], ...]]
     *         - replica: ["slave",   <master_ip>, <master_port:int>, <state>, <offset:int>]
     *         - sentinel:["sentinel", [<master_name>, ...]]
     *       Because elements mix string / integer / nested-array, the typed result is a
     *       `qb::json` with the positional arrays preserved for every role. Index [0]
     *       is the role token; the remaining elements are role-specific. Names remain
     *       opaque strings and replication offsets remain native integers.
     * @see https://redis.io/commands/role
     */
    auto
    role() {
        return derived().template make_coro_command<qb::json>([this](auto &&callback) { this->role(std::move(callback)); });
    }

    /**
     * @brief Asynchronous version of role
     *
     * @param func Callback function to handle the result
     * @return Reference to the derived class
     * @see https://redis.io/commands/role
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<qb::json> &&>, Derived &>
    role(Func &&func) {
        const detail::client_life<Func> life{derived()};
        auto answer = [f = std::tuple<detail::kept_callable_t<Func>>{std::forward<Func>(func)}](Reply<reply::role_json_reply> &&reply) mutable {
            std::get<0>(f)(Reply<qb::json>{reply.ok(), std::move(reply.result().value), std::move(reply.raw()), std::move(reply.error())});
        };
        if (!life) [[unlikely]]
            return derived();
        return derived().template command<reply::role_json_reply>(std::move(answer), detail::verb<"ROLE">);
    }

    // =============== Shutdown Commands ===============

    /**
     * @brief Synchronously saves the dataset to disk and then shuts down the server
     *
     * This command instructs the Redis server to stop accepting commands from clients
     * and save the dataset to disk before shutting down.
     *
     * @param save_option "SAVE" to save before shutdown, "NOSAVE" to not save
     * @return redis_awaiter yielding Reply<status>
     * @see https://redis.io/commands/shutdown
     */
    auto
    shutdown(const std::string &save_option = "") {
        return derived().template make_coro_command<status>(
            [this, save_option](auto &&callback) { this->shutdown(std::move(callback), save_option); });
    }

    /**
     * @brief Asynchronous version of shutdown
     *
     * @tparam Func Callback function type
     * @param func Callback function to handle the result
     * @param save_option "SAVE" to save before shutdown, "NOSAVE" to not save
     * @return Reference to the derived class
     * @see https://redis.io/commands/shutdown
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<status> &&>, Derived &>
    shutdown(Func &&func, const std::string &save_option = "") {
        if (save_option.empty()) {
            return derived().template command<status>(std::forward<Func>(func), detail::verb<"SHUTDOWN">);
        }
        return derived().template command<status>(std::forward<Func>(func), detail::verb<"SHUTDOWN">, save_option);
    }

    // =============== Slave Commands ===============

    /**
     * @brief Configures replication
     *
     * @param host Master host
     * @param port Master port
     * @return status object with the result
     * @see https://redis.io/commands/slaveof
     */
    auto
    slaveof(const std::string &host, long long port) {
        return derived().template make_coro_command<status>(
            [this, host, port](auto &&callback) { this->slaveof(std::move(callback), host, port); });
    }

    /**
     * @brief Asynchronous version of slaveof
     *
     * @param func Callback function to handle the result
     * @param host Master host
     * @param port Master port
     * @return Reference to the derived class
     * @see https://redis.io/commands/slaveof
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<status> &&>, Derived &>
    slaveof(Func &&func, const std::string &host, long long port) {
        return derived().template command<status>(std::forward<Func>(func), detail::verb<"SLAVEOF">, host, port);
    }

    // =============== Slowlog Commands ===============

    /**
     * @brief Gets the length of the slowlog
     *
     * @return Number of entries in the slowlog
     * @see https://redis.io/commands/slowlog
     */
    auto
    slowlog_len() {
        return derived().template make_coro_command<long long>([this](auto &&callback) { this->slowlog_len(std::move(callback)); });
    }

    /**
     * @brief Asynchronous version of slowlog_len
     * @see https://redis.io/commands/slowlog
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<long long> &&>, Derived &>
    slowlog_len(Func &&func) {
        return derived().template command<long long>(std::forward<Func>(func), detail::verb<"SLOWLOG">, "LEN");
    }

    /**
     * @brief Resets the slowlog
     *
     * @return status object with the result
     * @see https://redis.io/commands/slowlog
     */
    auto
    slowlog_reset() {
        return derived().template make_coro_command<status>([this](auto &&callback) { this->slowlog_reset(std::move(callback)); });
    }

    /**
     * @brief Asynchronous version of slowlog_reset
     * @see https://redis.io/commands/slowlog
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<status> &&>, Derived &>
    slowlog_reset(Func &&func) {
        return derived().template command<status>(std::forward<Func>(func), detail::verb<"SLOWLOG">, "RESET");
    }

    // =============== Sync Commands ===============

    /**
     * @brief Synchronizes with a master
     *
     * @return status object with the result
     * @see https://redis.io/commands/sync
     */
    auto
    sync() {
        return derived().template make_coro_command<status>([this](auto &&callback) { this->sync(std::move(callback)); });
    }

    /**
     * @brief Asynchronous version of sync
     *
     * @param func Callback function to handle the result
     * @return Reference to the derived class
     * @see https://redis.io/commands/sync
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<status> &&>, Derived &>
    sync(Func &&func) {
        return derived().template command<status>(std::forward<Func>(func), detail::verb<"SYNC">);
    }

    /**
     * @brief Partially synchronizes with a master
     *
     * @param replication_id Replication ID
     * @param offset Replication offset
     * @return redis_awaiter yielding Reply<status>
     * @see https://redis.io/commands/psync
     */
    auto
    psync(const std::string &replication_id, long long offset) {
        return derived().template make_coro_command<status>(
            [this, replication_id, offset](auto &&callback) { this->psync(std::move(callback), replication_id, offset); });
    }

    /**
     * @brief Asynchronous version of psync
     * @see https://redis.io/commands/psync
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<status> &&>, Derived &>
    psync(Func &&func, const std::string &replication_id, long long offset) {
        return derived().template command<status>(std::forward<Func>(func), detail::verb<"PSYNC">, replication_id, offset);
    }

    // =============== Persistence Commands ===============

    /**
     * @brief Asynchronously rewrites the append-only file
     *
     * This command initiates an AOF rewrite operation in the background.
     * The Redis server will create a new AOF file while still serving clients.
     *
     * @return status object with the result
     * @see https://redis.io/commands/bgrewriteaof
     */
    auto
    bgrewriteaof() {
        return derived().template make_coro_command<status>([this](auto &&callback) { this->bgrewriteaof(std::move(callback)); });
    }

    /**
     * @brief Asynchronous version of bgrewriteaof
     *
     * @tparam Func Callback function type
     * @param func Callback function to handle the result
     * @return Reference to the derived class
     * @see https://redis.io/commands/bgrewriteaof
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<status> &&>, Derived &>
    bgrewriteaof(Func &&func) {
        return derived().template command<status>(std::forward<Func>(func), detail::verb<"BGREWRITEAOF">);
    }

    /**
     * @brief Asynchronously saves the dataset to disk
     *
     * This command initiates a background save operation to persist the current
     * Redis dataset to disk.
     *
     * @param schedule Whether to schedule the save operation
     * @return redis_awaiter yielding Reply<status>
     * @see https://redis.io/commands/bgsave
     */
    auto
    bgsave(bool schedule = false) {
        return derived().template make_coro_command<status>([this, schedule](auto &&callback) { this->bgsave(std::move(callback), schedule); });
    }

    /**
     * @brief Asynchronous version of bgsave
     *
     * @tparam Func Callback function type
     * @param func Callback function to handle the result
     * @param schedule Whether to schedule the save operation
     * @return Reference to the derived class
     * @see https://redis.io/commands/bgsave
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<status> &&>, Derived &>
    bgsave(Func &&func, bool schedule = false) {
        if (schedule) {
            return derived().template command<status>(std::forward<Func>(func), detail::verb<"BGSAVE">, "SCHEDULE");
        }
        return derived().template command<status>(std::forward<Func>(func), detail::verb<"BGSAVE">);
    }

    /**
     * @brief Synchronously saves the dataset to disk
     *
     * This command initiates a synchronous save operation to persist the current
     * Redis dataset to disk, blocking the server until the operation completes.
     *
     * @return redis_awaiter yielding Reply<status>
     * @see https://redis.io/commands/save
     */
    auto
    save() {
        return derived().template make_coro_command<status>([this](auto &&callback) { this->save(std::move(callback)); });
    }

    /**
     * @brief Asynchronous version of save
     *
     * @tparam Func Callback function type
     * @param func Callback function to handle the result
     * @return Reference to the derived class
     * @see https://redis.io/commands/save
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<status> &&>, Derived &>
    save(Func &&func) {
        return derived().template command<status>(std::forward<Func>(func), detail::verb<"SAVE">);
    }

    /**
     * @brief Gets the Unix timestamp of the last successful save to disk
     *
     * This command returns the Unix timestamp of the last successful save to disk.
     * It can be used to check the last time when the dataset was saved either
     * by an explicit command or by a background save.
     *
     * @return Unix timestamp of the last successful save
     * @see https://redis.io/commands/lastsave
     */
    auto
    lastsave() {
        return derived().template make_coro_command<long long>([this](auto &&callback) { this->lastsave(std::move(callback)); });
    }

    /**
     * @brief Asynchronous version of lastsave
     *
     * @param func Callback function to handle the result
     * @return Reference to the derived class
     * @see https://redis.io/commands/lastsave
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<long long> &&>, Derived &>
    lastsave(Func &&func) {
        return derived().template command<long long>(std::forward<Func>(func), detail::verb<"LASTSAVE">);
    }

    // =============== Database Commands ===============

    /**
     * @brief Gets the number of keys in the current database
     *
     * @return Number of keys in the current database
     * @see https://redis.io/commands/dbsize
     */
    auto
    dbsize() {
        return derived().template make_coro_command<long long>([this](auto &&callback) { this->dbsize(std::move(callback)); });
    }

    /**
     * @brief Asynchronous version of dbsize
     *
     * @param func Callback function to handle the result
     * @return Reference to the derived class
     * @see https://redis.io/commands/dbsize
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<long long> &&>, Derived &>
    dbsize(Func &&func) {
        return derived().template command<long long>(std::forward<Func>(func), detail::verb<"DBSIZE">);
    }

    /**
     * @brief Removes all keys from all databases
     *
     * This command removes all keys from all existing databases, not just the
     * currently selected one.
     *
     * @param async Whether to perform the operation asynchronously on the server side
     * @return redis_awaiter yielding Reply<status>
     * @see https://redis.io/commands/flushall
     */
    auto
    flushall(bool async = false) {
        return derived().template make_coro_command<status>([this, async](auto &&callback) { this->flushall(std::move(callback), async); });
    }

    /**
     * @brief Asynchronous version of flushall
     *
     * @tparam Func Callback function type
     * @param func Callback function to handle the result
     * @param async Whether to perform the operation asynchronously on the server side
     * @return Reference to the derived class
     * @see https://redis.io/commands/flushall
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<status> &&>, Derived &>
    flushall(Func &&func, bool async = false) {
        if (async) {
            return derived().template command<status>(std::forward<Func>(func), detail::verb<"FLUSHALL">, "ASYNC");
        }
        return derived().template command<status>(std::forward<Func>(func), detail::verb<"FLUSHALL">);
    }

    /**
     * @brief Removes all keys from the current database
     *
     * This command removes all keys from the currently selected database.
     *
     * @param async Whether to perform the operation asynchronously on the server side
     * @return redis_awaiter yielding Reply<status>
     * @see https://redis.io/commands/flushdb
     */
    auto
    flushdb(bool async = false) {
        return derived().template make_coro_command<status>([this, async](auto &&callback) { this->flushdb(std::move(callback), async); });
    }

    /**
     * @brief Asynchronous version of flushdb
     *
     * @tparam Func Callback function type
     * @param func Callback function to handle the result
     * @param async Whether to perform the operation asynchronously on the server side
     * @return Reference to the derived class
     * @see https://redis.io/commands/flushdb
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<status> &&>, Derived &>
    flushdb(Func &&func, bool async = false) {
        if (async) {
            return derived().template command<status>(std::forward<Func>(func), detail::verb<"FLUSHDB">, "ASYNC");
        }
        return derived().template command<status>(std::forward<Func>(func), detail::verb<"FLUSHDB">);
    }

    // =============== Server Information Commands ===============

    /**
     * @brief Gets raw server information and statistics as a qb::json string
     *
     * INFO returns a bulk text report. The qb::json result is a JSON string containing
     * that report, not a parsed object; parse its sections and fields explicitly if needed.
     *
     * @param section Optional section name to get specific information
     * @return Server information as a qb::json string
     * @see https://redis.io/commands/info
     */
    auto
    info(const std::string &section = "") {
        return derived().template make_coro_command<qb::json>([this, section](auto &&callback) { this->info(std::move(callback), section); });
    }

    /**
     * @brief Asynchronous version of info_json
     *
     * @param func Callback function to handle the result
     * @param section Optional section name to get specific information
     * @return Reference to the derived class
     * @see https://redis.io/commands/info
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<qb::json> &&>, Derived &>
    info(Func &&func, const std::string &section = "") {
        std::optional<std::string> param;
        if (!section.empty())
            param = section;

        return derived().template command<qb::json>(std::forward<Func>(func), detail::verb<"INFO">, param);
    }

    /**
     * @brief Gets the current server time
     *
     * This command returns the current server time as a pair of Unix timestamp
     * and the number of microseconds. This can be used for measuring performance
     * or for features that need high precision time measurements.
     *
     * @return Pair containing Unix timestamp and microseconds
     * @see https://redis.io/commands/time
     */
    auto
    time() {
        return derived().template make_coro_command<std::pair<long long, long long>>([this](auto &&callback) {
            this->time([cb = std::move(callback)](Reply<std::vector<std::string>> &&raw) mutable {
                Reply<std::pair<long long, long long>> r{raw.ok(), {}, std::move(raw.raw()), std::move(raw.error())};
                if (raw.ok() && raw.result().size() >= 2) {
                    // Use from_chars, not stoll: a malformed/proxied TIME
                    // reply must not throw out of the reply handler (which
                    // would propagate into the libev callback and terminate).
                    long long   sec = 0, usec = 0;
                    const auto &s0 = raw.result()[0];
                    const auto &s1 = raw.result()[1];
                    const auto  e0 = std::from_chars(s0.data(), s0.data() + s0.size(), sec);
                    const auto  e1 = std::from_chars(s1.data(), s1.data() + s1.size(), usec);
                    if (e0.ec == std::errc{} && e1.ec == std::errc{}) {
                        r.result() = {sec, usec};
                    } else {
                        r.ok()    = false;
                        r.error() = "Malformed TIME reply";
                    }
                }
                cb(std::move(r));
            });
        });
    }

    /**
     * @brief Asynchronous version of time
     *
     * @param func Callback function to handle the result
     * @return Reference to the derived class
     * @see https://redis.io/commands/time
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<std::vector<std::string>> &&>, Derived &>
    time(Func &&func) {
        return derived().template command<std::vector<std::string>>(std::forward<Func>(func), detail::verb<"TIME">);
    }

    /**
     * @brief Lists client connections as raw text boxed in qb::json
     *
     * CLIENT LIST returns a newline-delimited bulk text report. The qb::json result
     * is a JSON string, not a parsed array of client objects.
     *
     * @return qb::json string containing the raw client list
     * @see https://redis.io/commands/client-list
     */
    auto
    client_list() {
        return derived().template make_coro_command<qb::json>([this](auto &&callback) { this->client_list(std::move(callback)); });
    }

    /**
     * @brief Asynchronous version of client_list
     *
     * @param func Callback function to handle the result
     * @return Reference to the derived class
     * @see https://redis.io/commands/client-list
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<qb::json> &&>, Derived &>
    client_list(Func &&func) {
        return derived().template command<qb::json>(std::forward<Func>(func), detail::verb<"CLIENT">, "LIST");
    }

    // =============== Latency Commands ===============

    /**
     * @brief Gets information about the latest latency events
     *
     * This command returns information about the latest latency spikes
     * experienced by Redis as a JSON array of events.
     *
     * @return qb::json array of latency events
     * @see https://redis.io/commands/latency-latest
     */
    auto
    latency_latest() {
        return derived().template make_coro_command<qb::json>([this](auto &&callback) { this->latency_latest(std::move(callback)); });
    }

    /**
     * @brief Asynchronous version of latency_latest
     *
     * @param func Callback function to handle the result
     * @return Reference to the derived class
     * @see https://redis.io/commands/latency-latest
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<qb::json> &&>, Derived &>
    latency_latest(Func &&func) {
        return derived().template command<qb::json>(std::forward<Func>(func), detail::verb<"LATENCY">, "LATEST");
    }

    /**
     * @brief Gets latency history for an event
     *
     * Returns the latency history for a specific event as a JSON array.
     * Each entry represents a latency spike with its timestamp and duration.
     *
     * @param event The event name to get history for
     * @return qb::json array of latency history entries
     * @see https://redis.io/commands/latency-history
     */
    auto
    latency_history(const std::string &event) {
        return derived().template make_coro_command<qb::json>(
            [this, event](auto &&callback) { this->latency_history(std::move(callback), event); });
    }

    /**
     * @brief Asynchronous version of latency_history
     *
     * @param func Callback function to handle the result
     * @param event The event name to get history for
     * @return Reference to the derived class
     * @see https://redis.io/commands/latency-history
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<qb::json> &&>, Derived &>
    latency_history(Func &&func, const std::string &event) {
        return derived().template command<qb::json>(std::forward<Func>(func), detail::verb<"LATENCY">, "HISTORY", event);
    }

    /**
     * @brief Resets latency statistics
     *
     * @param event_name Optional specific event to reset (or all if empty)
     * @return Number of events reset
     * @see https://redis.io/commands/latency-reset
     */
    auto
    latency_reset(const std::string &event_name = "") {
        return derived().template make_coro_command<long long>(
            [this, event_name](auto &&callback) { this->latency_reset(std::move(callback), event_name); });
    }

    /**
     * @brief Asynchronous version of latency_reset
     *
     * @param func Callback function to handle the result
     * @param event_name Optional specific event to reset (or all if empty)
     * @return Reference to the derived class
     * @see https://redis.io/commands/latency-reset
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<long long> &&>, Derived &>
    latency_reset(Func &&func, const std::string &event_name = "") {
        if (event_name.empty()) {
            return derived().template command<long long>(std::forward<Func>(func), detail::verb<"LATENCY">, "RESET");
        } else {
            return derived().template command<long long>(std::forward<Func>(func), detail::verb<"LATENCY">, "RESET", event_name);
        }
    }

    /**
     * @brief Gets memory statistics as structured JSON
     *
     * This command returns detailed statistics about memory usage in Redis
     * as a structured JSON object.
     *
     * @return qb::json object with memory stats
     * @see https://redis.io/commands/memory-stats
     */
    auto
    memory_stats() {
        return derived().template make_coro_command<qb::json>([this](auto &&callback) { this->memory_stats(std::move(callback)); });
    }

    /**
     * @brief Asynchronous version of memory_stats
     *
     * @param func Callback function to handle the result
     * @return Reference to the derived class
     * @see https://redis.io/commands/memory-stats
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<qb::json> &&>, Derived &>
    memory_stats(Func &&func) {
        return derived().template command<qb::json>(std::forward<Func>(func), detail::verb<"MEMORY">, "STATS");
    }

    /**
     * @brief Gets slowlog entries as structured JSON
     *
     * This command returns the slow log entries with proper typing
     * and structure as a JSON array.
     *
     * @param count Number of entries to retrieve
     * @return qb::json array of slowlog entries
     * @see https://redis.io/commands/slowlog-get
     */
    auto
    slowlog_get(long long count = 10) {
        return derived().template make_coro_command<qb::json>(
            [this, count](auto &&callback) { this->slowlog_get(std::move(callback), count); });
    }

    /**
     * @brief Asynchronous version of slowlog_get
     *
     * @param func Callback function to handle the result
     * @param count Number of entries to retrieve
     * @return Reference to the derived class
     * @see https://redis.io/commands/slowlog-get
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<qb::json> &&>, Derived &>
    slowlog_get(Func &&func, long long count = 10) {
        return derived().template command<qb::json>(std::forward<Func>(func), detail::verb<"SLOWLOG">, "GET", count);
    }

    /**
     * @brief Gets information about client tracking as JSON
     *
     * This command returns detailed information about the client tracking system
     * as a structured JSON object.
     *
     * @return qb::json object with client tracking information
     * @see https://redis.io/commands/client-tracking-info
     */
    auto
    client_tracking_info() {
        return derived().template make_coro_command<qb::json>([this](auto &&callback) { this->client_tracking_info(std::move(callback)); });
    }

    /**
     * @brief Asynchronous version of client_tracking_info
     *
     * @param func Callback function to handle the result
     * @return Reference to the derived class
     * @see https://redis.io/commands/client-tracking-info
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<qb::json> &&>, Derived &>
    client_tracking_info(Func &&func) {
        return derived().template command<qb::json>(std::forward<Func>(func), detail::verb<"CLIENT">, "TRACKINGINFO");
    }

    // =============== Additional Server Commands ===============

    /**
     * @brief Gets documentation for Redis commands as JSON (coroutine awaitable)
     *
     * @param command_names Optional list of command names (all commands if empty)
     * @return redis_awaiter yielding Reply<qb::json>
     * @see https://redis.io/commands/command-docs
     */
    auto
    command_docs(const std::vector<std::string> &command_names = {}) {
        return derived().template make_coro_command<qb::json>(
            [this, command_names](auto &&callback) { this->command_docs(std::move(callback), command_names); });
    }
    /**
     * @brief Asynchronous version of command_docs
     * @see https://redis.io/commands/command-docs
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<qb::json> &&>, Derived &>
    command_docs(Func &&func, const std::vector<std::string> &command_names = {}) {
        return derived().template command<qb::json>(std::forward<Func>(func), detail::verb<"COMMAND">, "DOCS", command_names);
    }

    /**
     * @brief Gets the keys and access flags from a command (coroutine awaitable)
     *
     * @param command_name Command to inspect
     * @param args Command arguments
     * @return redis_awaiter yielding Reply<qb::json>
     * @see https://redis.io/commands/command-getkeysandflags
     */
    auto
    command_getkeysandflags(const std::string &command_name, const std::vector<std::string> &args) {
        return derived().template make_coro_command<qb::json>(
            [this, command_name, args](auto &&callback) { this->command_getkeysandflags(std::move(callback), command_name, args); });
    }
    /**
     * @brief Asynchronous version of command_getkeysandflags
     * @see https://redis.io/commands/command-getkeysandflags
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<qb::json> &&>, Derived &>
    command_getkeysandflags(Func &&func, const std::string &command_name, const std::vector<std::string> &args) {
        return derived().template command<qb::json>(std::forward<Func>(func), detail::verb<"COMMAND">, "GETKEYSANDFLAGS", command_name, args);
    }

    /**
     * @brief Gets the list of command names, optionally filtered (coroutine awaitable)
     *
     * @param filter Optional filter tokens (e.g. MODULE, ACLCAT, PATTERN)
     * @return redis_awaiter yielding Reply<std::vector<std::string>>
     * @see https://redis.io/commands/command-list
     */
    auto
    command_list(const std::vector<std::string> &filter = {}) {
        return derived().template make_coro_command<std::vector<std::string>>(
            [this, filter](auto &&callback) { this->command_list(std::move(callback), filter); });
    }
    /**
     * @brief Asynchronous version of command_list
     * @see https://redis.io/commands/command-list
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<std::vector<std::string>> &&>, Derived &>
    command_list(Func &&func, const std::vector<std::string> &filter = {}) {
        return derived().template command<std::vector<std::string>>(std::forward<Func>(func), detail::verb<"COMMAND">, "LIST", filter);
    }

    /**
     * @brief Starts a coordinated failover to a replica (coroutine awaitable)
     *
     * @param options Optional failover modifiers (e.g. TO host port, FORCE, ABORT, TIMEOUT ms)
     * @return redis_awaiter yielding Reply<status>
     * @see https://redis.io/commands/failover
     */
    auto
    failover(const std::vector<std::string> &options = {}) {
        return derived().template make_coro_command<status>([this, options](auto &&callback) { this->failover(std::move(callback), options); });
    }
    /**
     * @brief Asynchronous version of failover
     * @see https://redis.io/commands/failover
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<status> &&>, Derived &>
    failover(Func &&func, const std::vector<std::string> &options = {}) {
        return derived().template command<status>(std::forward<Func>(func), detail::verb<"FAILOVER">, options);
    }

    /**
     * @brief Gets a human-readable latency analysis report (coroutine awaitable)
     *
     * @return redis_awaiter yielding Reply<std::string>
     * @see https://redis.io/commands/latency-doctor
     */
    auto
    latency_doctor() {
        return derived().template make_coro_command<std::string>([this](auto &&callback) { this->latency_doctor(std::move(callback)); });
    }
    /**
     * @brief Asynchronous version of latency_doctor
     * @see https://redis.io/commands/latency-doctor
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<std::string> &&>, Derived &>
    latency_doctor(Func &&func) {
        return derived().template command<std::string>(std::forward<Func>(func), detail::verb<"LATENCY">, "DOCTOR");
    }

    /**
     * @brief Gets an ASCII-art latency graph for an event (coroutine awaitable)
     *
     * @param event The event name to graph
     * @return redis_awaiter yielding Reply<std::string>
     * @see https://redis.io/commands/latency-graph
     */
    auto
    latency_graph(const std::string &event) {
        return derived().template make_coro_command<std::string>(
            [this, event](auto &&callback) { this->latency_graph(std::move(callback), event); });
    }
    /**
     * @brief Asynchronous version of latency_graph
     * @see https://redis.io/commands/latency-graph
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<std::string> &&>, Derived &>
    latency_graph(Func &&func, const std::string &event) {
        return derived().template command<std::string>(std::forward<Func>(func), detail::verb<"LATENCY">, "GRAPH", event);
    }

    /**
     * @brief Gets per-command latency histograms as JSON (coroutine awaitable)
     *
     * @param commands Optional list of command names (all commands if empty)
     * @return redis_awaiter yielding Reply<qb::json>
     * @see https://redis.io/commands/latency-histogram
     */
    auto
    latency_histogram(const std::vector<std::string> &commands = {}) {
        return derived().template make_coro_command<qb::json>(
            [this, commands](auto &&callback) { this->latency_histogram(std::move(callback), commands); });
    }
    /**
     * @brief Asynchronous version of latency_histogram
     * @see https://redis.io/commands/latency-histogram
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<qb::json> &&>, Derived &>
    latency_histogram(Func &&func, const std::vector<std::string> &commands = {}) {
        return derived().template command<qb::json>(std::forward<Func>(func), detail::verb<"LATENCY">, "HISTOGRAM", commands);
    }

    /**
     * @brief Controls keys caching for the next command when tracking is on (coroutine awaitable)
     *
     * @param yes Whether the next read should be cached (YES) or not (NO)
     * @return redis_awaiter yielding Reply<status>
     * @see https://redis.io/commands/client-caching
     */
    auto
    client_caching(bool yes) {
        return derived().template make_coro_command<status>([this, yes](auto &&callback) { this->client_caching(std::move(callback), yes); });
    }
    /**
     * @brief Asynchronous version of client_caching
     * @see https://redis.io/commands/client-caching
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<status> &&>, Derived &>
    client_caching(Func &&func, bool yes) {
        return derived().template command<status>(std::forward<Func>(func), detail::verb<"CLIENT">, "CACHING", yes ? "YES" : "NO");
    }

    /**
     * @brief Gets the client ID this connection redirects tracking notifications to (coroutine awaitable)
     *
     * @return redis_awaiter yielding Reply<long long>
     * @see https://redis.io/commands/client-getredir
     */
    auto
    client_getredir() {
        return derived().template make_coro_command<long long>([this](auto &&callback) { this->client_getredir(std::move(callback)); });
    }
    /**
     * @brief Asynchronous version of client_getredir
     * @see https://redis.io/commands/client-getredir
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<long long> &&>, Derived &>
    client_getredir(Func &&func) {
        return derived().template command<long long>(std::forward<Func>(func), detail::verb<"CLIENT">, "GETREDIR");
    }

    /**
     * @brief Gets information about the current connection (coroutine awaitable)
     *
     * @return redis_awaiter yielding Reply<std::string>
     * @see https://redis.io/commands/client-info
     */
    auto
    client_info() {
        return derived().template make_coro_command<std::string>([this](auto &&callback) { this->client_info(std::move(callback)); });
    }
    /**
     * @brief Asynchronous version of client_info
     * @see https://redis.io/commands/client-info
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<std::string> &&>, Derived &>
    client_info(Func &&func) {
        return derived().template command<std::string>(std::forward<Func>(func), detail::verb<"CLIENT">, "INFO");
    }

    /**
     * @brief Enables or disables eviction for the current client (coroutine awaitable)
     *
     * @param on Whether to turn no-evict mode ON or OFF
     * @return redis_awaiter yielding Reply<status>
     * @see https://redis.io/commands/client-no-evict
     */
    auto
    client_no_evict(bool on) {
        return derived().template make_coro_command<status>([this, on](auto &&callback) { this->client_no_evict(std::move(callback), on); });
    }
    /**
     * @brief Asynchronous version of client_no_evict
     * @see https://redis.io/commands/client-no-evict
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<status> &&>, Derived &>
    client_no_evict(Func &&func, bool on) {
        return derived().template command<status>(std::forward<Func>(func), detail::verb<"CLIENT">, "NO-EVICT", on ? "ON" : "OFF");
    }

    /**
     * @brief Controls whether commands update the last-access time (coroutine awaitable)
     *
     * @param on Whether to turn no-touch mode ON or OFF
     * @return redis_awaiter yielding Reply<status>
     * @see https://redis.io/commands/client-no-touch
     */
    auto
    client_no_touch(bool on) {
        return derived().template make_coro_command<status>([this, on](auto &&callback) { this->client_no_touch(std::move(callback), on); });
    }
    /**
     * @brief Asynchronous version of client_no_touch
     * @see https://redis.io/commands/client-no-touch
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<status> &&>, Derived &>
    client_no_touch(Func &&func, bool on) {
        return derived().template command<status>(std::forward<Func>(func), detail::verb<"CLIENT">, "NO-TOUCH", on ? "ON" : "OFF");
    }

    /**
     * @brief Controls whether the server replies to commands (coroutine awaitable)
     *
     * @param mode Reply mode; "ON" awaits a server reply, while "OFF" and
     *             "SKIP" fail locally because Redis sends no reply for them.
     * @return redis_awaiter yielding Reply<status>
     * @see https://redis.io/commands/client-reply
     */
    auto
    client_reply(const std::string &mode) {
        return derived().template make_coro_command<status>([this, mode](auto &&callback) { this->client_reply(std::move(callback), mode); });
    }
    /**
     * @brief Asynchronous version of client_reply
     * @see https://redis.io/commands/client-reply
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<status> &&>, Derived &>
    client_reply(Func &&func, const std::string &mode) {
        // Redis omits even the OFF/SKIP command's own reply. A Reply<status>
        // cannot represent local acceptance as a server acknowledgement.
        auto matches = [&mode](const char *word) {
            for (size_t i = 0; i < mode.size(); ++i) {
                if (word[i] == '\0')
                    return false;
                char c = mode[i];
                if (c >= 'a' && c <= 'z')
                    c = static_cast<char>(c - ('a' - 'A'));
                if (c != word[i])
                    return false;
            }
            return word[mode.size()] == '\0';
        };
        if (matches("OFF") || matches("SKIP")) {
            std::forward<Func>(func)(Reply<status>{false, {}, nullptr, "CLIENT REPLY OFF/SKIP has no reply in the typed command API"});
            return derived();
        }
        return derived().template command<status>(std::forward<Func>(func), detail::verb<"CLIENT">, "REPLY", mode);
    }

    /**
     * @brief Sets a client attribute reported by CLIENT INFO/LIST (coroutine awaitable)
     *
     * @param attr Attribute name ("LIB-NAME" or "LIB-VER")
     * @param value Attribute value
     * @return redis_awaiter yielding Reply<status>
     * @see https://redis.io/commands/client-setinfo
     */
    auto
    client_setinfo(const std::string &attr, const std::string &value) {
        return derived().template make_coro_command<status>(
            [this, attr, value](auto &&callback) { this->client_setinfo(std::move(callback), attr, value); });
    }
    /**
     * @brief Asynchronous version of client_setinfo
     * @see https://redis.io/commands/client-setinfo
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<status> &&>, Derived &>
    client_setinfo(Func &&func, const std::string &attr, const std::string &value) {
        return derived().template command<status>(std::forward<Func>(func), detail::verb<"CLIENT">, "SETINFO", attr, value);
    }

    /**
     * @brief Resumes command processing for clients paused by CLIENT PAUSE (coroutine awaitable)
     *
     * @return redis_awaiter yielding Reply<status>
     * @see https://redis.io/commands/client-unpause
     */
    auto
    client_unpause() {
        return derived().template make_coro_command<status>([this](auto &&callback) { this->client_unpause(std::move(callback)); });
    }
    /**
     * @brief Asynchronous version of client_unpause
     * @see https://redis.io/commands/client-unpause
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<status> &&>, Derived &>
    client_unpause(Func &&func) {
        return derived().template command<status>(std::forward<Func>(func), detail::verb<"CLIENT">, "UNPAUSE");
    }
};

} // namespace qb::redis

#endif // QBM_REDIS_SERVER_COMMANDS_H
