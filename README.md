<div align="center">

# owl

**Header-only C++23 HTTP framework on libh2o**

Routes and extractors are checked at compile time.<br>
Coroutine handlers stay on the event loop.

[![CI](https://github.com/owl-cxx/owl/actions/workflows/ci.yml/badge.svg)](https://github.com/owl-cxx/owl/actions/workflows/ci.yml)
[![Linux](https://img.shields.io/badge/Linux-GCC%2014-FCC624?logo=linux&logoColor=black)](CONTRIBUTING.md#build)
[![macOS](https://img.shields.io/badge/macOS-Apple%20clang-000000?logo=apple&logoColor=white)](CONTRIBUTING.md#build)
[![C++](https://img.shields.io/badge/C%2B%2B-23-00599C?logo=cplusplus&logoColor=white)](https://en.cppreference.com/w/cpp/23)
[![CMake](https://img.shields.io/badge/CMake-4.3-064F8C?logo=cmake&logoColor=white)](#install)
[![header-only](https://img.shields.io/badge/header--only-yes-success)](#)
[![License](https://img.shields.io/badge/license-MIT-blue)](LICENSE)
[![Telegram](https://img.shields.io/badge/Telegram-owl__cxx-26A5E4?logo=telegram&logoColor=white)](https://t.me/owl_cxx)
[![Discord](https://img.shields.io/badge/Discord-join-5865F2?logo=discord&logoColor=white)](https://discord.gg/RxdpFxb65j)

[Libraries](#libraries) · [Quick start](#quick-start) · [Performance](#performance) · [Stability](#stability) · [Install](#install) · [Roadmap](ROADMAP.md) · [Contributing](#contributing)

</div>

**Status:** early — APIs will move. **License:** MIT. **Build:** see [Install](#install).
**Want to help:** see [CONTRIBUTING.md](CONTRIBUTING.md) and the
[good first issue](https://github.com/owl-cxx/owl/labels/good%20first%20issue) label.

```cpp
#include <owl/owl.h>

struct AppState final {};

owl::Response ping(owl::RequestView) {
    return owl::Response::ok("pong");
}

int main() {
    auto router = owl::Router<AppState>::make()
                  .route<"/ping">(owl::get(ping));

    owl::Server<AppState>::builder()
        .router(std::move(router))
        .config({.port = 8080})
        .build_with(std::make_shared<AppState>())
        .start();
}
```

## Libraries

|                                        | Target            | Include                     | One-liner                                                                              |
|----------------------------------------|-------------------|-----------------------------|----------------------------------------------------------------------------------------|
| [**owl**](owl/README.md)               | `owl::owl`        | `<owl/owl.h>`               | Typed routes on libh2o; coroutine handlers stay on the event loop                      |
| [**coro**](coro/README.md)             | `owl::coro`       | `<coro/coro.h>`             | Lazy tasks, generators, schedulers, an I/O reactor                                     |
| [**fstr**](fstr/README.md)             | `owl::fstr`       | `<fstr/fstr.h>`             | String literals as structural NTTPs                                                    |
| [**prometheus**](prometheus/README.md) | `owl::prometheus` | `<prometheus/prometheus.h>` | Counters, gauges, histograms, HTTP RED; standalone; `-DOWL_ENABLE_PROMETHEUS=ON`       |
| [**sql**](sql/README.md)               | `owl::sql`        | `<sql/sql.h>`               | Async SQLite (on by default) and Postgres (`-DOWL_ENABLE_POSTGRESQL=ON`) for handlers  |
| [**redis**](redis/README.md)           | `owl::redis`      | `<redis/redis.h>`           | Async Redis for handlers: pipelined commands, pub/sub streams; `-DOWL_ENABLE_REDIS=ON` |

`owl::owl` pulls `owl::coro`, `owl::fstr`, `libh2o-evloop`, nlohmann_json, OpenSSL, and zlib. `owl::coro` pulls Threads. `owl::fstr` stands alone. `owl::prometheus` stands alone; with `-DOWL_ENABLE_PROMETHEUS=ON` it is `owl::owl` that pulls it, and dispatch records HTTP RED automatically. `owl::sql` pulls `owl::coro`, `owl::fstr`, and sqlite3 and/or libpq per option; with either driver on (sqlite is, unless `-DOWL_ENABLE_SQLITE=OFF`), `owl::owl` pulls it and the server wires per-worker pools. `owl::redis` pulls `owl::coro` and hiredis; with `-DOWL_ENABLE_REDIS=ON`, `owl::owl` pulls it and the server wires a per-worker client.

Each library lives in `include/<name>/` so the prefix is part of the include. Public headers are `#pragma once`.

## Quick start

A handler is a free function. Parameters are extractors; the route pattern is checked against them at compile time.

```cpp
struct AppState { int hits = 0; };

owl::Response hello(owl::PathView<"name"> name) {
    return owl::Response::ok(std::format("hello {}", name.value));
}

coro::task<owl::Response> hits(owl::State<AppState> app) {
    co_return owl::Response::json(std::format(R"({{"hits":{}}})", ++app->hits));
}

auto v1 = owl::Router<AppState>::make()
          .route<"/hits">(owl::get(hits));

auto router = owl::Router<AppState>::make()
              .nest<"/api/v1">(std::move(v1))
              .route<"/hello/{name}">(owl::get(hello));

owl::Server<AppState>::builder()
    .router(std::move(router))
    .config({.port = 8080})
    .build_with(std::make_shared<AppState>());
```

State is bound on `Server<AppState>` via `build_with`. `Router<AppState>` and `Server<AppState>` share the state type, `nest` only takes the same `S`, and a handler naming `State<T>` for another `T` is a compile error, not a runtime 500.

A small REST API -- register, login, posts on postgres, sessions on redis -- lives in [`examples/rest`](examples/rest/README.md), a standalone CMake project that consumes owl the way an application does, with a Dockerfile, a compose file, and a monkey test. WebSocket echo, rooms, and a shared chat page live in [`examples/ws`](examples/ws/README.md).

## Performance

owl is a layer over h2o, so the first question is what that layer costs. On
the same two small responses, with four workers each, owl serves 93–94% of the
requests a server written straight against the same libh2o does, and is level
with [Drogon](https://github.com/drogonframework/drogon) on throughput, with
lower tail latency:

| `GET /plaintext`, 400 connections | Requests/s | p50 | p99 |
|---|---:|---:|---:|
| raw h2o | 819,000 | 0.32 ms | 1.07 ms |
| **owl** | **772,000** | **0.35 ms** | **1.26 ms** |
| Drogon 1.9.14 | 761,000 | 0.41 ms | 1.56 ms |

Every number is the median of three rounds in a Docker VM on a laptop, with the
server and `wrk` pinned to separate vCPUs. The full table, what it does and does
not measure, and the script that reproduces it are in
[`owl/bench`](owl/bench/README.md).

The REST example in Docker on a laptop -- four workers, `wrk` with 64
connections on the same VM, postgres and redis beside it -- answers about
670,000 requests a second when a request ends in the router, 80,000 for a
postgres point read, and 34,000 for a write that checks a redis session
first. The method, the table and how to repeat it are in
[`examples/rest`](examples/rest/README.md#benchmark). It is one measurement on
one machine: read it as an order of magnitude.

A handler whose client goes away is cancelled by destroying its coroutine,
on whatever it is waiting -- a timer, a query, a Redis reply, the children
of a `when_all` -- and one that is on another thread at that moment is
destroyed when it comes back rather than resumed.
[When the client goes away](owl/README.md#when-the-client-goes-away) has the
one rule that asks something of a handler.

## Stability

Early. APIs move between commits, there are no tagged releases, and none
of this has run in production. Do not ship this. If you depend on it anyway,
pin a commit.

## Install

CMake **4.3**, C++23.

### `add_subdirectory`

```cmake
add_subdirectory(path/to/owl)

target_link_libraries(app PRIVATE owl::owl)     # web: pulls coro, fstr, h2o
# target_link_libraries(app PRIVATE owl::coro)  # tasks only
# target_link_libraries(app PRIVATE owl::fstr)  # NTTPs only
# target_link_libraries(app PRIVATE owl::prometheus)  # needs -DOWL_ENABLE_PROMETHEUS=ON
# target_link_libraries(app PRIVATE owl::sql)  # sqlite by default; -DOWL_ENABLE_POSTGRESQL=ON adds postgres
# target_link_libraries(app PRIVATE owl::redis)  # needs -DOWL_ENABLE_REDIS=ON
```

### `make install`

```sh
cmake -S . -B build
cmake --build build
cmake --install build          # Makefile generators: make -C build install
# cmake --install build --prefix ~/.local
```

Headers land in `<prefix>/include/{owl,coro,fstr}/` (and `prometheus/`, `sql/`, `redis/` if enabled). Then:

```cmake
find_package(owl REQUIRED)
target_link_libraries(app PRIVATE owl::owl)
```

A custom prefix needs `CMAKE_PREFIX_PATH`.

```cpp
#include <owl/owl.h>     // or <coro/coro.h> / <fstr/fstr.h> / <prometheus/prometheus.h>
```

`owl::owl` needs these on the machine (found via CMake / pkg-config):

|                 |                                                                                                              |
|-----------------|--------------------------------------------------------------------------------------------------------------|
| `libh2o-evloop` | pkg-config `libh2o-evloop`, built with `H2O_USE_LIBUV=0`                                                     |
| OpenSSL         | `find_package(OpenSSL)` — on macOS, `brew install openssl@3`                                                 |
| zlib            | `find_package(ZLIB)`                                                                                         |
| nlohmann_json   | FetchContent when using `add_subdirectory`; `find_package` after install                                     |
| libpq           | `find_package(PostgreSQL)` for `-DOWL_ENABLE_POSTGRESQL=ON`; on macOS, `brew install libpq`                  |
| sqlite3         | `find_package(SQLite3)`, on by default (`-DOWL_ENABLE_SQLITE=OFF` drops it); on macOS, `brew install sqlite` |

`owl::coro` needs Threads. `owl::fstr` needs nothing.

## Contributing

Tests, bug reports, documentation and portability fixes are always welcome.
Larger API changes are best raised first in an issue or in
[Telegram](https://t.me/owl_cxx) / [Discord](https://discord.gg/RxdpFxb65j),
because the layering rules are load-bearing and a wide patch is painful to
revise after the fact.

[CONTRIBUTING.md](CONTRIBUTING.md) covers the build, the test suite, the
layering and `detail/` rules, and the commit style. Issues tagged
[good first issue](https://github.com/owl-cxx/owl/labels/good%20first%20issue)
are self-contained and have a clear definition of done. [ROADMAP.md](ROADMAP.md) has what is
being worked on, what is next, and what is deliberately not planned.

## License

MIT — see [LICENSE](LICENSE).
