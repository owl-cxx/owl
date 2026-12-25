#pragma once

// The two shapes Router::layer / Server::Builder::layer accept. A layer that
// wants state takes const Context<S>& rather than State<T>: the Context is
// already on the chain, so no second injection path is maintained.

#include <concepts>

#include <coro/task.h>

#include "owl/core/state.h"
#include "owl/http/request.h"
#include "owl/http/response.h"
#include "owl/routing/middleware.h"

namespace owl::detail {
    // Asked of a const F, which is how the stored adapter calls it: a
    // layer whose call operator is not const is then turned away with the
    // message the shapes have, not an error from inside the adapter.
    template <typename F, typename S>
    concept ContextLayer = requires(const F& f, const Request& r, const Context<S>& c, Next<S> n) {
        { f(r, c, n) } -> std::convertible_to<coro::task<Response>>;
    };

    template <typename F, typename S>
    concept PlainLayer = requires(const F& f, const Request& r, Next<S> n) {
        { f(r, n) } -> std::convertible_to<coro::task<Response>>;
    };
}
