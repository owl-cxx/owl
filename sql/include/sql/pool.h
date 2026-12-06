#pragma once

// pool<D>: the connections of one driver, handed out as leases, on ONE
// thread. Single-threaded by contract -- in owl every pool is per worker
// and lives on that worker's loop -- so there is no mutex, and the
// capability API is const with mutable internals: a handler extracts a
// const pool&, because a source is something you use, not something you
// own.
//
// Connections open lazily up to config.connections. A checkout takes an
// idle one, opens one if there is room, or parks in a FIFO of intrusive
// waiter nodes (no allocation). A released connection goes straight to
// the first waiter. One that reports !ok() is destroyed on release and
// replaced lazily; the first waiter is woken to do the replacing.
// The queue and the resumption are coro::waiter_queue and
// coro::resume_drain: resumption runs a drain loop rather than a
// recursion, so a chain of waiters that complete without suspending never
// deepens the stack.
//
// close() fails parked checkouts with error_kind::closed and destroys idle
// connections; a leased one dies on release. Destroying a pool with a
// lease outstanding is a contract violation, like coro's executors, and
// asserts in debug builds.

#include <algorithm>
#include <cassert>
#include <concepts>
#include <coroutine>
#include <cstddef>
#include <expected>
#include <memory>
#include <utility>
#include <vector>

#include <coro/sync/waiter_queue.h>
#include <coro/task.h>

#include "sql/concepts.h"
#include "sql/error.h"

namespace sql {
    template <driver D>
    class pool;

    // RAII checkout. Move-only; the return happens in the destructor. A
    // lease with no owner -- a transaction's -- returns nothing.
    template <driver D>
    class lease final {
    public:
        using connection = typename D::connection;

        lease() = default;

        lease(connection* const conn, const pool<D>* const owner) noexcept : conn_(conn), owner_(owner) {
        }

        lease(lease&& o) noexcept : conn_(std::exchange(o.conn_, nullptr)), owner_(std::exchange(o.owner_, nullptr)) {
        }

        lease& operator=(lease&& o) noexcept {
            if (this != &o) {
                release();
                conn_ = std::exchange(o.conn_, nullptr);
                owner_ = std::exchange(o.owner_, nullptr);
            }
            return *this;
        }

        lease(const lease&) = delete;
        lease& operator=(const lease&) = delete;

        ~lease() {
            release();
        }

        [[nodiscard]] connection* operator->() const noexcept {
            return conn_;
        }

        [[nodiscard]] connection& operator*() const noexcept {
            return *conn_;
        }

        [[nodiscard]] explicit operator bool() const noexcept {
            return conn_ != nullptr;
        }

    private:
        void release() noexcept {
            if (conn_ != nullptr && owner_ != nullptr) owner_->give_back(conn_);
            conn_ = nullptr;
            owner_ = nullptr;
        }

        connection* conn_{};
        const pool<D>* owner_{};
    };

    // Anything query<> can run against: a pool, or a transaction on one.
    template <typename S>
    concept source = driver<typename S::driver> && requires(const S& s) {
        { s.checkout() } -> std::same_as<coro::task<std::expected<lease<typename S::driver>, error>>>;
    };

    template <driver D>
    class pool final {
    public:
        using driver = D;
        using connection = typename D::connection;

        pool(typename D::config cfg, typename D::io io)
            : cfg_(std::move(cfg)),
              io_(std::move(io)),
              limit_(cfg_.connections == 0 ? 1 : cfg_.connections) {
        }

        ~pool() {
            close();
            assert(connections_.empty() && "sql::pool destroyed with a lease outstanding");
        }

        pool(const pool&) = delete;
        pool& operator=(const pool&) = delete;

        [[nodiscard]] coro::task<std::expected<lease<D>, error>> checkout() const {
            for (;;) {
                if (closed_) co_return std::unexpected(closed_error());
                if (!idle_.empty()) {
                    connection* const c = idle_.back();
                    idle_.pop_back();
                    co_return lease<D>{c, this};
                }
                if (connections_.size() + opening_ < limit_) {
                    opening_slot slot{this};
                    auto opened = co_await connection::open(cfg_, io_);
                    slot.release();
                    if (closed_) co_return std::unexpected(closed_error());
                    if (!opened) {
                        // The slot is free again; a waiter parked meanwhile
                        // must get its own chance to open.
                        wake_one();
                        co_return std::unexpected(std::move(opened.error()));
                    }
                    connection* const c = opened->get();
                    connections_.push_back(std::move(*opened));
                    co_return lease<D>{c, this};
                }
                waiter w{};
                co_await park{this, &w};
                if (w.closed) co_return std::unexpected(closed_error());
                if (w.handed != nullptr) co_return lease<D>{w.handed, this};
                // Woken because a slot freed up: loop and open.
            }
        }

        void close() {
            if (closed_) return;
            closed_ = true;
            while (waiter* const w = waiters_.pop()) {
                w->closed = true;
                drain_.resume(w);
            }
            for (connection* const c : idle_) destroy(c);
            idle_.clear();
        }

        [[nodiscard]] std::size_t size() const noexcept {
            return connections_.size();
        }

        [[nodiscard]] std::size_t idle() const noexcept {
            return idle_.size();
        }

        [[nodiscard]] std::size_t waiting() const noexcept {
            return waiters_.size();
        }

    private:
        friend class lease<D>;

        // Two links: next threads the wait queue, ready_next the drain's.
        // A node can be in both, so they cannot share one pointer.
        struct waiter final {
            waiter* next{};
            waiter* ready_next{};
            std::coroutine_handle<> h{};
            connection* handed{};
            bool closed = false;
        };

        // The destructor is for a checkout destroyed while parked -- a
        // request disposed with its handler waiting here. The waiter is
        // that frame's local, so it must leave both queues; and whatever
        // it had already been woken with goes to the next in line, or a
        // handed connection would belong to nobody and a freed slot would
        // be forgotten.
        struct park final {
            const pool* self;
            waiter* w;
            bool waiting = false;

            [[nodiscard]] bool await_ready() const noexcept {
                return false;
            }

            void await_suspend(const std::coroutine_handle<> h) {
                w->h = h;
                self->waiters_.push(w);
                waiting = true;
            }

            void await_resume() noexcept {
                waiting = false;
            }

            ~park() {
                if (!waiting || self->waiters_.erase(w)) return;
                self->drain_.erase(w);
                if (w->handed != nullptr) self->give_back(w->handed);
                else if (!w->closed) self->wake_one();
            }
        };

        // A connection being opened counts against the limit until it
        // exists. Scoped, because the checkout doing the opening can be
        // destroyed mid-connect: a count left behind would shrink the pool
        // for good -- at the default of one connection, to nothing. On
        // that path the freed slot is offered to a waiter, as a failed
        // open offers it.
        struct opening_slot final {
            const pool* self;
            bool held = true;

            explicit opening_slot(const pool* const owner) noexcept : self(owner) {
                ++self->opening_;
            }

            opening_slot(const opening_slot&) = delete;
            opening_slot& operator=(const opening_slot&) = delete;

            void release() noexcept {
                held = false;
                --self->opening_;
            }

            ~opening_slot() {
                if (!held) return;
                --self->opening_;
                self->wake_one();
            }
        };

        void give_back(connection* const c) const noexcept {
            if (closed_ || !c->ok()) {
                destroy(c);
                wake_one();
                return;
            }
            if (waiter* const w = waiters_.pop()) {
                w->handed = c;
                drain_.resume(w);
                return;
            }
            idle_.push_back(c);
        }

        void wake_one() const noexcept {
            if (waiter* const w = waiters_.pop()) drain_.resume(w);
        }

        [[nodiscard]] static error closed_error() {
            return error{error_kind::closed, "pool is closed"};
        }

        void destroy(connection* const c) const noexcept {
            std::erase_if(connections_, [c](const auto& owned) {
                return owned.get() == c;
            });
        }

        typename D::config cfg_;
        typename D::io io_;
        unsigned limit_;
        mutable std::vector<std::unique_ptr<connection>> connections_;
        mutable std::vector<connection*> idle_;
        mutable coro::waiter_queue<waiter, &waiter::next> waiters_;
        mutable coro::resume_drain<waiter, &waiter::ready_next> drain_;
        mutable unsigned opening_ = 0;
        mutable bool closed_ = false;
    };
}
