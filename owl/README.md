<div align="center">

# owl

**Header-only C++23 web framework on libh2o**

Typed handler parameters, a compile-time-validated route trie, and
coroutine handlers that never leave the event loop.

[![C++](https://img.shields.io/badge/C%2B%2B-23-00599C?logo=cplusplus&logoColor=white)](https://en.cppreference.com/w/cpp/23)
[![CMake](https://img.shields.io/badge/target-owl::owl-064F8C?logo=cmake&logoColor=white)](#)
[![header-only](https://img.shields.io/badge/header--only-yes-success)](#)

[Handlers](#handlers) · [Responses](#responses) · [Extractors](#extractors) · [State](#state) · [Middleware](#middleware) · [WebSocket](#websocket) · [Server](#server) · [Layout](#layout) · [Roadmap](#roadmap)

</div>

> [!WARNING]
> Part of [owl](../README.md). Early. Not production-ready.

```cpp
#include <owl/owl.h>

owl::Response ping(owl::RequestView) {
    return owl::Response::ok("pong");
}

owl::Response hello(owl::RequestView, owl::PathView<"name"> name) {
    return owl::Response::ok(std::format("hello {}", name.value));
}

struct AppState final {};

auto router = owl::Router<AppState>::make()
              .route<"/ping">(owl::get(ping))
              .route<"/hello/{name}">(owl::get(hello));
```

Link `owl::owl`. Pulls `libh2o-evloop`, libwslay, `owl::coro`, `owl::fstr`, nlohmann_json, OpenSSL, and zlib.

## Handlers

A handler is any free function returning `owl::Response`, or `coro::task` of one. Its parameters are extracted from the request; the route pattern is checked against them at compile time, so asking for a path parameter the pattern does not declare is a build error, not a 404.

```cpp
coro::task<owl::Response> calc(const owl::loop_scheduler& loop, owl::Path<"n", int> n) {
    co_await loop.schedule();
    co_return owl::Response::ok(std::format("{}", n.value * 2));
}
```

### When the client goes away

A request can end before its handler does: an HTTP/2 client resets the stream, or the connection closes. owl cancels the handler by destroying its coroutine where it is suspended, so locals are destroyed and nothing after the `co_await` runs. Everything owl hands a handler is safe to be waiting on when that happens — a timer, a pool checkout, a query, a Redis command. A handler that has hopped to another thread (`pool.schedule()`, a sqlite query) cannot be destroyed from the loop; it finishes what it is doing there and is destroyed when it hops back, without being resumed.

The same holds inside `coro::when_all` and `coro::when_any`. Children parked on the loop are destroyed with the request; a child on another thread is waited for, and the handler goes when the last one is back. A child that leaves the loop has to return to it before it finishes — everything owl ships does, and `coro::resume_on(loop)` does it for your own pool work.

One rule follows: the request's memory is gone at that moment, so **copy what your own code on another thread needs** before hopping. A `PathView` or `BodyView` read on a pool thread is a view into a request that may no longer exist. Passing one to a query is fine: the sqlite driver, the only one that leaves the loop, copies its arguments before it goes.

## Responses

`Response` is untyped so middleware can `co_await next()` and return the same object. Factories fix status and body together: `ok`, `json`, `body`, `stream`, `sse`, `error`, `no_content`, `redirect`. Headers chain on afterwards.

```cpp
owl::Response login(owl::RequestView) {
    return owl::Response::ok("ok")
           .header("x-trace", trace_id)
           .set_cookie({.name = "sid", .value = token, .http_only = true});
}
```

A header is one entry whatever case it is named in, so `.header("Content-Type", …)` replaces the type a factory set instead of sending a second field. Headers go out in the order they were first set. A name that is not a token, or a value containing CR, LF or NUL, throws `std::invalid_argument` — left alone, that becomes a 500, which is the right answer to a `redirect` built from hostile input. A `stream` or `sse` body whose generator throws ends the response in error (the client sees it cut short) because the headers have already gone.

`set_cookie` appends instead of replacing, because `Set-Cookie` is the one response header that legitimately repeats. `sse()` frames each chunk as `data: …\n\n` and sets `cache-control: no-cache`. It does not send `Connection` — that header is hop-by-hop and belongs to h2o.

## Extractors

| Parameter                            | Source                                                             | Missing / malformed |
|--------------------------------------|--------------------------------------------------------------------|---------------------|
| `RequestView`                        | the request itself                                                 | —                   |
| `PathView<"n">` / `Path<"n", T>`     | path segment                                                       | 404                 |
| `QueryView<"q">` / `Query<"q", T>`   | query string                                                       | 400                 |
| `HeaderView<"h">` / `Header<"h", T>` | header                                                             | 400                 |
| `CookieView<"c">` / `Cookie<"c", T>` | cookie, searched across every `cookie` field                       | 400                 |
| `BodyView`                           | raw body                                                           | —                   |
| `Json<T>`                            | JSON body                                                          | 415 / 400 / 422     |
| `State<T>`                           | router state                                                       | 500                 |
| `loop_scheduler`                     | the worker's event loop, bound with no copy when taken as `const&` | 500                 |
| `const sql::pool<sql::psql>&`        | the worker's postgres pool (`-DOWL_ENABLE_POSTGRESQL=ON`)          | 500                 |
| `const sql::pool<sql::sqlite>&`      | the worker's sqlite pool (on by default)                           | 500                 |
| `const redis::client&`               | the worker's Redis client (`-DOWL_ENABLE_REDIS=ON`)                | 500                 |

Cookie names are case-sensitive. The lookup walks every `cookie` field because an HTTP/2 client may split the cookie string into several (RFC 9113 §8.2.3), and `Request::cookie(name)` is the same lookup for a custom extractor. `owl::cookie`, lower-case, is the `Set-Cookie` side.

A custom extractor is one `FromContext` specialization — the built-ins in `extract/from_context.h` are the same protocol, and make good reference. The parameter type is the value the handler receives; the specialization answers either that value or a `KickToken`, which carries any status, so `401` needs no special support:

```cpp
struct Bearer {
    std::string_view token;
};

template <>
struct owl::FromContext<Bearer> {
        template <typename S>
        std::expected<Bearer, owl::KickToken> operator()(const owl::Context<S>&, const owl::Request& req) const {
        const auto auth = req.header("authorization");  // header names match case-insensitively
        if (!auth || !auth->starts_with("Bearer ")) {
            return std::unexpected(owl::KickToken{"missing bearer token", 401});
        }
        return Bearer{auth->substr(7)};
    }
};

owl::Response whoami(Bearer token) {
    return owl::Response::ok(std::string{token.token});
}

struct AppState final {};

auto router = owl::Router<AppState>::make()
              .route<"/whoami">(owl::get(whoami));
```

The `std::unexpected` wrap is mandatory — `std::expected` converts from `std::unexpected<KickToken>`, never from a bare error. The token is a view into the request's header table, which outlives the handler, so no copy is needed. Declare the specialization in a header of yours next to the type and include it before the route that uses it: the handler's parameters are checked where the route is declared, so a specialization that is not visible yet is a build error, not a runtime surprise.

## State

State is bound once, at the end:

```cpp
struct AppState { int hits = 0; };

owl::Response hits(owl::State<AppState> app) {
    return owl::Response::json(std::format(R"({{"hits":{}}})", ++app->hits));
}

auto v1 = owl::Router<AppState>::make()
          .route<"/hits">(owl::get(hits));

auto router = owl::Router<AppState>::make()
              .nest<"/api/v1">(std::move(v1))
              .route<"/hits">(owl::get(hits));

owl::Server<AppState>::builder()
    .router(std::move(router))
    .config({.port = 8080})
    .build_with(std::make_shared<AppState>());
```

State is bound on `Server<AppState>` via `build_with`, so a server that never got its state fails to compile rather than at startup. `Router<S>` and `Server<S>` share `S`; a handler naming `State<T>` for any other `T` is a compile error. `nest` only accepts the same `S`.

## Middleware

A middleware coroutine takes `const Request&` and `Next<S>`, optionally `const Context<S>&` when it needs state, and returns `task<Response>`. Call `next` to continue; return a response to kick. Headers apply on the way out.

```cpp
coro::task<owl::Response> timing(const owl::Request& req, owl::Next<AppState> next) {
    const auto start = std::chrono::steady_clock::now();
    owl::Response res = co_await next(req);
    res.header("x-elapsed-ms", std::to_string(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - start).count()));
    co_return std::move(res);
}

auto router = owl::Router<AppState>::make()
              .layer(timing)
              .route<"/ping">(owl::get(ping));
```

`Server::Builder::layer` is the outermost chain (MatchedChains slot 0). Nested `Router::layer` runs only under that prefix.

A nested router's layers belong to the prefix it is nested at, not to the router object. Every route under that prefix runs through them, whichever router registered it: a second router nested at the same prefix, or a route the parent registers there directly. `nest<"/">` therefore puts the nested router's layers on every route of the parent. A prefix that carries layers also owns the paths under it: a request there that matches none of its routes is a 404 or 405, and is not handed to a parameter route outside the prefix (`/{id}/stats` does not answer `/admin/stats` when `/admin` is guarded), which would serve it without those layers.

Layers run only when a route matched. A path nobody registered is answered 404, and a registered path asked for a method it lacks 405 with `Allow`, both before any chain runs. Two methods are answered without being registered. HEAD goes to the route's GET handler, through its layers, and h2o sends the headers without the body (RFC 9110 §9.3.2); `.head(h)` overrides it. OPTIONS is answered by the route itself with `204` and `Allow` (RFC 9110 §9.3.7), through its layers, unless it registered `.options(h)` of its own. That is what lets a CORS preflight reach a layer at all. Its `Allow` is the one a 405 on that path would carry: every method the path answers, those of a parameter route beside it included. A method chain starts with any of `owl::get`, `post`, `put`, `del`, `patch`, `head` or `options`.

### CORS

`owl::cors` is a layer. Put it outermost, so a preflight is answered before an auth layer can 401 an OPTIONS that by design carries no credentials.

```cpp
auto router = owl::Router<AppState>::make()
              .layer(owl::cors({.origins = {"https://app.example.com"}, .credentials = true}))
              .layer(require_bearer)
              .route<"/ping">(owl::get(ping));
// server-wide, and permissive: Server<AppState>::builder().layer(owl::cors({}))
```

| `Cors` field  | default  | meaning                                                                                       |
|---------------|----------|-----------------------------------------------------------------------------------------------|
| `origins`     | `{"*"}`  | exact `scheme://host[:port]` strings; `"*"` grants any                                        |
| `methods`     | empty    | `Access-Control-Allow-Methods` on a preflight; empty mirrors the requested method             |
| `headers`     | empty    | `Access-Control-Allow-Headers` on a preflight; empty mirrors the requested headers            |
| `expose`      | empty    | `Access-Control-Expose-Headers`                                                               |
| `credentials` | `false`  | `Access-Control-Allow-Credentials: true`; refused with `"*"` (`std::invalid_argument`)        |
| `max_age`     | unset    | `Access-Control-Max-Age`, in seconds                                                          |

A preflight (`OPTIONS` with `Origin` and `Access-Control-Request-Method`) gets `204` from the layer and never reaches `next`. Any other request with an `Origin` runs through and, when the origin is granted, has `Access-Control-Allow-Origin` stamped on the way out: `*` when any origin is allowed, else the origin echoed with `Origin` merged into `Vary`. A request without an `Origin`, or from an origin not listed, is served with no grant: the browser enforces CORS, not the server. With a list of origins it still gets `Origin` merged into `Vary`, as an ungranted preflight does, so a shared cache cannot hand a response stored for one origin to another. A `methods`, `headers` or `expose` entry containing CR, LF or NUL throws `std::invalid_argument` when the layer is built. A preflight to a path that does not exist gets a bare 404, since no chain runs for it.

### Basic auth

`owl::basic_auth` is a layer too. It guards whatever it is attached to: the whole server, one router, or one nested prefix.

```cpp
auto admin = owl::Router<AppState>::make()
             .layer(owl::basic_auth({.realm = "admin", .users = {{"alice", "s3cret"}}}))
             .route<"/stats">(owl::get(stats));

auto api = owl::Router<AppState>::make()
           .layer(owl::basic_auth({.verify = [](std::string_view user, std::string_view password) {
               return user == "svc" && password == std::getenv("SVC_TOKEN");
           }}))
           .route<"/ping">(owl::get(ping));

// or from the environment: OWL_BASIC_USERS=alice:s3cret,bob:hunter2 [OWL_BASIC_REALM=admin]
.layer(owl::basic_auth(owl::BasicAuth::make()))
```

| `BasicAuth` field | default        | meaning                                                                                              |
|-------------------|----------------|------------------------------------------------------------------------------------------------------|
| `realm`           | `"restricted"` | the label in the challenge; a browser keys its saved credentials on it, an API client ignores it    |
| `users`           | empty          | user to password; passwords are compared in constant time                                            |
| `verify`          | unset          | `bool(user, password)`, consulted when `users` does not admit; runs on the worker loop, so no blocking |

A request passes when a listed user sends the matching password, or `verify` says yes. Anything else, a missing header included, gets `401` with `WWW-Authenticate: Basic realm="…", charset="UTF-8"` and never reaches `next`. Constructing with neither `users` nor `verify`, or with a realm that cannot sit in a quoted string, throws `std::invalid_argument`.

`BasicAuth::make()` reads `OWL_BASIC_USERS` as `user:password` pairs separated by commas (the first colon splits, so a password may hold colons but not commas) and `OWL_BASIC_REALM` when set. Unset, empty, malformed or repeated entries throw.

A handler that needs the name behind a request takes `HeaderView<"authorization">` and calls `owl::parse_basic` on it, the same parser the layer uses.

## WebSocket

A path takes a send/recv coroutine or a shared controller. Extractors run before the upgrade — the request is gone at 101 — so they must own their values (`Path<"n", std::string>`, not `PathView`). `const T&` is allowed only for driver and loop refs, which outlive the connection on their worker. `owl::get` and `.ws` may share a pattern; a GET without Upgrade on a WS-only path is 404. A handshake that offers a version other than 13 gets 426 with `Sec-WebSocket-Version: 13`; a missing or malformed key gets 400. One controller instance is built at registration and reached from every worker, so it must be safe for concurrent use, the same contract `State<T>` carries. A `Socket` may be copied, kept (in a map, say) and sent to from any worker: a send from another thread is posted to the connection's own worker, and a send or close on a connection that has ended does nothing. `recv()` belongs to the connection's handler, on its own worker. `send` is awaitable so it can gain backpressure later; until then, a connection with more than 64 MiB queued for its peer is dropped. Reading pauses while a handler has 16 MiB of messages it has not taken, and one inbound message may be at most 16 MiB (1009 past it). A connection that goes quiet for 30 s is pinged, and dropped if nothing comes back within another 30 s; the same bound ends a close handshake the peer never answers. WebSocket is served over HTTP/1.1 only; see Server for what an HTTP/2 client gets.

A working echo, rooms, and chat page is [`examples/ws`](../examples/ws/README.md).

```cpp
coro::task<void> room(owl::ws::Socket sock, owl::Path<"id", int> id) {
    while (const auto msg = co_await sock.recv()) {
        co_await sock.send(std::format("{}: {}", id.value, msg->data()));
    }
}

struct Chat final {
    using Extractors = std::tuple<owl::Path<"room", std::string>>;
    coro::task<void> on_message(owl::ws::Socket, owl::ws::Message, owl::Path<"room", std::string>);
};

owl::Router<AppState>::make()
    .route<"/chat">(owl::get(page))
    .ws<"/chat/{room}", Chat>()
    .ws<"/rooms/{id}">(room);
```

### Controller extractors

A coroutine lists extractors on the function. A controller cannot: `on_message` may be overloaded, templated, or defaulted, and deduction from that would fail unreadably. So the pack is a type alias, not inferred:

```cpp
using Extractors = std::tuple<owl::Path<"room", std::string>, owl::Header<"authorization", std::string>>;
```

Absent means none. Each method may take the pack or skip it (`on_disconnect` often skips). The values live in the per-connection frame, never on the shared instance — a member would race the next handshake.

`on_disconnect` runs for every connection whose `on_connect` started, even when a method threw; the exception is then rethrown, and the connection closes with 1011. A coroutine handler that throws closes with 1011 too.

## Prometheus

See [`prometheus/README.md`](../prometheus/README.md). Build with `-DOWL_ENABLE_PROMETHEUS=ON`: `owl::owl` then depends on `owl::prometheus` (which itself pulls nothing), and the server records HTTP RED itself — every exchange through dispatch under its route pattern, thrown handlers as `500`, and unmatched requests (`404`/`405`, dispatch failures) counted without a duration. Your handler only serves `owl::prometheus::dump()` as `text/plain; version=0.0.4; charset=utf-8`.

## SQL

See [`sql/README.md`](../sql/README.md). With a driver enabled (SQLite is, by default; Postgres with `-DOWL_ENABLE_POSTGRESQL=ON`), `owl::owl` pulls `owl::sql`, `Config` grows `psql` / `sqlite`, and every worker gets its own pools on its own loop. A handler takes the pool by `const&` and awaits `sql::query<"...">(pool, args...)`; the wait never leaves the worker.

See [`redis/README.md`](../redis/README.md). With `-DOWL_ENABLE_REDIS=ON`, `owl::owl` pulls `owl::redis`, `Config` grows `redis`, and every worker gets its own client on its own loop. A handler takes it by `const&` and awaits `rd.command("GET", key)` or one of the typed helpers on it; a subscription is `redis::subscribe(rd, {channel})`, ended by scope or a `std::stop_token`.

## Server

```cpp
owl::Server<AppState> server = owl::Server<AppState>::builder()
                     .router(std::move(router))
                     .config({.port = 8080, .threads = 4})
                     .build_with(std::make_shared<AppState>());
server.start();
```

`router` is a `Router<S>`. `threads` starts N workers — Node cluster, in-process. Worker 0 runs on the calling thread; the rest are extra threads. Each worker is a single-threaded event loop with its own `SO_REUSEPORT` listener. They share the router. `.thread(N)` is the sanctioned post-config tweak; a second `.config()` throws because it would reset every field not repeated.

Without `tls`, one listener serves HTTP/1.1 and cleartext HTTP/2, both the `Upgrade: h2c` handshake and prior knowledge. h2o negotiates and frames; a handler sees the same `Request` either way, and `raw()->version` tells them apart (`0x101`, `0x200`). WebSocket is HTTP/1.1 only: on an HTTP/2 connection a browser opens a WebSocket as an RFC 8441 extended CONNECT, which owl answers 404.

```cpp
.config({.port = 8443, .tls = {{.cert = "fullchain.pem", .key = "privkey.pem"}}})
```

With `tls`, the listener speaks TLS and nothing else: HTTPS and `wss://` on that port, no cleartext beside it. `cert` is a PEM file with the leaf certificate first and its chain after it; `key` is the leaf's PEM private key. Both are loaded in `build_with`, before the port is bound, so a missing file, a key that is not the certificate's, or a key behind a passphrase throws `std::runtime_error` there with OpenSSL's reason. A passphrase is refused rather than asked for: nobody is at a server's terminal. TLS 1.2 is the minimum. ALPN answers `http/1.1` only, so a TLS connection is never HTTP/2: offered `h2`, a browser would open every WebSocket as the extended CONNECT above. That waits on WebSocket over HTTP/2 (see Roadmap). The files are read once; a renewed certificate needs a restart.

`Config::make(argc, argv)` parses CLI over `OWL_*` env over defaults. Bad integers, unknown flags, leftover positionals, and empty values throw `std::invalid_argument`.

| | env | flag | default |
|---|---|---|---|
| bind | `OWL_ADDRESS` | `-a` / `--address` | `127.0.0.1` |
| port | `OWL_PORT` | `-p` / `--port` | `8080` |
| workers | `OWL_THREADS` | `-t` / `--threads` | `1` |
| listen backlog | `OWL_BACKLOG` | `-b` / `--backlog` | `1024` |
| tls certificate chain (PEM file) | `OWL_TLS_CERT` | `--tls-cert` | unset |
| tls private key (PEM file) | `OWL_TLS_KEY` | `--tls-key` | unset |
| postgres DSN | `OWL_PG` | `--pg` | unset |
| sqlite path | `OWL_SQLITE` | `--sqlite` | unset |
| redis `host` or `host:port` | `OWL_REDIS` | `--redis` | unset |

The TLS pair is set together or not at all, from either source: one without the other throws. Driver fields are `std::optional` and exist only under their `OWL_ENABLE_*` macros. Unset means the extractor kicks 500, not a connection to localhost.

Do not block the loop. Offload with a pool; `co_await loop.schedule()` or `loop.post(handle)` hops back (Node's `setImmediate` from another thread). Resume is always on the **same** worker.

Each box below is one turn of that worker's `h2o_evloop_run`:

<p align="center">
  <img src="docs/workers.svg" alt="Workers as a Node-style cluster, each with an event loop. The loop polls, dispatches, hops off-thread work back, then runs handlers and sends." width="720"/>
</p>

## Layout

`include/owl/` is layered bottom-up — nothing lower includes anything higher:

| Directory  | Holds                                                                                       |
|------------|---------------------------------------------------------------------------------------------|
| `coro/`    | `loop_scheduler` and `loop_reactor`: the request's event loop as a `coro` scheduler and reactor |
| `core/`    | vocabulary types: `Method`, `Config`, `State`, `Context`, `KickToken` |
| `util/`    | `view_map`, string helpers, base64                                                          |
| `http/`    | `Request`, `Response`, cookies, reason phrases; `detail/` for send/finish                   |
| `extract/` | parsing, extractor types, and the `FromContext` dispatch                                    |
| `routing/` | the route trie, `Router`, middleware                                                        |
| `ws/`      | `Message`, `Socket`, controller sugar; handshake and engine in `detail/`                    |
| `server.h` | h2o workers, listeners, and the dispatch entry point                                        |

`owl.h` includes all of it.

## Roadmap

Not started. Each item should sit on `coro` + the event loop the way handlers already do — no extra thread pools, no blocking the worker.

|                           | Sketch                                                                                |
|---------------------------|---------------------------------------------------------------------------------------|
| **WebSocket**             | In. Remaining: backpressure on `send`; controller extractors stay a declared `using Extractors` tuple (not deduced from `on_message`). |
| **Redis**                 | RESP client on `coro::native_reactor`. Extractor or `State<>` for a shared pool.      |
| **Static files**          | Route that sendfiles a directory. Range requests later.                               |
| **TLS**                   | In: `Config::tls` serves HTTPS and `wss://`. Remaining: `h2` in ALPN, which waits on WebSocket over HTTP/2 because h2o advertises extended CONNECT unconditionally and a browser on `h2` would open every WebSocket as one and get 404; taking up a renewed certificate without a restart; client certificates. |
| **WebSocket over HTTP/2** | RFC 8441: take the extended CONNECT as the Upgrade slot and run the frame engine over the stream's DATA frames instead of the socket `h2o_http1_upgrade` hands back. Then TLS can offer `h2`. |
| **Graceful shutdown**     | Stop listeners, drain in-flight handlers, then join workers.                          |

---

Part of [owl](../README.md). MIT licensed — see [LICENSE](../LICENSE) and [CONTRIBUTING.md](../CONTRIBUTING.md).
