#!/bin/sh
# owl, raw h2o and drogon under the same wrk, one server at a time, in Docker.
# From the repository root:
#
#   sh owl/bench/run.sh                 (on a Mac: caffeinate -i sh owl/bench/run.sh)
#
# The server and wrk are pinned to disjoint cpus, so neither steals from the
# other. The defaults suit a 10-cpu Docker VM: four for the server, five for
# wrk -- four wrk threads could not keep four server threads busy, and every
# server then measured the same -- and one left for the VM itself. With all
# ten busy, anything the host does preempts a vcpu, and the whole VM stalls
# for a second or two; wrk counts that as a timeout on every connection.
# wrk runs in one long-lived container, so no container starts or stops
# while a measurement is under way.
#
# Each round visits every server, so a drift in the machine lands on all of
# them alike, and the table is the median round. Timeouts are counted apart
# from errors: a stall shows up as the one, a server that fails as the other.
# Every knob below can be set in the environment.
set -eu

SERVER_CPUS=${SERVER_CPUS:-0-3}
CLIENT_CPUS=${CLIENT_CPUS:-4-8}
THREADS=${THREADS:-4}
WRK_THREADS=${WRK_THREADS:-5}
CONNECTIONS=${CONNECTIONS:-"100 400"}
PATHS=${PATHS:-"/plaintext /json"}
SERVERS=${SERVERS:-"owl raw_h2o drogon"}
DURATION=${DURATION:-15s}
ROUNDS=${ROUNDS:-3}
IMAGE=owl-bench:run
NET=owl-bench
SERVER=owl-bench-server
CLIENT=owl-bench-client

docker build --target run -f owl/bench/Dockerfile -t "$IMAGE" .
docker network inspect "$NET" >/dev/null 2>&1 || docker network create "$NET" >/dev/null
trap 'docker rm -f "$SERVER" "$CLIENT" >/dev/null 2>&1 || true' EXIT INT TERM
docker rm -f "$CLIENT" >/dev/null 2>&1 || true
docker run -d --name "$CLIENT" --network "$NET" --cpuset-cpus "$CLIENT_CPUS" "$IMAGE" sleep infinity >/dev/null

load() {
    docker exec "$CLIENT" wrk -t"$WRK_THREADS" "$@"
}

echo "server cpus $SERVER_CPUS, $THREADS threads; wrk cpus $CLIENT_CPUS, $WRK_THREADS threads; $DURATION per run, $ROUNDS rounds"
results=$(mktemp)
for round in $(seq 1 "$ROUNDS"); do
    for server in $SERVERS; do
        docker rm -f "$SERVER" >/dev/null 2>&1 || true
        docker run -d --name "$SERVER" --network "$NET" --cpuset-cpus "$SERVER_CPUS" "$IMAGE" \
            "${server}_bench" 8080 "$THREADS" >/dev/null
        until docker exec "$SERVER" curl -sf -o /dev/null http://127.0.0.1:8080/plaintext; do sleep 0.2; done
        load -c100 -d3s "http://$SERVER:8080/plaintext" >/dev/null
        for path in $PATHS; do
            for conns in $CONNECTIONS; do
                load -c"$conns" -d"$DURATION" --latency "http://$SERVER:8080$path" | awk \
                    -v server="$server" -v path="$path" -v conns="$conns" -v round="$round" '
                    function us(v) {
                        if (v ~ /us$/) return v + 0
                        if (v ~ /ms$/) return v * 1000
                        return v * 1000000
                    }
                    /Requests\/sec/ { rps = $2 }
                    $1 == "50%" { p50 = us($2) }
                    $1 == "99%" { p99 = us($2) }
                    /Socket errors/ { errors += $4 + $6 + $8; timeouts += $10 }
                    /Non-2xx/ { errors += $NF }
                    END { printf "%s %s %s %d %d %d %d %d\n", server, path, conns, rps, p50, p99, timeouts + 0, errors + 0 }
                ' | tee -a "$results" | sed "s/^/round $round: /"
            done
        done
    done
done
docker rm -f "$SERVER" "$CLIENT" >/dev/null 2>&1 || true

echo
echo "| Server | Path | Connections | Requests/s | p50 | p99 | Timeouts | Errors |"
echo "|---|---|---:|---:|---:|---:|---:|---:|"
awk '
    function median(a, n,   i, j, t) {
        for (i = 2; i <= n; i++) {
            t = a[i]
            for (j = i - 1; j >= 1 && a[j] > t; j--) a[j + 1] = a[j]
            a[j + 1] = t
        }
        return n % 2 ? a[(n + 1) / 2] : (a[n / 2] + a[n / 2 + 1]) / 2
    }
    function latency(v) {
        return v < 1000 ? sprintf("%d µs", v) : sprintf("%.2f ms", v / 1000)
    }
    {
        key = $1 SUBSEP $2 SUBSEP $3
        if (!(key in n)) order[++groups] = key
        i = ++n[key]
        rps[key, i] = $4; p50[key, i] = $5; p99[key, i] = $6; timeouts[key] += $7; errors[key] += $8
    }
    END {
        for (g = 1; g <= groups; g++) {
            key = order[g]
            split(key, part, SUBSEP)
            for (i = 1; i <= n[key]; i++) { r[i] = rps[key, i]; a[i] = p50[key, i]; b[i] = p99[key, i] }
            printf "| %s | `%s` | %s | %d | %s | %s | %d | %d |\n", part[1], part[2], part[3], median(r, n[key]),
                latency(median(a, n[key])), latency(median(b, n[key])), timeouts[key], errors[key]
        }
    }
' "$results"
rm -f "$results"
