/**
 * @file qbm/redis/commands/subscription_commands.h
 * @brief Redis Pub/Sub subscription command mixin.
 *
 * Defines the `subscription_commands` CRTP mixin, which adds the Redis Pub/Sub
 * subscription verbs (`SUBSCRIBE`/`UNSUBSCRIBE` and their pattern-based
 * `PSUBSCRIBE`/`PUNSUBSCRIBE` counterparts) to a derived Redis client. Each
 * verb is exposed in both a coroutine-awaitable form and a callback-based
 * asynchronous form, accepting either a single channel/pattern or a vector of
 * them.
 *
 * @author qb - C++ Actor Framework
 * @copyright Copyright (c) 2011-2026 qb - isndev (cpp.actor)
 * Licensed under the Apache License, Version 2.0 (http://www.apache.org/licenses/LICENSE-2.0)
 * @ingroup Redis
 */
#ifndef QBM_REDIS_SUBSCRIPTION_COMMANDS_H
#define QBM_REDIS_SUBSCRIPTION_COMMANDS_H
#include "../reply.h"

namespace qb::redis {

/**
 * @class subscription_commands
 * @brief Provides Redis subscription command implementations.
 *
 * This class implements Redis Pub/Sub subscription commands, allowing
 * applications to subscribe to channels and receive published messages.
 * Each command has both coroutine and asynchronous versions.
 *
 * Redis Pub/Sub is a messaging paradigm where senders (publishers) send messages to
 * specific channels without knowledge of which receivers (subscribers) will receive
 * them. Subscribers express interest in specific channels or patterns of channels and
 * receive only messages that are of interest.
 *
 * This class supports both exact channel matching and pattern-based subscriptions.
 *
 * @tparam Derived The derived class type (CRTP pattern)
 */
template <typename Derived>
class subscription_commands {
private:
    constexpr Derived &
    derived() {
        return static_cast<Derived &>(*this);
    }

public:
    // =============== Channel Subscription Commands ===============

    /**
     * @brief Subscribes to one or more channels (coroutine awaitable)
     *
     * This command subscribes the client to the specified channels. Once the client
     * enters the subscribed state, it can no longer issue any other commands except
     * additional subscription commands.
     *
     * @param channel Channel name to subscribe to
     * @return redis_awaiter yielding Reply<qb::redis::subscription>
     * @see https://redis.io/commands/subscribe
     */
    auto
    subscribe(const std::string &channel) {
        return derived().template make_coro_command<qb::redis::subscription>(
            [self = detail::awaited_on(this), channel = channel](auto &&callback) { self->subscribe(std::move(callback), channel); });
    }

    /**
     * @brief Asynchronous version of subscribe
     *
     * @tparam Func Callback function type
     * @param func Callback function to handle the result
     * @param channel Channel name to subscribe to
     * @return Reference to the derived class for chaining
     * @see https://redis.io/commands/subscribe
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<qb::redis::subscription> &&>, Derived &>
    subscribe(Func &&func, const std::string &channel) {
        if (channel.empty()) {
            Reply<qb::redis::subscription> reply;
            reply.ok()    = false;
            reply.error() = "Channel name cannot be empty";
            func(std::move(reply));
            return derived();
        }
        return derived().pubsub_command(std::forward<Func>(func), "SUBSCRIBE", false, subscription_kind::channel,
                                        std::vector<std::string>{channel});
    }

    /**
     * @brief Subscribes to multiple channels (coroutine awaitable)
     *
     * This version allows subscribing to multiple channels at once.
     *
     * @param channels Vector of channel names to subscribe to
     * @return redis_awaiter yielding Reply<qb::redis::subscription>
     * @see https://redis.io/commands/subscribe
     */
    auto
    subscribe(const std::vector<std::string> &channels) {
        return derived().template make_coro_command<qb::redis::subscription>(
            [self = detail::awaited_on(this), channels = channels](auto &&callback) { self->subscribe(std::move(callback), channels); });
    }

    /**
     * @brief Asynchronous version of subscribe for multiple channels
     *
     * @tparam Func Callback function type
     * @param func Callback function to handle the result
     * @param channels Vector of channel names to subscribe to
     * @return Reference to the derived class for chaining
     * @see https://redis.io/commands/subscribe
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<qb::redis::subscription> &&>, Derived &>
    subscribe(Func &&func, const std::vector<std::string> &channels) {
        if (channels.empty()) {
            Reply<qb::redis::subscription> reply;
            reply.ok()    = false;
            reply.error() = "Channel list cannot be empty";
            func(std::move(reply));
            return derived();
        }
        return derived().pubsub_command(std::forward<Func>(func), "SUBSCRIBE", false, subscription_kind::channel, channels);
    }

    /**
     * @brief Unsubscribes from one or more channels (coroutine awaitable)
     *
     * This command unsubscribes the client from the given channels, or from all
     * channels if none is given.
     *
     * @param channel Channel name to unsubscribe from (empty string to unsubscribe from
     * all)
     * @return redis_awaiter yielding Reply<qb::redis::subscription>
     * @see https://redis.io/commands/unsubscribe
     */
    auto
    unsubscribe(const std::string &channel = "") {
        return derived().template make_coro_command<qb::redis::subscription>(
            [self = detail::awaited_on(this), channel = channel](auto &&callback) { self->unsubscribe(std::move(callback), channel); });
    }

    /**
     * @brief Asynchronous version of unsubscribe
     *
     * @tparam Func Callback function type
     * @param func Callback function to handle the result
     * @param channel Channel name to unsubscribe from (empty string to unsubscribe from
     * all)
     * @return Reference to the derived class for chaining
     * @see https://redis.io/commands/unsubscribe
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<qb::redis::subscription> &&>, Derived &>
    unsubscribe(Func &&func, const std::string &channel = "") {
        if (channel.empty()) {
            return derived().pubsub_command(std::forward<Func>(func), "UNSUBSCRIBE", true, subscription_kind::channel,
                                            std::vector<std::string>{});
        }
        return derived().pubsub_command(std::forward<Func>(func), "UNSUBSCRIBE", true, subscription_kind::channel,
                                        std::vector<std::string>{channel});
    }

    /**
     * @brief Unsubscribes from multiple channels (coroutine awaitable)
     *
     * @param channels Vector of channel names to unsubscribe from
     * @return redis_awaiter yielding Reply<qb::redis::subscription>
     * @see https://redis.io/commands/unsubscribe
     */
    auto
    unsubscribe(const std::vector<std::string> &channels) {
        return derived().template make_coro_command<qb::redis::subscription>(
            [self = detail::awaited_on(this), channels = channels](auto &&callback) { self->unsubscribe(std::move(callback), channels); });
    }

    /**
     * @brief Asynchronous version of unsubscribe for multiple channels
     *
     * @tparam Func Callback function type
     * @param func Callback function to handle the result
     * @param channels Vector of channel names to unsubscribe from
     * @return Reference to the derived class for chaining
     * @see https://redis.io/commands/unsubscribe
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<qb::redis::subscription> &&>, Derived &>
    unsubscribe(Func &&func, const std::vector<std::string> &channels) {
        return derived().pubsub_command(std::forward<Func>(func), "UNSUBSCRIBE", true, subscription_kind::channel, channels);
    }

    // =============== Pattern Subscription Commands ===============

    /**
     * @brief Subscribes to channels matching the given pattern (coroutine awaitable)
     *
     * This command subscribes the client to channels matching the given patterns.
     * Supported glob-style patterns:
     * - h?llo subscribes to hello, hallo, hxllo, etc.
     * - h*llo subscribes to hllo, heeeello, etc.
     * - h[ae]llo subscribes to hello and hallo, but not hillo
     *
     * @param pattern Pattern to match channel names against
     * @return redis_awaiter yielding Reply<qb::redis::subscription>
     * @see https://redis.io/commands/psubscribe
     */
    auto
    psubscribe(const std::string &pattern) {
        return derived().template make_coro_command<qb::redis::subscription>(
            [self = detail::awaited_on(this), pattern = pattern](auto &&callback) { self->psubscribe(std::move(callback), pattern); });
    }

    /**
     * @brief Asynchronous version of psubscribe
     *
     * @tparam Func Callback function type
     * @param func Callback function to handle the result
     * @param pattern Pattern to match channel names against
     * @return Reference to the derived class for chaining
     * @see https://redis.io/commands/psubscribe
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<qb::redis::subscription> &&>, Derived &>
    psubscribe(Func &&func, const std::string &pattern) {
        if (pattern.empty()) {
            Reply<qb::redis::subscription> reply;
            reply.ok()    = false;
            reply.error() = "Pattern cannot be empty";
            func(std::move(reply));
            return derived();
        }
        return derived().pubsub_command(std::forward<Func>(func), "PSUBSCRIBE", false, subscription_kind::pattern,
                                        std::vector<std::string>{pattern});
    }

    /**
     * @brief Subscribes to multiple patterns (coroutine awaitable)
     *
     * @param patterns Vector of patterns to match channel names against
     * @return redis_awaiter yielding Reply<qb::redis::subscription>
     * @see https://redis.io/commands/psubscribe
     */
    auto
    psubscribe(const std::vector<std::string> &patterns) {
        return derived().template make_coro_command<qb::redis::subscription>(
            [self = detail::awaited_on(this), patterns = patterns](auto &&callback) { self->psubscribe(std::move(callback), patterns); });
    }

    /**
     * @brief Asynchronous version of psubscribe for multiple patterns
     *
     * @tparam Func Callback function type
     * @param func Callback function to handle the result
     * @param patterns Vector of patterns to match channel names against
     * @return Reference to the derived class for chaining
     * @see https://redis.io/commands/psubscribe
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<qb::redis::subscription> &&>, Derived &>
    psubscribe(Func &&func, const std::vector<std::string> &patterns) {
        if (patterns.empty()) {
            Reply<qb::redis::subscription> reply;
            reply.ok()    = false;
            reply.error() = "Pattern list cannot be empty";
            func(std::move(reply));
            return derived();
        }
        return derived().pubsub_command(std::forward<Func>(func), "PSUBSCRIBE", false, subscription_kind::pattern, patterns);
    }

    /**
     * @brief Unsubscribes from channels matching the given pattern (coroutine awaitable)
     *
     * This command unsubscribes the client from the given patterns, or from all
     * patterns if none is given.
     *
     * @param pattern Pattern to stop matching channel names against (empty string to
     * unsubscribe from all patterns)
     * @return redis_awaiter yielding Reply<qb::redis::subscription>
     * @see https://redis.io/commands/punsubscribe
     */
    auto
    punsubscribe(const std::string &pattern = "") {
        return derived().template make_coro_command<qb::redis::subscription>(
            [self = detail::awaited_on(this), pattern = pattern](auto &&callback) { self->punsubscribe(std::move(callback), pattern); });
    }

    /**
     * @brief Asynchronous version of punsubscribe
     *
     * @tparam Func Callback function type
     * @param func Callback function to handle the result
     * @param pattern Pattern to stop matching channel names against (empty string to
     * unsubscribe from all patterns)
     * @return Reference to the derived class for chaining
     * @see https://redis.io/commands/punsubscribe
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<qb::redis::subscription> &&>, Derived &>
    punsubscribe(Func &&func, const std::string &pattern = "") {
        if (pattern.empty()) {
            return derived().pubsub_command(std::forward<Func>(func), "PUNSUBSCRIBE", true, subscription_kind::pattern,
                                            std::vector<std::string>{});
        }
        return derived().pubsub_command(std::forward<Func>(func), "PUNSUBSCRIBE", true, subscription_kind::pattern,
                                        std::vector<std::string>{pattern});
    }

    /**
     * @brief Unsubscribes from multiple patterns (coroutine awaitable)
     *
     * @param patterns Vector of patterns to stop matching channel names against
     * @return redis_awaiter yielding Reply<qb::redis::subscription>
     * @see https://redis.io/commands/punsubscribe
     */
    auto
    punsubscribe(const std::vector<std::string> &patterns) {
        return derived().template make_coro_command<qb::redis::subscription>(
            [self = detail::awaited_on(this), patterns = patterns](auto &&callback) { self->punsubscribe(std::move(callback), patterns); });
    }

    /**
     * @brief Asynchronous version of punsubscribe for multiple patterns
     *
     * @tparam Func Callback function type
     * @param func Callback function to handle the result
     * @param patterns Vector of patterns to stop matching channel names against
     * @return Reference to the derived class for chaining
     * @see https://redis.io/commands/punsubscribe
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<qb::redis::subscription> &&>, Derived &>
    punsubscribe(Func &&func, const std::vector<std::string> &patterns) {
        return derived().pubsub_command(std::forward<Func>(func), "PUNSUBSCRIBE", true, subscription_kind::pattern, patterns);
    }

    // =============== Sharded Channel Subscription Commands (Redis 7+) ===============

    /**
     * @brief Subscribes to a shard channel (coroutine awaitable)
     *
     * Sharded pub/sub: a shard channel lives on the node that owns its hash slot, and a message published
     * there with SPUBLISH reaches its SSUBSCRIBE subscribers as an `smessage`, delivered like any message.
     * On a standalone server it works as SUBSCRIBE does; on a cluster the client follows no redirect, so
     * connect the consumer to the node that owns the channel's slot.
     *
     * @param channel Shard channel name to subscribe to
     * @return redis_awaiter yielding Reply<qb::redis::subscription>
     * @see https://redis.io/commands/ssubscribe
     */
    auto
    ssubscribe(const std::string &channel) {
        return derived().template make_coro_command<qb::redis::subscription>(
            [self = detail::awaited_on(this), channel = channel](auto &&callback) { self->ssubscribe(std::move(callback), channel); });
    }

    /**
     * @brief Asynchronous version of ssubscribe
     * @see https://redis.io/commands/ssubscribe
     */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<qb::redis::subscription> &&>, Derived &>
    ssubscribe(Func &&func, const std::string &channel) {
        if (channel.empty()) {
            Reply<qb::redis::subscription> reply;
            reply.ok()    = false;
            reply.error() = "Channel name cannot be empty";
            func(std::move(reply));
            return derived();
        }
        return derived().pubsub_command(std::forward<Func>(func), "SSUBSCRIBE", false, subscription_kind::shard,
                                        std::vector<std::string>{channel});
    }

    /**
     * @brief Subscribes to several shard channels (coroutine awaitable); on a cluster they must share a slot
     * @see https://redis.io/commands/ssubscribe
     */
    auto
    ssubscribe(const std::vector<std::string> &channels) {
        return derived().template make_coro_command<qb::redis::subscription>(
            [self = detail::awaited_on(this), channels = channels](auto &&callback) { self->ssubscribe(std::move(callback), channels); });
    }

    /** @brief Asynchronous version of ssubscribe for several shard channels */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<qb::redis::subscription> &&>, Derived &>
    ssubscribe(Func &&func, const std::vector<std::string> &channels) {
        if (channels.empty()) {
            Reply<qb::redis::subscription> reply;
            reply.ok()    = false;
            reply.error() = "Channel list cannot be empty";
            func(std::move(reply));
            return derived();
        }
        return derived().pubsub_command(std::forward<Func>(func), "SSUBSCRIBE", false, subscription_kind::shard, channels);
    }

    /**
     * @brief Unsubscribes from a shard channel, or from every shard channel when none is given (coroutine awaitable)
     * @see https://redis.io/commands/sunsubscribe
     */
    auto
    sunsubscribe(const std::string &channel = "") {
        return derived().template make_coro_command<qb::redis::subscription>(
            [self = detail::awaited_on(this), channel = channel](auto &&callback) { self->sunsubscribe(std::move(callback), channel); });
    }

    /** @brief Asynchronous version of sunsubscribe */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<qb::redis::subscription> &&>, Derived &>
    sunsubscribe(Func &&func, const std::string &channel = "") {
        if (channel.empty())
            return derived().pubsub_command(std::forward<Func>(func), "SUNSUBSCRIBE", true, subscription_kind::shard,
                                            std::vector<std::string>{});
        return derived().pubsub_command(std::forward<Func>(func), "SUNSUBSCRIBE", true, subscription_kind::shard,
                                        std::vector<std::string>{channel});
    }

    /** @brief Unsubscribes from several shard channels (coroutine awaitable) */
    auto
    sunsubscribe(const std::vector<std::string> &channels) {
        return derived().template make_coro_command<qb::redis::subscription>(
            [self = detail::awaited_on(this), channels = channels](auto &&callback) { self->sunsubscribe(std::move(callback), channels); });
    }

    /** @brief Asynchronous version of sunsubscribe for several shard channels */
    template <typename Func>
    std::enable_if_t<std::is_invocable_v<Func, Reply<qb::redis::subscription> &&>, Derived &>
    sunsubscribe(Func &&func, const std::vector<std::string> &channels) {
        return derived().pubsub_command(std::forward<Func>(func), "SUNSUBSCRIBE", true, subscription_kind::shard, channels);
    }
};

} // namespace qb::redis

#endif // QBM_REDIS_SUBSCRIPTION_COMMANDS_H
