#pragma once

// The request worker's event loop as a coro scheduler. Models scheduler,
// delayed_scheduler, and postable. Work posted here always resumes on
// this worker -- the invariant that lets a handler hop off to a pool
// and back without pinning the request to a different thread.
//
//     co_await pool.schedule();            // runs on the pool
//     co_await loop.schedule();            // back on this worker
//     loop.post(handle);                   // same hop, no await
//     co_await loop.schedule_after(20ms);  // timer on this loop
//
// hop_ (the worker's h2o_multithread_receiver_t) is the only
// thread-safe delivery. A 0-delay h2o_timer was rejected as the
// cross-thread path: libh2o forbids linking a timer off the loop
// thread. Without a hop, post() still uses that timer, so it is
// loop-thread only -- fine for tests, not for a pool wakeup.

#include <chrono>
#include <coroutine>

#include <h2o.h>

#include <coro/concepts/delayed_scheduler.h>
#include <coro/tether.h>

namespace owl {
    namespace detail {
        // A unit of work carried to this worker from any thread over its
        // hop. run() owns the node: it deletes it, and does so before
        // resuming anything, or a nested post() could see a stale node.
        // Standard-layout, so the receiver can walk back from the list node.
        struct LoopJob {
            h2o_multithread_message_t super{};
            void (*run)(LoopJob*) = nullptr;
        };

        // post()'s job: resume a continuation here. leash is the chain's
        // tether when it has one, already told the frame was leaving.
        struct LoopHopMsg final : LoopJob {
            std::coroutine_handle<> waiting{};
            coro::tether* leash{};
        };

        // timer is first so the h2o callback's timer pointer is the message.
        struct LoopTimerMsg final {
            h2o_timer_t timer{};
            std::coroutine_handle<> waiting{};
            coro::tether* leash{};
        };

        // The one place a posted frame comes back to life. A chain whose
        // owner cut its tether while the frame was in transit -- a request
        // disposed mid-hop -- is not resumed: arrive() has destroyed it, or
        // will when its last frame gets here.
        inline void resume_arrived(const std::coroutine_handle<> waiting, coro::tether* const leash) {
            if (leash != nullptr && !leash->arrive()) return;
            if (waiting) waiting.resume();
        }

        inline void resume_hopped(LoopJob* const job) {
            auto* const msg = static_cast<LoopHopMsg*>(job);
            const auto waiting = msg->waiting;
            auto* const leash = msg->leash;
            delete msg;
            resume_arrived(waiting, leash);
        }

        inline void on_loop_hop(h2o_multithread_receiver_t*, h2o_linklist_t* const messages) {
            while (!h2o_linklist_is_empty(messages)) {
                auto* const job = H2O_STRUCT_FROM_MEMBER(LoopJob, super.link, messages->next);
                h2o_linklist_unlink(&job->super.link);
                job->run(job);
            }
        }

        inline void on_loop_timer(h2o_timer_t* const t) {
            const auto* const msg = reinterpret_cast<LoopTimerMsg*>(t);
            const auto waiting = msg->waiting;
            auto* const leash = msg->leash;
            delete msg;
            resume_arrived(waiting, leash);
        }
    }

    class loop_scheduler final {
    public:
        // Default-constructed is the null scheduler: post() into the void and
        // a schedule() that is ready immediately. That is the value a Context
        // carries before the dispatcher wires it, and the inert scheduler
        // tests rely on -- never a half-initialised loop.
        loop_scheduler() = default;

        explicit loop_scheduler(h2o_loop_t* const loop, h2o_multithread_receiver_t* const hop = nullptr) noexcept
            : loop_(loop),
              hop_(hop) {
        }

        // Probes the null scheduler: extraction kicks on it rather than
        // handing out a scheduler whose post() would vanish.
        [[nodiscard]] explicit operator bool() const noexcept {
            return loop_ != nullptr;
        }

        // postable contract: callable from ordinary code. hop_ if present,
        // else a 0-delay timer (loop thread only). Fire-and-forget -- there
        // is no awaiter to unlink -- which is why schedule_after is separate.
        //
        // leash is the continuation's tether, for a caller that has it: the
        // caller has already said leave(), and the loop answers arrive()
        // before resuming. That pairing is what lets a request be disposed
        // while its handler is between threads.
        void post(const std::coroutine_handle<> continuation, coro::tether* const leash = nullptr) const {
            if (hop_ != nullptr) {
                auto* const msg = new detail::LoopHopMsg{{.super = {}, .run = &detail::resume_hopped}, continuation, leash};
                h2o_multithread_send_message(hop_, &msg->super);
                return;
            }
            auto* const msg = new detail::LoopTimerMsg{.waiting = continuation, .leash = leash};
            h2o_timer_init(&msg->timer, &detail::on_loop_timer);
            h2o_timer_link(loop_, 0, &msg->timer);
        }

        // Awaitable wrapper around post(). A null loop never suspends:
        // there is nowhere to go, which is what a dummy scheduler in
        // tests relies on.
        [[nodiscard]] auto schedule() const noexcept {
            return hop_awaiter{loop_, hop_};
        }

        // Parks on this loop's timer. The awaiter owns the timer so a
        // destroyed coroutine unlinks it; post() cannot. ceil to
        // milliseconds because that is h2o's tick.
        [[nodiscard]] auto
        schedule_after(const std::chrono::steady_clock::duration delay) const noexcept {
            struct awaiter final {
                h2o_timer_t timer{};
                h2o_loop_t* loop{};
                std::chrono::milliseconds delay{};
                std::coroutine_handle<> waiting{};

                [[nodiscard]] bool await_ready() const noexcept {
                    return loop == nullptr || delay <= std::chrono::milliseconds::zero();
                }

                void await_suspend(const std::coroutine_handle<> h) {
                    waiting = h;
                    h2o_timer_init(&timer, [](h2o_timer_t* const t) {
                        reinterpret_cast<awaiter*>(t)->waiting.resume();
                    });
                    h2o_timer_link(loop, static_cast<std::uint64_t>(delay.count()), &timer);
                }

                void await_resume() const noexcept {
                }

                ~awaiter() {
                    if (h2o_timer_is_linked(&timer))
                        h2o_timer_unlink(&timer);
                }
            };
            return awaiter{
                .timer = {},
                .loop = loop_,
                .delay = std::chrono::ceil<std::chrono::milliseconds>(delay),
            };
        }

    private:
        // A member rather than a local of schedule(), for the member
        // template: the awaiting promise is where the tether is read. It
        // carries the scheduler's two pointers because the class is not
        // complete yet where a member of its own type would be declared.
        struct hop_awaiter final {
            h2o_loop_t* loop;
            h2o_multithread_receiver_t* hop;

            [[nodiscard]] bool await_ready() const noexcept {
                return loop == nullptr;
            }

            template <typename Promise>
            void await_suspend(const std::coroutine_handle<Promise> h) const {
                loop_scheduler{loop, hop}.post(h, coro::leave(h));
            }

            void await_resume() const noexcept {
            }
        };

        h2o_loop_t* loop_{};
        h2o_multithread_receiver_t* hop_{};
    };

    static_assert(coro::postable<loop_scheduler>);
    static_assert(coro::scheduler<loop_scheduler>);
    static_assert(coro::delayed_scheduler<loop_scheduler>);
}
