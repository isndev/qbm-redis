/**
 * @file qbm/redis/chained_queue.h
 * @brief A queue whose move asks for no memory, on every standard library.
 *
 * @author qb - C++ Actor Framework
 * @copyright Copyright (c) 2011-2026 qb - isndev (cpp.actor)
 * Licensed under the Apache License, Version 2.0 (http://www.apache.org/licenses/LICENSE-2.0)
 * @ingroup Redis
 */
#ifndef QBM_REDIS_CHAINED_QUEUE_H
#define QBM_REDIS_CHAINED_QUEUE_H

#include <cstddef>
#include <memory>
#include <utility>

namespace qb::redis::detail {

/**
 * @class chained_queue
 * @brief A queue of nodes: a push asks for the memory of its entry, and nothing else asks for any.
 * @details What a client holds while it is not ready is set apart when it goes down, then failed, entry by entry. Making or
 *          moving a `std::deque` allocates on some standard libraries, and where nobody is left to be told that it was
 *          refused, neither the entries nor whoever waits for them would be (Huly QB-1284).
 */
template <typename T>
class chained_queue {
    struct node {
        T                     value{};
        std::unique_ptr<node> next;
    };
    std::unique_ptr<node> _first;
    node                 *_last = nullptr;
    std::size_t           _size = 0;

public:
    chained_queue() noexcept = default;
    chained_queue(chained_queue &&other) noexcept
        : _first(std::move(other._first))
        , _last(std::exchange(other._last, nullptr))
        , _size(std::exchange(other._size, 0)) {}
    chained_queue(chained_queue const &)            = delete;
    chained_queue &operator=(chained_queue const &) = delete;
    chained_queue &operator=(chained_queue &&)      = delete;
    ~chained_queue() {
        while (_first)
            pop_front(); // one by one: a node that ended the next would do so as deep as the queue is long
    }

    [[nodiscard]] bool
    empty() const noexcept {
        return !_first;
    }
    [[nodiscard]] std::size_t
    size() const noexcept {
        return _size;
    }
    [[nodiscard]] T &
    front() noexcept {
        return _first->value;
    }

    /// An entry more, at the end, for the caller to fill.
    T &
    emplace_back() {
        auto  added = std::make_unique<node>();
        auto &place = _last ? _last->next : _first;
        _last       = added.get();
        place       = std::move(added);
        ++_size;
        return _last->value;
    }

    /// The first entry, off the queue before it ends: its end may run what reads the queue.
    void
    pop_front() noexcept {
        const auto gone = std::move(_first);
        _first          = std::move(gone->next);
        if (!_first)
            _last = nullptr;
        --_size;
    }

    /// Whether `is_one(entry)` holds for an entry.
    template <typename Pred>
    [[nodiscard]] bool
    any_of(Pred &&is_one) const {
        for (auto const *at = _first.get(); at; at = at->next.get())
            if (is_one(at->value))
                return true;
        return false;
    }
};

} // namespace qb::redis::detail

#endif // QBM_REDIS_CHAINED_QUEUE_H
