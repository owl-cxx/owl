#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <coroutine>
#include <deque>
#include <mutex>
#include <thread>
#include <utility>

#include <coro/algo/when_all.h>
#include <coro/algo/when_any.h>
#include <coro/async_generator.h>
#include <coro/executors/static_thread_pool.h>
#include <coro/task.h>
#include <coro/tether.h>

namespace {
    // A home thread's scheduler, run by hand: post() from anywhere, and the
    // test thread resumes what arrived -- after asking the tether, which is
    // the half of the contract a real loop owes.
    class home final {
    public:
        struct awaiter final {
            home* self;

            [[nodiscard]] bool await_ready() const noexcept {
                return false;
            }

            template <typename Promise>
            void await_suspend(const std::coroutine_handle<Promise> h) const {
                self->post(h, coro::leave(h));
            }

            void await_resume() const noexcept {
            }
        };

        [[nodiscard]] awaiter schedule() noexcept {
            return awaiter{this};
        }

        void post(const std::coroutine_handle<> h, coro::tether* const leash) {
            {
                const std::lock_guard lock{mutex_};
                arrived_.emplace_back(h, leash);
            }
            ready_.notify_one();
        }

        void run_one() {
            std::unique_lock lock{mutex_};
            ready_.wait(lock, [this] { return !arrived_.empty(); });
            const auto [h, leash] = arrived_.front();
            arrived_.pop_front();
            lock.unlock();
            if (leash != nullptr && !leash->arrive()) return;
            h.resume();
        }

    private:
        std::mutex mutex_;
        std::condition_variable ready_;
        std::deque<std::pair<std::coroutine_handle<>, coro::tether*>> arrived_;
    };

    struct probe final {
        std::atomic<bool> away{false};
        std::atomic<bool> release{false};
        bool resumed = false;
        bool destroyed = false;
        coro::tether* leash = nullptr;
    };

    struct on_exit final {
        bool* flag;

        ~on_exit() {
            *flag = true;
        }
    };

    // A child task, so the hop is made by a frame that only has the tether
    // because the root's await handed it down.
    coro::task<> out_and_back(coro::static_thread_pool& pool, home& h, probe& p) {
        co_await pool.schedule();
        p.away.store(true);
        while (!p.release.load()) std::this_thread::sleep_for(std::chrono::milliseconds{1});
        co_await h.schedule();
    }

    coro::task<> root(coro::static_thread_pool& pool, home& h, probe& p) {
        coro::tether leash;
        p.leash = &leash;
        co_await leash.adopt();
        const on_exit wire{&p.destroyed};
        co_await out_and_back(pool, h, p);
        p.resumed = true;
    }

    coro::task<> stays_home(probe& p) {
        coro::tether leash;
        p.leash = &leash;
        co_await leash.adopt();
        co_await std::suspend_always{};
    }

    // Parks whoever awaits it on the test's own thread until the test says
    // otherwise: a frame at home that nothing but its destructor ends.
    struct gate final {
        std::coroutine_handle<> waiting{};

        struct awaiter final {
            gate* self;

            [[nodiscard]] bool await_ready() const noexcept {
                return false;
            }

            void await_suspend(const std::coroutine_handle<> h) const noexcept {
                self->waiting = h;
            }

            void await_resume() const noexcept {
            }
        };

        [[nodiscard]] awaiter wait() noexcept {
            return awaiter{this};
        }
    };

    coro::task<> parks(gate& g, bool& destroyed) {
        const on_exit wire{&destroyed};
        co_await g.wait();
    }

    coro::task<> at_once() {
        co_return;
    }

    coro::task<> all_of_one_away_one_home(coro::static_thread_pool& pool, home& h, probe& p, gate& g, bool& sibling) {
        coro::tether leash;
        p.leash = &leash;
        co_await leash.adopt();
        const on_exit wire{&p.destroyed};
        co_await coro::when_all(out_and_back(pool, h, p), parks(g, sibling));
        p.resumed = true;
    }

    coro::task<> all_of_two_away(coro::static_thread_pool& pool, home& h, probe& p, probe& q) {
        coro::tether leash;
        p.leash = &leash;
        co_await leash.adopt();
        const on_exit wire{&p.destroyed};
        co_await coro::when_all(out_and_back(pool, h, p), out_and_back(pool, h, q));
        p.resumed = true;
    }

    coro::task<> any_of_two_parked(probe& p, gate& a, gate& b, bool& first, bool& second) {
        coro::tether leash;
        p.leash = &leash;
        co_await leash.adopt();
        co_await coro::when_any(parks(a, first), parks(b, second));
        p.resumed = true;
    }

    coro::task<> any_of_two_parked_untethered(gate& a, gate& b, bool& first, bool& second, bool& resumed) {
        co_await coro::when_any(parks(a, first), parks(b, second));
        resumed = true;
    }

    coro::task<> any_with_a_loser_away(coro::static_thread_pool& pool, home& h, probe& p) {
        coro::tether leash;
        p.leash = &leash;
        co_await leash.adopt();
        co_await coro::when_any(out_and_back(pool, h, p), at_once());
        p.resumed = true;
    }

    coro::async_generator<int> yields_after_a_hop(coro::static_thread_pool& pool, home& h, probe& p) {
        co_await out_and_back(pool, h, p);
        co_yield 1;
    }

    coro::task<> pulls(coro::static_thread_pool& pool, home& h, probe& p) {
        coro::tether leash;
        p.leash = &leash;
        co_await leash.adopt();
        const on_exit wire{&p.destroyed};
        auto stream = yields_after_a_hop(pool, h, p);
        (void)co_await stream.next();
        p.resumed = true;
    }

    void wait_for(const std::atomic<bool>& flag) {
        while (!flag.load()) std::this_thread::sleep_for(std::chrono::milliseconds{1});
    }
}

TEST(Tether, AChainParkedAtHomeIsNotCut) {
    probe p;
    auto t = stays_home(p);
    t.start();
    ASSERT_NE(p.leash, nullptr);
    EXPECT_FALSE(p.leash->cut());
}

TEST(Tether, AnUncutChainIsResumedWhenItComesHome) {
    coro::static_thread_pool pool{1};
    home h;
    probe p;
    auto t = root(pool, h, p);
    t.start();
    wait_for(p.away);
    p.release.store(true);
    h.run_one();
    EXPECT_TRUE(p.resumed);
    EXPECT_TRUE(t.done());
}

TEST(Tether, AChainCutWhileAwayIsDestroyedOnArrivalAndNeverResumed) {
    coro::static_thread_pool pool{1};
    home h;
    probe p;
    auto t = root(pool, h, p);
    t.start();
    wait_for(p.away);
    ASSERT_TRUE(p.leash->cut());
    (void)t.release();
    EXPECT_FALSE(p.destroyed);
    p.release.store(true);
    h.run_one();
    EXPECT_TRUE(p.destroyed);
    EXPECT_FALSE(p.resumed);
}

TEST(Tether, LeavingFromAnotherThreadCountsNothing) {
    coro::tether leash;
    std::thread{[&leash] { leash.leave(); }}.join();
    EXPECT_FALSE(leash.cut());
}

TEST(Tether, AHandleOfUnknownPromiseHasNone) {
    EXPECT_EQ(coro::tether_of(std::coroutine_handle<>{}), nullptr);
    EXPECT_EQ(coro::leave(std::coroutine_handle<>{}), nullptr);
}

TEST(Tether, CuttingAGroupDestroysTheChildAtHomeAndWaitsForTheOneAway) {
    coro::static_thread_pool pool{1};
    home h;
    probe p;
    gate g;
    bool sibling = false;
    auto t = all_of_one_away_one_home(pool, h, p, g, sibling);
    t.start();
    wait_for(p.away);
    ASSERT_TRUE(p.leash->cut());
    (void)t.release();
    EXPECT_TRUE(sibling);
    EXPECT_FALSE(p.destroyed);
    p.release.store(true);
    h.run_one();
    EXPECT_TRUE(p.destroyed);
    EXPECT_FALSE(p.resumed);
}

TEST(Tether, AGroupCutWithTwoChildrenAwayIsDestroyedByTheLastToArrive) {
    coro::static_thread_pool pool{2};
    home h;
    probe p;
    probe q;
    auto t = all_of_two_away(pool, h, p, q);
    t.start();
    wait_for(p.away);
    wait_for(q.away);
    ASSERT_TRUE(p.leash->cut());
    (void)t.release();
    p.release.store(true);
    h.run_one();
    EXPECT_FALSE(p.destroyed);
    q.release.store(true);
    h.run_one();
    EXPECT_TRUE(p.destroyed);
    EXPECT_FALSE(p.resumed);
}

TEST(Tether, AGroupWhoseChildrenAllCameHomeCountsNothing) {
    coro::static_thread_pool pool{2};
    home h;
    probe p;
    probe q;
    auto t = all_of_two_away(pool, h, p, q);
    t.start();
    wait_for(p.away);
    wait_for(q.away);
    p.release.store(true);
    q.release.store(true);
    h.run_one();
    h.run_one();
    EXPECT_TRUE(p.resumed);
    EXPECT_FALSE(p.leash->cut());
}

TEST(Tether, ATetheredWhenAnyDestroyedMidWaitTakesItsChildrenWithIt) {
    probe p;
    gate a;
    gate b;
    bool first = false;
    bool second = false;
    {
        auto t = any_of_two_parked(p, a, b, first, second);
        t.start();
        EXPECT_FALSE(p.leash->cut());
    }
    EXPECT_TRUE(first);
    EXPECT_TRUE(second);
}

TEST(Tether, AnUntetheredWhenAnyDestroyedMidWaitResumesNobody) {
    gate a;
    gate b;
    bool first = false;
    bool second = false;
    bool resumed = false;
    {
        auto t = any_of_two_parked_untethered(a, b, first, second, resumed);
        t.start();
    }
    EXPECT_FALSE(first);
    a.waiting.resume();
    b.waiting.resume();
    EXPECT_TRUE(first);
    EXPECT_TRUE(second);
    EXPECT_FALSE(resumed);
}

TEST(Tether, AWhenAnyLoserStillAwayOutlivesTheChainThatRacedIt) {
    coro::static_thread_pool pool{1};
    home h;
    probe p;
    {
        auto t = any_with_a_loser_away(pool, h, p);
        t.start();
        EXPECT_TRUE(p.resumed);
        EXPECT_TRUE(t.done());
        EXPECT_FALSE(p.leash->cut());
    }
    wait_for(p.away);
    p.release.store(true);
    h.run_one();
}

TEST(Tether, AGeneratorBodyHopsOnItsConsumersTether) {
    coro::static_thread_pool pool{1};
    home h;
    probe p;
    auto t = pulls(pool, h, p);
    t.start();
    wait_for(p.away);
    ASSERT_TRUE(p.leash->cut());
    (void)t.release();
    p.release.store(true);
    h.run_one();
    EXPECT_TRUE(p.destroyed);
    EXPECT_FALSE(p.resumed);
}
