#include <coroutine>
#include <gtest/gtest.h>
#include <stdexcept>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>

#include <coro/task.h>
#include <coro/algo/fmap.h>
#include <coro/run/sync_wait.h>
#include <coro/algo/wait_all.h>
#include "support/helpers.h"

using namespace coro_test;

namespace {
    // A failed co_return cannot be probed directly, so this asks the promise
    // base the same question the compiler does.
    template <typename T, typename From>
    concept can_co_return = requires(coro::detail::returns<T>& promise, From&& from) {
        promise.return_value(std::forward<From>(from));
    };

    coro::task<bool> ref_alias_check(int& slot) {
        int& got = co_await give_ref(slot);
        co_return &got == &slot;
    }

    // Converting co_return: an int flows into a task<long long>.
    coro::task<long long> widen(const int v) {
        co_return v;
    }

    // Deep await chain: exercises symmetric transfer staying flat on the
    // stack. The depth has to be large enough that a non-symmetric
    // implementation would actually overflow -- a few hundred frames would
    // pass either way and prove nothing.
    coro::task<int> chain(const int depth) {
        if (depth == 0) co_return 7;
        co_return co_await chain(depth - 1);
    }

    coro::task<> await_same_task_twice() {
        auto t = val(1);
        static_cast<void>(co_await std::move(t));
        static_cast<void>(co_await std::move(t));
    }

    coro::task<> await_empty_task() {
        coro::task<> gone{};
        static_cast<void>(co_await std::move(gone));
    }

    // Stands in for an executor: it keeps the handle it was given, the way
    // a pool's queue would.
    struct keep_handle final {
        std::coroutine_handle<>* slot;

        [[nodiscard]] bool await_ready() const noexcept {
            return false;
        }

        void await_suspend(const std::coroutine_handle<> h) const noexcept {
            *slot = h;
        }

        void await_resume() const noexcept {
        }
    };

    struct flag_on_exit final {
        bool* flag;

        ~flag_on_exit() {
            *flag = true;
        }
    };

    coro::task<> parks_on_an_executor(std::coroutine_handle<>& held, bool& destroyed) {
        const flag_on_exit wire{&destroyed};
        co_await keep_handle{&held};
    }

    // Suspends on something get() cannot drive through. The handle goes to
    // the test, which stands in for the executor and frees the frame get()
    // left to it.
    coro::task<int> parks_then_returns(std::coroutine_handle<>& held) {
        co_await keep_handle{&held};
        co_return 1;
    }
}

TEST(Task, DeliversValue) {
    reset_started();
    EXPECT_EQ(coro::sync_wait(val(42)), 42);
    EXPECT_EQ(start_count(), 1);
}

TEST(Task, VoidBodyCompletes) {
    reset_started();
    coro::sync_wait(quiet());
    EXPECT_EQ(start_count(), 1);
}

TEST(Task, RoutesExceptionsToAwaiter) {
    reset_started();
    EXPECT_THROW(static_cast<void>(coro::sync_wait(boom())), std::runtime_error);
}

TEST(Task, ReferenceResultAliasesSourceSlot) {
    int slot = 5;
    EXPECT_TRUE(coro::sync_wait(ref_alias_check(slot)));
}

TEST(Task, CoReturnConvertsArgumentType) {
    EXPECT_EQ(coro::sync_wait(widen(9)), 9L);
}

TEST(Task, DeepAwaitChainStaysFlat) {
#if defined(__SANITIZE_ADDRESS__) && !defined(__clang__)
    // Symmetric transfer is flat only if the compiler makes the resume a
    // tail call, and GCC makes none out of an ASan-instrumented frame, at
    // any optimization level. The chain nests there whatever task does.
    GTEST_SKIP() << "gcc does not tail-call out of an ASan-instrumented frame";
#endif
    EXPECT_EQ(coro::sync_wait(chain(100'000)), 7);
}

TEST(Task, SecondAwaitThrowsLogicError) {
    reset_started();
    EXPECT_THROW(static_cast<void>(coro::sync_wait(await_same_task_twice())),
                 std::logic_error);
}

TEST(Task, EmptyTaskAwaitThrowsLogicError) {
    EXPECT_THROW(static_cast<void>(coro::sync_wait(await_empty_task())),
                 std::logic_error);
}

TEST(Task, ComposesWithWaitAllAndFmap) {
    reset_started();
    auto [a, b] = coro::sync_wait(coro::wait_all(
        val(2) | coro::fmap([](int x) {
            return x * 10;
        }),
        val(3)));
    EXPECT_EQ(a, 20);
    EXPECT_EQ(b, 3);
    EXPECT_EQ(start_count(), 2);
}

// A task<T&> stores the address of what the body co_returned, so binding that
// to a temporary would dangle the moment the co_return statement ends. Value
// results are unaffected -- they are moved into the slot, not pointed at.
TEST(Task, ReferenceResultRejectsTemporaries) {
    static_assert(can_co_return<int, int>, "a value result accepts a prvalue");
    static_assert(can_co_return<long long, int>, "a value result accepts a converted prvalue");
    static_assert(can_co_return<int&, int&>, "a reference result accepts an lvalue");
    static_assert(can_co_return<const int&, const int&>, "a const reference result accepts an lvalue");

    static_assert(!can_co_return<const int&, int>,
                  "a reference result must reject a prvalue: the temporary dies too early");
    static_assert(!can_co_return<int&, int>,
                  "likewise for a non-const reference result");
    SUCCEED();
}

// get() drives the body on the calling thread, so it can only finish a body
// that never suspends on external work. One that does suspend is reported as
// exactly that -- not as "finished without a result", which describes a
// different bug, and not as success.
TEST(Task, GetOnASuspendedBodyReportsTheSuspension) {
    std::coroutine_handle<> held;
    try {
        static_cast<void>(parks_then_returns(held).get());
        FAIL() << "get() returned from a body that never finished";
    } catch (const std::logic_error& e) {
        EXPECT_NE(std::string_view{e.what()}.find("suspended"), std::string_view::npos) << e.what();
    }
    ASSERT_TRUE(held);
    held.destroy();
}

TEST(Task, VoidGetOnASuspendedBodyThrows) {
    std::coroutine_handle<> held;
    bool destroyed = false;
    EXPECT_THROW(parks_on_an_executor(held, destroyed).get(), std::logic_error);
    ASSERT_TRUE(held);
    held.destroy();
}

// The throw must not free the frame on its way out: whatever the body
// suspended on still holds the handle and will resume it.
TEST(Task, GetOnASuspendedBodyLeavesTheFrameToItsExecutor) {
    std::coroutine_handle<> held;
    bool destroyed = false;
    EXPECT_THROW(parks_on_an_executor(held, destroyed).get(), std::logic_error);
    EXPECT_FALSE(destroyed);
    ASSERT_TRUE(held);
    held.destroy();
    EXPECT_TRUE(destroyed);
}

TEST(Task, ReleaseGivesUpTheFrameUndestroyed) {
    std::coroutine_handle<> held;
    bool destroyed = false;
    {
        auto t = parks_on_an_executor(held, destroyed);
        t.start();
        const auto frame = t.release();
        EXPECT_FALSE(t);
        EXPECT_EQ(frame.address(), held.address());
    }
    EXPECT_FALSE(destroyed);
    held.destroy();
    EXPECT_TRUE(destroyed);
}
