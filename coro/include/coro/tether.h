#pragma once

// tether -- lets the owner of a task chain destroy it safely when part of
// it may be on another thread.
//
// Destroying a suspended task is how a chain is cancelled, and it is only
// legal while every frame of the chain is parked on the owner's thread. A
// frame that has hopped away -- queued on a pool, running there, or
// queued for the trip back -- cannot be destroyed from here: the other
// thread still holds its handle. The owner has no way to see that from
// the task alone, so the chain tells it.
//
// The root coroutine declares a tether and adopts it:
//
//   coro::tether leash;
//   co_await leash.adopt();
//
// From then on every task awaited beneath it carries the same tether
// (task's awaiter hands it from parent to child). A scheduler that takes
// a frame off its thread calls leave(); the one that brings it home calls
// arrive() before resuming. The owner asks cut() instead of destroying
// outright: false means the chain is all at home and may be destroyed
// now; true means part of it is away, the owner must let go of the frame
// without destroying it, and the last arrive() destroys the chain in its
// place.
//
// when_all and when_any give each child a tether of its own, joined to
// the awaiting chain's: a count that leaves a child is counted in every
// tether above it. That is what lets cut() be more than a refusal. A
// chain that is partly away cannot be destroyed, but the children of the
// group it is waiting on that are wholly at home can, and are -- a
// sibling parked on a socket would otherwise wake later and run on, with
// the request it was serving already gone. An async_generator body simply
// shares its consumer's tether, as a task does.
//
// Every count is written only on the home thread -- leave() from anywhere
// else is a frame that is already away moving on, and counts nothing --
// which is why there is no atomic here. It is also the rule the groups
// add: a child that leaves the home thread must come back to it before it
// finishes (resume_on does; so does everything owl ships), and the group
// itself is awaited there. A child that finishes elsewhere continues its
// parent elsewhere, and the home thread has no race-free way to learn it.
//
// What it does not cover: a frame carried off by an awaiter that does not
// call leave(). That is invisible to the tether, exactly as every hop was
// before it existed.

#include <algorithm>
#include <concepts>
#include <coroutine>
#include <thread>

namespace coro {
    class tether final {
    public:
        // What a combinator is to the tether of the chain awaiting it: the
        // thing to ask, when that chain is cut, to destroy the children it
        // can. A chain awaits one thing at a time, so a tether holds at
        // most one.
        class group final {
        public:
            group() = default;
            group(const group&) = delete;
            group& operator=(const group&) = delete;

            ~group() {
                if (on_ != nullptr && on_->at_home() && on_->group_ == this) on_->group_ = nullptr;
            }

            // Said when the group is awaited. Off the home thread the
            // tether is only remembered, not written to.
            void hold(tether* const trunk, void* const owner, void (*const sever)(void*) noexcept) noexcept {
                on_ = trunk;
                owner_ = owner;
                sever_ = sever;
                if (trunk != nullptr && trunk->at_home()) trunk->group_ = this;
            }

            // The awaiting chain is running again. On the home thread that
            // makes whatever its tether still counts stale: its own frame
            // is right here, and the group it was waiting on is over.
            void merged() noexcept {
                if (on_ == nullptr || !on_->at_home()) return;
                if (on_->group_ == this) on_->group_ = nullptr;
                on_->forget(on_->away_);
                on_ = nullptr;
            }

            [[nodiscard]] bool tethered() const noexcept {
                return on_ != nullptr;
            }

        private:
            friend class tether;

            tether* on_ = nullptr;
            void* owner_ = nullptr;
            void (*sever_)(void*) noexcept = nullptr;
        };

        tether() = default;

        // The frames hold its address.
        tether(const tether&) = delete;
        tether& operator=(const tether&) = delete;

        // Makes this the tether of one child of a group awaited under
        // trunk: same home, and everything counted here is counted there.
        void join(tether& trunk) noexcept {
            up_ = &trunk;
            home_ = trunk.home_;
        }

        // Lets a child go on alone -- a when_any loser, which outlives the
        // group -- taking what it counts out of everything above it. From
        // then on its arrivals are its own business.
        void detach() noexcept {
            if (up_ != nullptr) up_->forget(away_);
            up_ = nullptr;
        }

        // Whether any frame beneath this tether is off the home thread.
        [[nodiscard]] bool away() const noexcept {
            return away_ != 0;
        }

        // Home thread, on a chain that is being cut: has the group it is
        // waiting on destroy the children that are wholly at home.
        void sever() const noexcept {
            if (group_ != nullptr) group_->sever_(group_->owner_);
        }

        // A member rather than a local of adopt(): a local class cannot
        // have the member template that sees the root's promise.
        struct adoption final {
            tether* self;

            [[nodiscard]] bool await_ready() const noexcept {
                return false;
            }

            template <typename Promise>
            bool await_suspend(const std::coroutine_handle<Promise> root) const noexcept {
                self->root_ = root;
                root.promise().tether_ = self;
                return false;
            }

            void await_resume() const noexcept {
            }
        };

        // Never suspends: it exists to learn the root's handle and to write
        // itself into the root's promise, which only an awaiter can do.
        [[nodiscard]] adoption adopt() noexcept {
            return adoption{this};
        }

        // A frame is about to be handed to another thread, or queued for
        // this one. Must precede the hand-off: the other side may arrive()
        // before the caller's next instruction.
        void leave() noexcept {
            if (!at_home()) return;
            for (tether* t = this; t != nullptr; t = t->up_) ++t->away_;
        }

        // Home thread, before resuming a frame that came back. False when
        // the owner cut the tether meanwhile: the frame must not be
        // resumed, and if it was the last one out the chain is gone by the
        // time this returns. A frame that got away uncounted is let
        // through unchanged: the walk stops at the first tether that
        // counts nothing, so that it cannot take a sibling's count for
        // its own.
        [[nodiscard]] bool arrive() noexcept {
            tether* top = this;
            bool counted = true;
            for (tether* t = this; t != nullptr; t = t->up_) {
                counted = counted && t->away_ != 0;
                if (counted) --t->away_;
                top = t;
            }
            if (!top->cut_) return true;
            if (top->away_ == 0) top->root_.destroy();
            return false;
        }

        // Whether the calling thread is the chain's home: what a resumer
        // that runs on its own thread asks before deciding that a frame
        // it is about to resume has arrived.
        [[nodiscard]] bool at_home() const noexcept {
            return std::this_thread::get_id() == home_;
        }

        // Home thread, by the chain's owner, instead of destroying it.
        // True when the owner must release the frame undestroyed; what
        // could be destroyed of it already has been.
        [[nodiscard]] bool cut() noexcept {
            if (away_ == 0) return false;
            cut_ = true;
            sever();
            return true;
        }

    private:
        void forget(const unsigned stale) noexcept {
            if (stale == 0) return;
            for (tether* t = this; t != nullptr; t = t->up_) t->away_ -= std::min(stale, t->away_);
        }

        std::thread::id home_ = std::this_thread::get_id();
        std::coroutine_handle<> root_{};
        tether* up_ = nullptr;
        group* group_ = nullptr;
        unsigned away_ = 0;
        bool cut_ = false;
    };

    // The tether a coroutine carries, or null: null for a handle whose
    // promise type is unknown or has none, so an awaiter can ask without
    // knowing what is awaiting it.
    template <typename Promise>
    [[nodiscard]] tether* tether_of(const std::coroutine_handle<Promise> h) noexcept {
        if constexpr (requires { { h.promise().tether_ } -> std::convertible_to<tether*>; }) return h.promise().tether_;
        else return nullptr;
    }

    // What an awaiter that takes a frame off its thread says first.
    template <typename Promise>
    tether* leave(const std::coroutine_handle<Promise> h) noexcept {
        tether* const t = tether_of(h);
        if (t != nullptr) t->leave();
        return t;
    }
}
