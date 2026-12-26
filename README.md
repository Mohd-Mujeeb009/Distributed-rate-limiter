# Distributed Rate Limiter

[![CI](https://github.com/Mohd-Mujeeb009/Distributed-rate-limiter/actions/workflows/ci.yml/badge.svg)](https://github.com/Mohd-Mujeeb009/Distributed-rate-limiter/actions/workflows/ci.yml)
[![CodeQL](https://github.com/Mohd-Mujeeb009/Distributed-rate-limiter/actions/workflows/codeql.yml/badge.svg)](https://github.com/Mohd-Mujeeb009/Distributed-rate-limiter/actions/workflows/codeql.yml)

A C++20 HTTP service that enforces shared request quotas across multiple service instances, with four interchangeable algorithms and an atomic Redis backend. The local in-memory mode is useful for learning, deterministic tests, and benchmarking.

## What problem does it solve?

APIs need to protect limited CPU, database connections and upstream API budgets from traffic spikes, accidental retry loops and unfair use. A per-process limit works only on one server. If three replicas each independently allow five requests, a client can consume up to fifteen. A distributed limiter needs shared state and an atomic check-and-consume operation.

Example: an authentication service asks this service whether one more login attempt is permitted for a trusted, stable principal. All three replicas consult the same Redis key. A successful decision consumes quota; a rejected one does not. The calling application must enforce the decision.

```mermaid
flowchart LR
    C[Trusted API service] --> N[Nginx]
    N --> A[C++ replica 1]
    N --> B[C++ replica 2]
    N --> D[C++ replica 3]
    A --> R[(Shared Redis)]
    B --> R
    D --> R
    R --> L[Atomic Lua check]
    P[Prometheus] -. scrapes .-> A
    P -. scrapes .-> B
    P -. scrapes .-> D
```

## Interactive dashboard

**RateLimit Lab** is a learning and demonstration dashboard. Its browser simulator uses synthetic requests and virtual time, supports all four algorithms, and shows the original independent-replica quota problem versus the shared-state design. Its evidence section links to measured GitHub Actions results.

After running Compose, open **http://localhost:8081/** and select **Live C++ API**. The dashboard makes real checks via Nginx, uses a unique synthetic key per experiment, and displays actual HTTP decisions, retry hints, latency and replica IDs from the response header. Simulation mode remains available; public/static copies are simulation-only, not a live C++ backend. No external API key is needed.

## Try it locally

Requires Docker with Compose. Host ports bind only to loopback.

```bash
docker compose up -d --build
curl http://localhost:8081/readyz
curl -H 'Content-Type: application/json' -d '{"key":"user:42","rule":"api_default","cost":1}' http://localhost:8081/v1/check
python3 tests/integration/distributed_test.py
docker compose down -v
```

The integration suite stops and restarts the **local Compose Redis** to verify failure behavior; run it against a disposable demo only. Direct replica ports 8082–8084 allow correctness testing without relying on the load balancer.

An allowed request returns HTTP 200; a denied quota returns 429 and Retry-After; bad input returns 400; an unreachable Redis store returns 503 (fail closed). Check `/healthz` for process liveness and `/readyz` for Redis readiness. `/v1/rules` lists quotas; `/metrics` exposes counters. Prometheus is available at 9090 and Grafana at 3000 (no dashboard is pre-provisioned).

| Rule | Algorithm | Quota |
|---|---|---|
| api_default | Token bucket | Burst 100, refill 2 tokens/sec |
| login_strict | Sliding log | 5 tokens per trailing 60 seconds |
| search | Sliding counter | Approx. 50 tokens per 10 seconds |
| fixed_demo | Fixed window | 5 tokens per aligned 10 seconds |

Keys are supplied by the trusted caller; cost is a positive integer up to that rule's capacity. `reset_ms` is the algorithm-specific next window/oldest expiry or refill estimate, not an absolute timestamp. `retry_after_ms` is a retry hint, not a guarantee under competing traffic.

## Native build (Linux)

Install CMake, a C++20 compiler, pkg-config and hiredis development headers (`sudo apt install build-essential cmake pkg-config libhiredis-dev` on Debian/Ubuntu). CMake fetches pinned versions of cpp-httplib and nlohmann/json.

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j2
ctest --test-dir build --output-on-failure
./build/rate-limiter                    # local memory mode (single process)
REDIS_URL=redis://127.0.0.1:6379 ./build/rate-limiter  # requires local Redis
```

For dependency-free core tests and microbenchmarks, build with `-DRATE_LIMITER_BUILD_SERVER=OFF`, or compile the tests and benchmark directly with g++ as documented below.

## Algorithms and CSE foundations

| Algorithm | Data structure | Time/check | Space/key | Trade-off |
|---|---|---|---|---|
| Fixed window | Hash map + count | O(1) expected | O(1) | Two bursts can straddle a boundary |
| Sliding log | FIFO deque / Redis list | O(cost + expired) | O(limit) | Exact rolling quota, stores each accepted token |
| Sliding counter | Two counters | O(1) expected | O(1) | Approximation assumes traffic spread over prior window |
| Token bucket | Tokens + timestamp | O(1) expected | O(1) | Allows controlled bursts, continuously refills |

See [architecture and original vs. revised implementation](docs/architecture.md), [benchmark methodology and measured results](docs/benchmarks.md), and [security and deployment limits](SECURITY.md).

## Scope and limits

This is a portfolio implementation, not a production API gateway. Redis is a single shared authority, not a highly available cluster. The demo disables persistence and uses no eviction; a Redis restart resets counters. HTTP and Redis connections are unauthenticated and unencrypted within the isolated local development network; add identity, TLS, Redis ACLs, persistent/HA infrastructure and monitoring before exposing it. Local mode does not coordinate replicas or evict idle keys. Runtime rules are intentionally compiled in `src/main.cpp`; YAML is a documented example, not a loaded configuration file.

The repository includes a real Redis integration path, deterministic core tests, a live integration/chaos test and an HTTP benchmark. Local microbenchmarks are published separately from the distributed HTTP results; neither should be presented as production capacity.
