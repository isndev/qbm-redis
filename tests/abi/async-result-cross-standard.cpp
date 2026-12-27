// Compile twice, once per language mode, and link the two: each unit makes AsyncResults that the other reads, moves and
// destroys. qbm/redis/server_reply.h promises one type in C++20 and in C++23.
//
// Two objects of one program share one copy of each inline function, and one copy agrees with itself whatever the class
// holds: such a link shows the size each unit gives the class, and little else. With the argument "apart" the helper is
// in a library that runs its own copies, and a representation that depends on the language mode is read wrong. AbiControl
// has one: the run fails when the two units, apart, agree on it.
#include <qbm/redis/server_reply.h>

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

using qb::redis::AsyncResult;
using Shared = std::shared_ptr<std::string>;

// One name, one size, and each language mode marks a success its own way, as the two types behind qb::expected do.
class AbiControl {
    bool _mark;

public:
    explicit AbiControl(bool ok)
        : _mark(ok == (__cplusplus > 202002L)) {}
    [[nodiscard]] bool
    is_ok() const {
        return _mark == (__cplusplus > 202002L);
    }
};

// What a unit does with an AsyncResult<T>, for the other one to call.
template <typename T>
struct Side {
    std::size_t size;
    std::size_t alignment;
    AsyncResult<T> (*make)(bool ok);
    bool (*reads)(const AsyncResult<T> &result, bool ok);
    AsyncResult<T> *(*keep)(AsyncResult<T> &&result);
    void (*destroy)(AsyncResult<T> *result);
};

struct Sides {
    bool cxx23;
    bool (*control)(const AbiControl &control);
    Side<std::string>  text;
    Side<std::int64_t> number;
    Side<Shared>       owner;
    Side<void>         nothing;
};

namespace {
void
require(bool ok, const std::string &what) {
    if (!ok) {
        std::fprintf(stderr, "C++%s: %s\n", __cplusplus > 202002L ? "23" : "20", what.c_str());
        std::exit(1);
    }
}

// On the heap, both: an object moved or destroyed by the wrong representation does not pass by luck.
std::string
long_text(bool ok) {
    return std::string(256, ok ? 'v' : 'e');
}

template <typename T>
AsyncResult<T>
make(bool ok) {
    if (!ok)
        return AsyncResult<T>::from_error(long_text(false));
    if constexpr (std::is_void_v<T>)
        return AsyncResult<T>();
    else if constexpr (std::is_same_v<T, Shared>)
        return AsyncResult<T>(std::make_shared<std::string>(long_text(true)));
    else if constexpr (std::is_same_v<T, std::string>)
        return AsyncResult<T>(long_text(true));
    else
        return AsyncResult<T>(T{42});
}

template <typename T>
bool
reads(const AsyncResult<T> &result, bool ok) {
    if (result.is_ok() != ok || result.has_error() == ok || static_cast<bool>(result) != ok)
        return false;
    if (!ok && result.error() != long_text(false))
        return false;
    if constexpr (std::is_void_v<T>) {
        return true;
    } else if (!ok) {
        try {
            (void) result.value();
        } catch (const std::logic_error &) {
            return true;
        }
        return false;
    } else if constexpr (std::is_same_v<T, Shared>) {
        return result.value() && *result.value() == long_text(true);
    } else if constexpr (std::is_same_v<T, std::string>) {
        return result.value() == long_text(true) && result->size() == 256;
    } else {
        return result.value() == 42;
    }
}

template <typename T>
AsyncResult<T> *
keep(AsyncResult<T> &&result) {
    return new AsyncResult<T>(std::move(result));
}

template <typename T>
void
destroy(AsyncResult<T> *result) {
    delete result;
}

template <typename T>
constexpr Side<T> side{sizeof(AsyncResult<T>), alignof(AsyncResult<T>), &make<T>, &reads<T>, &keep<T>, &destroy<T>};

bool
reads_control(const AbiControl &control) {
    return control.is_ok();
}

constexpr Sides here{__cplusplus > 202002L, &reads_control, side<std::string>, side<std::int64_t>, side<Shared>, side<void>};

// This unit's half: what it makes the other one reads, moves and destroys, and the reverse.
template <typename T>
void
hand_over(const Side<T> &there, const std::string &type) {
    require(there.size == sizeof(AsyncResult<T>) && there.alignment == alignof(AsyncResult<T>),
            type + ": the other unit gives it another size or alignment");
    for (const bool ok : {true, false}) {
        const std::string what = type + (ok ? ", a value " : ", an error ");

        AsyncResult<T> received = there.make(ok);
        require(reads(received, ok), what + "made there: not read here");
        AsyncResult<T> moved(std::move(received));
        require(reads(moved, ok), what + "made there: not moved here");
        received = std::move(moved);
        require(reads(received, ok), what + "made there: not assigned here");

        AsyncResult<T> given = make<T>(ok);
        require(there.reads(given, ok), what + "made here: not read there");
        AsyncResult<T> *kept = there.keep(std::move(given));
        require(there.reads(*kept, ok) && reads(*kept, ok), what + "made here: not moved there");
        delete kept;
        there.destroy(new AsyncResult<T>(make<T>(ok)));
    }
}

void
run(const Sides &there, bool apart) {
    try {
        if (apart)
            require(there.control(AbiControl(true)) == (there.cxx23 == here.cxx23),
                    "the control, a class whose representation depends on the language mode, was not told from one that "
                    "does not: nothing is known of AsyncResult");
        hand_over(there.text, "AsyncResult<std::string>");
        hand_over(there.number, "AsyncResult<std::int64_t>");
        hand_over(there.owner, "AsyncResult<std::shared_ptr>");
        hand_over(there.nothing, "AsyncResult<void>");

        const auto last = std::make_shared<std::string>(long_text(true));
        there.owner.destroy(new AsyncResult<Shared>(Shared(last)));
        require(last.use_count() == 1, "AsyncResult<std::shared_ptr>, a value made here: not destroyed there");
    } catch (const std::exception &error) {
        require(false, std::string("an AsyncResult handed over threw: ") + error.what());
    }
}
} // namespace

#if defined(QB_EXPECTED_ABI_ASYNC_MAIN)
extern "C" const Sides *async_helper_sides();
extern "C" void         async_helper_run(const Sides *there, bool apart);

int
main(int argc, char **argv) {
    const bool apart = argc > 1 && std::string_view(argv[1]) == "apart";
    run(*async_helper_sides(), apart);
    async_helper_run(&here, apart);
    std::puts("PASS four AsyncResults, a value and an error each, made on both sides");
}
#else
extern "C" const Sides *
async_helper_sides() {
    return &here;
}

extern "C" void
async_helper_run(const Sides *there, bool apart) {
    run(*there, apart);
}
#endif
