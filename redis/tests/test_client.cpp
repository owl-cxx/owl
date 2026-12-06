#include <gtest/gtest.h>

#include <chrono>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

#include <coro/algo/when_all.h>
#include <coro/io/reactor.h>
#include <coro/io/reactor_ref.h>
#include <coro/run/sync_wait.h>
#include <coro/task.h>

#include <redis/client.h>
#include <redis/config.h>
#include <redis/error.h>
#include <redis/reply.h>

#include "support/fake_server.h"
#include "support/fixture.h"
#include "support/resp.h"

using namespace std::chrono_literals;
using namespace redis_test;

namespace {

    using result = std::expected<redis::reply, redis::error>;

    coro::task<result> run(const redis::client& c, const std::vector<std::string_view> argv) {
        co_return co_await c.try_command(argv);
    }

    // Started by hand and left to finish on the reactor, so a test can
    // destroy one mid-flight and still see how the others end.
    coro::task<> into(const redis::client& c, const std::vector<std::string_view> argv, std::optional<result>& out) {
        out.emplace(co_await c.try_command(argv));
    }

    std::string status(const result& r) {
        if (r) return r->as<std::string>();
        return "<" + std::string{redis::to_string(r.error().kind())} + ": " + r.error().what() + ">";
    }
}

TEST(Client, FirstCommandOpensLazilyAndCloseDropsTheConnection) {
    fake_server srv{{script{expect{hello}, send_bytes{hello_ok}, expect{ping}, send_bytes{pong}, expect_eof{}}}};
    fixture fx;
    redis::client c{{.port = srv.port()}, fx.io};
    EXPECT_FALSE(c.connected());
    coro::sync_wait([&]() -> coro::task<> {
        const auto r = co_await run(c, {"PING"});
        EXPECT_EQ(status(r), "PONG");
        EXPECT_TRUE(c.connected());
        EXPECT_EQ(c.in_flight(), 0u);
    }());
    c.close();
    EXPECT_FALSE(c.connected());
    srv.join();
}

TEST(Client, PipelinesConcurrentCommandsAndAnswersInOrder) {
    fake_server srv{{script{
        expect{hello}, send_bytes{hello_ok}, expect{ping}, send_bytes{pong},
        expect{cmd({"GET", "a"}) + cmd({"GET", "b"})}, send_bytes{"$1\r\n1\r\n$1\r\n2\r\n"},
        expect_eof{}}}};
    fixture fx;
    redis::client c{{.port = srv.port()}, fx.io};
    coro::sync_wait([&]() -> coro::task<> {
        (void)co_await run(c, {"PING"});
        const auto [a, b] = co_await coro::when_all(run(c, {"GET", "a"}), run(c, {"GET", "b"}));
        EXPECT_EQ(status(a), "1");
        EXPECT_EQ(status(b), "2");
        EXPECT_EQ(c.in_flight(), 0u);
    }());
    c.close();
    srv.join();
}

// Three or more pipelined replies buffered at once: the head passes the
// baton from inside a drain loop, which is where a waiter sitting in two
// queues on one link loses the rest of the FIFO.
TEST(Client, FourPipelinedCommandsWithRepliesBufferedTogether) {
    fake_server srv{{script{
        expect{hello}, send_bytes{hello_ok}, expect{ping}, send_bytes{pong},
        expect{cmd({"GET", "a"}) + cmd({"GET", "b"}) + cmd({"GET", "c"}) + cmd({"GET", "d"})},
        send_bytes{"$1\r\n1\r\n$1\r\n2\r\n$1\r\n3\r\n$1\r\n4\r\n"},
        expect_eof{}}}};
    fixture fx;
    redis::client c{{.port = srv.port()}, fx.io};
    coro::sync_wait([&]() -> coro::task<> {
        (void)co_await run(c, {"PING"});
        const auto [a, b, cc, d] = co_await coro::when_all(run(c, {"GET", "a"}), run(c, {"GET", "b"}), run(c, {"GET", "c"}), run(c, {"GET", "d"}));
        EXPECT_EQ(status(a), "1");
        EXPECT_EQ(status(b), "2");
        EXPECT_EQ(status(cc), "3");
        EXPECT_EQ(status(d), "4");
        EXPECT_EQ(c.in_flight(), 0u);
    }());
    c.close();
    srv.join();
}

TEST(Client, CallersArrivingWhileOpeningAllComplete) {
    fake_server srv{{script{expect{hello}, send_bytes{hello_ok}, expect{ping + ping}, send_bytes{pong + pong}, expect_eof{}}}};
    fixture fx;
    redis::client c{{.port = srv.port()}, fx.io};
    coro::sync_wait([&]() -> coro::task<> {
        co_await fx.hop();
        const auto [a, b] = co_await coro::when_all(run(c, {"PING"}), run(c, {"PING"}));
        EXPECT_EQ(status(a), "PONG");
        EXPECT_EQ(status(b), "PONG");
    }());
    c.close();
    srv.join();
}

TEST(Client, CommandErrorKeepsTheConnection) {
    fake_server srv{{script{
        expect{hello}, send_bytes{hello_ok},
        expect{cmd({"INCR", "k"})}, send_bytes{"-WRONGTYPE Operation against a key holding the wrong kind of value\r\n"},
        expect{ping}, send_bytes{pong},
        expect_eof{}}}};
    fixture fx;
    redis::client c{{.port = srv.port()}, fx.io};
    coro::sync_wait([&]() -> coro::task<> {
        const auto r = co_await run(c, {"INCR", "k"});
        EXPECT_FALSE(r.has_value());
        if (!r) {
            EXPECT_EQ(r.error().kind(), redis::error_kind::command);
            EXPECT_EQ(r.error().prefix(), "WRONGTYPE");
        }
        EXPECT_TRUE(c.connected());
        EXPECT_EQ(status(co_await run(c, {"PING"})), "PONG");
    }());
    c.close();
    srv.join();
}

TEST(Client, PushOnTheCommandConnectionIsDropped) {
    fake_server srv{{script{
        expect{hello}, send_bytes{hello_ok},
        expect{ping}, send_bytes{">2\r\n$10\r\ninvalidate\r\n$1\r\nk\r\n" + pong},
        expect_eof{}}}};
    fixture fx;
    redis::client c{{.port = srv.port()}, fx.io};
    coro::sync_wait([&]() -> coro::task<> {
        EXPECT_EQ(status(co_await run(c, {"PING"})), "PONG");
    }());
    c.close();
    srv.join();
}

TEST(Client, EofFailsEveryInFlightCommandAndTheNextReconnects) {
    fake_server srv{{
        script{expect{hello}, send_bytes{hello_ok}, expect{ping}, send_bytes{pong}, expect{cmd({"GET", "a"}) + cmd({"GET", "b"})}, close_now{}},
        script{expect{hello}, send_bytes{hello_ok}, expect{ping}, send_bytes{pong}, expect_eof{}}}};
    fixture fx;
    redis::client c{{.port = srv.port()}, fx.io};
    coro::sync_wait([&]() -> coro::task<> {
        (void)co_await run(c, {"PING"});
        const auto [a, b] = co_await coro::when_all(run(c, {"GET", "a"}), run(c, {"GET", "b"}));
        EXPECT_FALSE(a.has_value());
        if (!a) EXPECT_EQ(a.error().kind(), redis::error_kind::connection);
        EXPECT_FALSE(b.has_value());
        if (!b) {
            EXPECT_EQ(b.error().kind(), redis::error_kind::connection);
            EXPECT_TRUE(std::string_view{b.error().what()}.starts_with("connection dropped"));
        }
        EXPECT_FALSE(c.connected());
        EXPECT_EQ(c.in_flight(), 0u);
        EXPECT_EQ(status(co_await run(c, {"PING"})), "PONG");
        EXPECT_TRUE(c.connected());
    }());
    c.close();
    srv.join();
}

TEST(Client, TimeoutFailsTheHeadAndDropsTheRest) {
    fake_server srv{{script{
        expect{hello}, send_bytes{hello_ok}, expect{ping}, send_bytes{pong},
        expect{cmd({"GET", "a"}) + cmd({"GET", "b"})}, sleep_for{400ms}, close_now{}}}};
    fixture fx;
    redis::client c{{.port = srv.port(), .command_timeout = 100ms}, fx.io};
    coro::sync_wait([&]() -> coro::task<> {
        (void)co_await run(c, {"PING"});
        const auto [a, b] = co_await coro::when_all(run(c, {"GET", "a"}), run(c, {"GET", "b"}));
        EXPECT_FALSE(a.has_value());
        if (!a) EXPECT_EQ(a.error().kind(), redis::error_kind::timeout);
        EXPECT_FALSE(b.has_value());
        if (!b) EXPECT_EQ(b.error().kind(), redis::error_kind::connection);
        EXPECT_FALSE(c.connected());
    }());
    srv.join();
}

TEST(Client, CloseRefusesNewCommandsAndLetsInFlightFinish) {
    fake_server srv{{script{
        expect{hello}, send_bytes{hello_ok},
        expect{cmd({"GET", "a"})}, sleep_for{200ms}, send_bytes{"$1\r\n1\r\n"},
        expect_eof{}}}};
    fixture fx;
    redis::client c{{.port = srv.port()}, fx.io};
    coro::sync_wait([&]() -> coro::task<> {
        co_await fx.hop();
        auto closer = [&]() -> coro::task<> {
            (void)co_await fx.reactor.sleep(50ms);
            EXPECT_EQ(c.in_flight(), 1u);
            c.close();
            const auto refused = co_await run(c, {"PING"});
            EXPECT_FALSE(refused.has_value());
            if (!refused) EXPECT_EQ(refused.error().kind(), redis::error_kind::closed);
        };
        const auto results = co_await coro::when_all(run(c, {"GET", "a"}), closer());
        EXPECT_EQ(status(std::get<0>(results)), "1");
        EXPECT_FALSE(c.connected());
    }());
    srv.join();
}

TEST(Client, CloseFailsCallersParkedOnConnect) {
    fake_server srv{{script{expect{hello}, sleep_for{150ms}, send_bytes{hello_ok}, expect_eof{}}}};
    fixture fx;
    redis::client c{{.port = srv.port()}, fx.io};
    coro::sync_wait([&]() -> coro::task<> {
        co_await fx.hop();
        auto closer = [&]() -> coro::task<> {
            (void)co_await fx.reactor.sleep(30ms);
            c.close();
        };
        const auto results = co_await coro::when_all(run(c, {"PING"}), run(c, {"PING"}), closer());
        for (const result* r : {&std::get<0>(results), &std::get<1>(results)}) {
            EXPECT_FALSE(r->has_value());
            if (!r->has_value()) EXPECT_EQ(r->error().kind(), redis::error_kind::closed);
        }
        EXPECT_FALSE(c.connected());
    }());
    srv.join();
}

TEST(Client, RefusedConnectionIsConnect) {
    fixture fx;
    redis::client c{{.port = 1, .connect_timeout = 2000ms}, fx.io};
    coro::sync_wait([&]() -> coro::task<> {
        const auto r = co_await run(c, {"PING"});
        EXPECT_FALSE(r.has_value());
        if (!r) EXPECT_EQ(r.error().kind(), redis::error_kind::connect);
        EXPECT_FALSE(c.connected());
        EXPECT_EQ(c.in_flight(), 0u);
    }());
}

// A caller destroyed while it waits behind the head -- its request was
// disposed -- has a command on the wire. Its reply is skipped by the
// waiter behind it, and nobody else notices.
TEST(Client, AWaiterDestroyedMidFlightHasItsReplySkipped) {
    fake_server srv{{script{
        expect{hello}, send_bytes{hello_ok}, expect{ping}, send_bytes{pong},
        expect{cmd({"GET", "a"})}, send_bytes{"$1\r\n1\r\n"},
        expect{cmd({"GET", "b"}) + cmd({"GET", "c"})}, send_bytes{"$1\r\n2\r\n$1\r\n3\r\n"},
        expect_eof{}}}};
    fixture fx;
    redis::client c{{.port = srv.port()}, fx.io};
    coro::sync_wait([&]() -> coro::task<> {
        (void)co_await run(c, {"PING"});
        std::optional<result> ra, rb, rc;
        auto a = into(c, {"GET", "a"}, ra);
        auto b = into(c, {"GET", "b"}, rb);
        auto cc = into(c, {"GET", "c"}, rc);
        a.start();
        b.start();
        cc.start();
        EXPECT_EQ(c.in_flight(), 3u);

        b = {};
        EXPECT_EQ(c.in_flight(), 2u);
        while (!rc) co_await fx.hop();
        EXPECT_EQ(status(*ra), "1");
        EXPECT_FALSE(rb);
        EXPECT_EQ(status(*rc), "3");
        EXPECT_TRUE(c.connected());
        EXPECT_EQ(c.in_flight(), 0u);
    }());
    c.close();
    srv.join();
}

// The same with nobody queued behind: the reply is owed by the client, and
// the next command to arrive skips it.
TEST(Client, ALastWaiterDestroyedMidFlightIsSkippedByTheNextCommand) {
    fake_server srv{{script{
        expect{hello}, send_bytes{hello_ok}, expect{ping}, send_bytes{pong},
        expect{cmd({"GET", "a"})}, send_bytes{"$1\r\n1\r\n"},
        expect{cmd({"GET", "b"}) + cmd({"GET", "c"})}, send_bytes{"$1\r\n2\r\n$1\r\n3\r\n"},
        expect_eof{}}}};
    fixture fx;
    redis::client c{{.port = srv.port()}, fx.io};
    coro::sync_wait([&]() -> coro::task<> {
        (void)co_await run(c, {"PING"});
        std::optional<result> ra, rb;
        auto a = into(c, {"GET", "a"}, ra);
        auto b = into(c, {"GET", "b"}, rb);
        a.start();
        b.start();
        b = {};
        while (!ra) co_await fx.hop();
        EXPECT_EQ(status(*ra), "1");

        const auto r = co_await run(c, {"GET", "c"});
        EXPECT_EQ(status(r), "3");
        EXPECT_TRUE(c.connected());
    }());
    c.close();
    srv.join();
}

// A caller destroyed while it waits for someone else's connect must leave
// the connect queue, or the opener wakes a frame that is gone.
TEST(Client, AWaiterDestroyedWhileParkedOnConnectIsForgotten) {
    fake_server srv{{script{expect{hello}, sleep_for{50ms}, send_bytes{hello_ok}, expect{ping}, send_bytes{pong}, expect_eof{}}}};
    fixture fx;
    redis::client c{{.port = srv.port()}, fx.io};
    coro::sync_wait([&]() -> coro::task<> {
        co_await fx.hop();
        std::optional<result> ra, rb;
        auto a = into(c, {"PING"}, ra);
        auto b = into(c, {"PING"}, rb);
        a.start();
        b.start();
        b = {};
        while (!ra) co_await fx.hop();
        EXPECT_EQ(status(*ra), "PONG");
        EXPECT_FALSE(rb);
    }());
    c.close();
    srv.join();
}

// The opener itself destroyed mid-connect: its half-open connection goes
// with it, and the caller parked behind it opens one of its own.
TEST(Client, AnOpenerDestroyedMidConnectHandsTheConnectOn) {
    fake_server srv{{script{expect{hello}, expect_eof{}},
                     script{expect{hello}, send_bytes{hello_ok}, expect{ping}, send_bytes{pong}, expect_eof{}}}};
    fixture fx;
    redis::client c{{.port = srv.port()}, fx.io};
    coro::sync_wait([&]() -> coro::task<> {
        co_await fx.hop();
        std::optional<result> ra, rb;
        auto a = into(c, {"PING"}, ra);
        auto b = into(c, {"PING"}, rb);
        a.start();
        b.start();
        (void)co_await fx.reactor.sleep(20ms);
        a = {};
        while (!rb) co_await fx.hop();
        EXPECT_FALSE(ra);
        EXPECT_EQ(status(*rb), "PONG");
        EXPECT_TRUE(c.connected());
    }());
    c.close();
    srv.join();
}
