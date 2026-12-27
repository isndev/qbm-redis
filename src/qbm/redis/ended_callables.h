/**
 * @file qbm/redis/ended_callables.h
 * @brief The callables a client was given that end while the client is reading: the loop ends them once that read is over.
 *
 * @author qb - C++ Actor Framework
 * @copyright Copyright (c) 2011-2026 qb - isndev (cpp.actor)
 * Licensed under the Apache License, Version 2.0 (http://www.apache.org/licenses/LICENSE-2.0)
 * @ingroup Redis
 */
#ifndef QBM_REDIS_ENDED_CALLABLES_H
#define QBM_REDIS_ENDED_CALLABLES_H

#include <memory>
#include <type_traits>
#include <utility>
#include <qb/io/async/listener.h>

namespace qb::redis::detail {

/// Whether the end of a kept callable releases nothing of the application's: known for a type that does nothing as it ends
/// -- no capture, or `this`, pointers, integers --, for a function given by its name, and for the module's own that say so.
template <typename F>
inline constexpr bool ends_quietly_v = std::is_trivially_destructible_v<F>;

/// A callable in the node that kept it, which the list below links: called for the last time, not ended yet.
class ended_callable {
    friend class ended_callables;
    ended_callable *_next = nullptr;

    /// Ends it, node and all.
    virtual void let_go_() noexcept = 0;

protected:
    ended_callable()  = default;
    ~ended_callable() = default;
};

/// The same for what is held by shares -- a hook, the state of a command sent several times: its last share is let go.
class shared_callable : public ended_callable {
    friend class ended_callables;
    std::shared_ptr<shared_callable> _self;

    void
    let_go_() noexcept final {
        const auto last = std::move(_self);
    }
};

/// A hook the client holds: by shares, for a call that runs one holds it too.
template <typename Hook>
struct kept_hook final : shared_callable {
    Hook value;

    template <typename F>
    explicit kept_hook(F &&hook)
        : value(std::forward<F>(hook)) {}
};

/// What the client holds a hook by; null: none.
template <typename Hook>
using hook_of = std::shared_ptr<kept_hook<Hook>>;

/**
 * @class ended_callables
 * @brief The callables that end while their client reads, kept until that read is over, then ended by the loop.
 * @details A callable may own the last reference to the client it was given to -- `[keep = std::move(client)](auto &&) {}`
 *          -- and its end then destroys the client. A reply is told from inside the client's read: the protocol and the io
 *          below go on with the client once its callback has returned. So nothing the client was given ends there. It is
 *          linked here, and ends at the tail of the same pass of the loop, after the pass's other handlers and before what
 *          `async::defer()` queued; or with the client, when that goes first. Outside a read it ends at once, as the last
 *          thing its caller does.
 *
 *          Nothing is allocated: the link is in the node that kept the callable, and the loop is asked by a watcher that is
 *          never started, only fed, which `listener` does for its own deferred calls. A callable that `ends_quietly_v` never
 *          comes here.
 */
class ended_callables {
    bool            _in_read = false;
    bool            _asked   = false; ///< something waits for the read to be over
    ended_callable *_first   = nullptr;
    ended_callable *_last    = nullptr;
    ev::timer       _turn{ev::loop_ref{nullptr}}; ///< on no loop until it is first fed

    static void
    end_(ended_callable *first) noexcept {
        while (first) {
            auto &ended = *first;
            first       = std::exchange(ended._next, nullptr); // one that is shared may come here again
            ended.let_go_();
        }
    }

    void
    on_turn_(ev::timer &, int) noexcept {
        if (_in_read)
            _asked = true; // a handler of a read runs the loop: again, once that read is over
        else
            end_(std::exchange(_first, nullptr)); // last: the client may go, and this with it
    }

public:
    ended_callables()                                   = default;
    ended_callables(ended_callables const &)            = delete;
    ended_callables &operator=(ended_callables const &) = delete;

    ~ended_callables() {
        end_(_first);
    }

    /// The client tells something it has read: until `read_over()`, frames that go on with it are below.
    void
    read_begins() noexcept {
        _in_read = true;
    }

    /// The last of those frames that hands something to the application has returned. Whether something waited for that.
    [[nodiscard]] bool
    read_over() noexcept {
        _in_read = false;
        return _asked;
    }

    /// The client itself has something to do once the read is over: `read_over()` then says that something waited.
    void
    ask_read_over() noexcept {
        _asked = true;
    }

    /// Something waited for the read to be over: the loop ends what the list holds.
    void
    end_in_the_loop() noexcept {
        _asked = false;
        _turn.set(qb::io::async::listener::current.loop());
        _turn.set<ended_callables, &ended_callables::on_turn_>(this);
        ev_set_priority(static_cast<ev_timer *>(&_turn), EV_MINPRI); // behind every handler of the pass
        _turn.feed_event(EV_CUSTOM);
    }

    [[nodiscard]] bool
    in_read() const noexcept {
        return _in_read;
    }

    /// `callable` was called for the last time. The caller reads nothing of the client after this.
    void
    take(ended_callable &callable) noexcept {
        if (!_in_read) {
            callable.let_go_();
            return;
        }
        _asked = true;
        if (_first)
            _last->_next = &callable;
        else
            _first = &callable;
        _last = &callable;
    }

    /// take(), for what is held by shares: the caller lets go of its own, which may be the last.
    void
    let_go(std::shared_ptr<shared_callable> callable) noexcept {
        if (!callable || callable->_self)
            return;
        auto &kept = *callable;
        kept._self = std::move(callable);
        take(kept);
    }
};

} // namespace qb::redis::detail

#endif // QBM_REDIS_ENDED_CALLABLES_H
