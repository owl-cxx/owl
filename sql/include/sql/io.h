#pragma once

// scheduler_ref: the non-owning handle that lets the sqlite driver hop back
// onto whatever scheduler its pool was built on -- a context pointer plus a
// function pointer, filled in by a template constructor from any
// coro::postable. This is the one indirection the library allows itself: a
// function-pointer call at the hop boundary, in exchange for keeping
// sql::pool<sql::sqlite> the spelling in every handler and keeping sql free
// of h2o. The handle owns nothing; the scheduler must outlive every pool
// built on it. A default-constructed handle is null: schedule() is ready at
// once and post() resumes inline, because "here" is the only place it has.
//
// reactor_ref lives in coro/io/reactor_ref.h now, so a driver outside sql
// (redis) can wait on a descriptor without depending on sql; the alias keeps
// every existing spelling.

#include <coroutine>

#include <coro/concepts/scheduler.h>
#include <coro/io/reactor_ref.h>
#include <coro/tether.h>

namespace sql {
    using reactor_ref = coro::reactor_ref;

    class scheduler_ref final {
    public:
        scheduler_ref() = default;

        template <coro::postable S>
        explicit scheduler_ref(const S& scheduler) noexcept : ctx_(&scheduler), post_(&post_thunk<S>) {
        }

        void post(const std::coroutine_handle<> h, coro::tether* const leash = nullptr) const {
            if (ctx_ != nullptr) post_(ctx_, h, leash);
            else h.resume();
        }

        [[nodiscard]] auto schedule() const noexcept {
            return awaiter{ctx_, post_};
        }

        [[nodiscard]] explicit operator bool() const noexcept {
            return ctx_ != nullptr;
        }

    private:
        // A member rather than a local of schedule(), for the member
        // template that reads the awaiting chain's tether.
        struct awaiter final {
            const void* ctx;
            void (*post)(const void*, std::coroutine_handle<>, coro::tether*);

            [[nodiscard]] bool await_ready() const noexcept {
                return ctx == nullptr;
            }

            template <typename Promise>
            void await_suspend(const std::coroutine_handle<Promise> h) const {
                post(ctx, h, coro::tether_of(h));
            }

            void await_resume() const noexcept {
            }
        };

        using post_fn = void (*)(const void*, std::coroutine_handle<>, coro::tether*);

        // The tether goes only to a scheduler that answers arrive() for
        // it; leave() is said here, and only then, so the two stay paired.
        // Anything else gets the bare handle, as before.
        template <typename S>
        static void post_thunk(const void* const ctx, const std::coroutine_handle<> h, coro::tether* const leash) {
            const S& scheduler = *static_cast<const S*>(ctx);
            if constexpr (requires { scheduler.post(h, leash); }) {
                if (leash != nullptr) leash->leave();
                scheduler.post(h, leash);
            } else {
                scheduler.post(h);
            }
        }

        const void* ctx_{};
        post_fn post_{};
    };
}
