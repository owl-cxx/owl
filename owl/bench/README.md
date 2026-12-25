# owl benches

Three servers that answer the same two requests, and the means to run them
side by side:

| File | Holds |
|---|---|
| `owl_bench.cpp` | owl, `GET /plaintext` and `GET /json` |
| `owl_bench_prometheus.cpp` | the same, built with `OWL_ENABLE_PROMETHEUS` and a `/metrics` route |
| `raw_h2o_server.c` | the same two answers written straight against libh2o, no owl |
| `drogon/` | the same two routes on [Drogon](https://github.com/drogonframework/drogon) |
| `Dockerfile` | builds all of them on Ubuntu 24.04 with GCC 14 |
| `run.sh` | runs each server in turn under `wrk` and prints the median table |

Each binary takes `port` and `threads` as its two arguments.

## owl, raw h2o and Drogon

Raw h2o is the floor: owl is a layer over the same library, so the gap
between the two is what owl costs. Drogon is a C++ framework with its own
event loop (trantor), at a similar level of abstraction.

**Requests per second**, median of three rounds:

| Request | Connections | raw h2o | owl | Drogon |
|---|---:|---:|---:|---:|
| `GET /plaintext` | 100 | 778,000 | 729,000 (94%) | 744,000 (96%) |
| `GET /plaintext` | 400 | 819,000 | 772,000 (94%) | 761,000 (93%) |
| `GET /json` | 100 | 792,000 | 737,000 (93%) | 752,000 (95%) |
| `GET /json` | 400 | 820,000 | 774,000 (94%) | 761,000 (93%) |

**Latency**, p50 / p99:

| Request | Connections | raw h2o | owl | Drogon |
|---|---:|---:|---:|---:|
| `GET /plaintext` | 100 | 93 µs / 0.29 ms | 94 µs / 0.30 ms | 100 µs / 0.44 ms |
| `GET /plaintext` | 400 | 0.32 / 1.07 ms | 0.35 / 1.26 ms | 0.41 / 1.56 ms |
| `GET /json` | 100 | 89 µs / 0.28 ms | 93 µs / 0.31 ms | 98 µs / 0.41 ms |
| `GET /json` | 400 | 0.32 / 1.11 ms | 0.33 / 1.25 ms | 0.40 / 1.62 ms |

How to read it:

- **owl keeps 93–94% of raw h2o's throughput.** The rest pays for what owl
  does per request on top of h2o: a request object and the route match, a
  coroutine frame (every handler runs in one, a synchronous one too, so that
  middleware and cancellation work the same for all of them), and a
  `Response` that owns its body and headers until they are copied into h2o's.
- **owl and Drogon are level on throughput.** The rounds spread by up to
  about 2%, and the two are within that of each other: Drogon slightly ahead
  at 100 connections, owl at 400. Drogon also sends a `Date` header, 20 bytes
  more per response.
- **owl's tail latency is lower than Drogon's**: p99 at both connection
  counts, and p50 at 400, in every round. At 100 connections the two
  medians overlap from round to round, so that column is a tie.

No server returned an error. A few runs on every server, raw h2o included,
counted `wrk` timeouts -- close to one per connection, with no loss of
throughput in that run. They follow the machine, not the server: see the
note on the VM below.

### What is measured

Both answers are constant: `Hello, World!` as `text/plain; charset=utf-8`,
and `{"message":"Hello, World!"}` as `application/json`, written as a string
by all three -- no JSON library runs. What is measured is request handling:
parsing, routing, building the response and writing it. Not measured: JSON
serialization, request bodies, a database, HTTP/2, TLS.

All three run the same way: four worker threads, each with its own event
loop and its own `SO_REUSEPORT` listener, so the kernel spreads connections
across them. That is how owl's server works; the raw h2o server copies it,
and Drogon is told to with `enableReusePort()` -- by default it accepts on one
thread and hands connections out. owl and raw h2o link the same libh2o, at
the commit `docker/dev.Dockerfile` pins; Drogon is v1.9.14. Everything is a
Release build with GCC 14 on Ubuntu 24.04. owl is built without Prometheus,
as an application gets it by default.

The machine: a Docker Desktop VM with 10 vCPUs and 8 GiB on an Apple M5
laptop. The server is pinned to four vCPUs, and `wrk` 4.1.0 to five others
with five threads; that leaves one for the VM. HTTP/1.1 with keep-alive, no
pipelining. Each run lasts 15 s after a 3 s warm-up, and each round visits
every server, so a drift in the machine lands on all three alike.

Two things about the VM, learned while setting this up:

- **Four `wrk` threads were not enough.** They could not keep four server
  threads busy (380% of 400%), and every server then measured about the
  same. With five, the server sits at 390–400%, so the server is what is
  measured.
- **The VM stalls when it has no slack.** With all ten vCPUs busy, anything
  the Mac does preempts one, and the whole VM stops for a second or two, or
  far longer if the Mac sleeps. `wrk` sees that as a timeout on every
  connection. Leaving one vCPU free and keeping the Mac awake made the
  stalls rare, not gone -- hence the timeouts above.

### Instructions per request

Throughput on a laptop VM moves with whatever else the machine is doing; an
instruction count does not. Under `valgrind --tool=callgrind`, one worker,
the same Release build, user-space instructions per request:

| Request | raw h2o | owl |
|---|---:|---:|
| `GET /plaintext` | 5,527 | 8,187 |
| `GET /json` | 5,418 | 8,154 |

owl makes six heap allocations for a `GET /json`, among them the handler's
coroutine frames and the response's header list. The throughput and latency tables above were taken when owl spent about
12,500 instructions a request and have not been rerun since.

### Repeat it

From the repository root, with Docker running:

```sh
caffeinate -i sh owl/bench/run.sh     # on Linux: sh owl/bench/run.sh
```

The first build compiles h2o and Drogon and takes several minutes; a run is
about twelve. `SERVER_CPUS`, `CLIENT_CPUS`, `THREADS`, `WRK_THREADS`,
`CONNECTIONS`, `PATHS`, `SERVERS`, `DURATION` and `ROUNDS` can be set in the
environment. Set the cpu ranges to match the machine, and keep the server's
and wrk's apart.

## The binaries for another machine

The Dockerfile's last stage exports the owl and raw h2o binaries, with the
libh2o they link, instead of running them:

```sh
docker build --platform linux/arm64 -f owl/bench/Dockerfile -o owl/bench/out .
```
