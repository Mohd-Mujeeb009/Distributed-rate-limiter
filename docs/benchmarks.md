# Benchmarks, correctness and reproducibility

## Local core microbenchmark: measured

This measures **in-process algorithm checks**, not HTTP requests/second or Redis throughput. It isolates DSA and mutex costs. Measurements were collected on Debian 13 x86-64, GCC 14.2.0, AMD EPYC 9V74 virtual CPU (9 logical CPUs visible, roughly 9.7 GiB RAM). Shared environment: scheduling and clock overhead vary. Release-style compiler flags: `-std=c++20 -O2 -pthread`.

Each sample uses 120,000 checks, limit 64, cost 1, fixed FakeClock, thread counts 1 and 8, and 1 or 256 keys. Most checks deny once quotas fill; the fixed clock prevents refill/expiry during the workload. Each scenario ran five times per version, alternating baseline/revision order. The table reports medians across the five runs; latency percentiles are per-run quantiles then median across runs. Raw individual samples are in [benchmarks/results](../benchmarks/results). All cases allowed exactly 64 per key.

| Algorithm | Threads | Keys | Baseline M checks/s | Revised M checks/s | Baseline p99 µs | Revised p99 µs |
|---|---:|---:|---:|---:|---:|---:|
| bucket | 1 | 1 | 10.09 | 9.04 | 0.07 | 0.07 |
| bucket | 1 | 256 | 9.66 | 9.69 | 0.08 | 0.08 |
| bucket | 8 | 1 | 5.53 | 5.48 | 19.62 | 19.68 |
| bucket | 8 | 256 | 4.14 | 4.14 | 23.32 | 22.62 |
| counter | 1 | 1 | 10.35 | 10.44 | 0.06 | 0.07 |
| counter | 1 | 256 | 11.20 | 10.08 | 0.07 | 0.08 |
| counter | 8 | 1 | 6.89 | 6.14 | 16.27 | 18.04 |
| counter | 8 | 256 | 5.49 | 5.15 | 19.34 | 19.83 |
| fixed | 1 | 1 | 11.06 | 11.60 | 0.05 | 0.05 |
| fixed | 1 | 256 | 10.70 | 10.81 | 0.06 | 0.06 |
| fixed | 8 | 1 | 7.34 | 7.98 | 12.40 | 14.71 |
| fixed | 8 | 256 | 5.93 | 5.85 | 18.12 | 19.19 |
| log | 1 | 1 | 10.41 | 12.30 | 0.07 | 0.05 |
| log | 1 | 256 | 10.22 | 11.16 | 0.09 | 0.07 |
| log | 8 | 1 | 5.86 | 7.60 | 18.07 | 15.65 |
| log | 8 | 256 | 4.48 | 5.49 | 23.23 | 19.32 |

### Interpretation

The sliding log's FIFO deque avoids scanning the full active log every check; it improves median throughput in this denial-heavy workload. Counter latency and throughput can regress because retry calculation now includes weighted decay. Eight-thread latency is far higher than one-thread latency because every check must acquire the per-rule mutex; lock contention and host scheduling dominate tail latency. The figures do not establish scalable network capacity. Next performance experiment: independent key shards/locks and a time-advancing workload that includes expirations, compared under the same conditions.

### Reproduce core measurements

From the revised project directory on Linux, with Git history available:

```bash
mkdir -p /tmp/rl-baseline/ratelimiter
git show 761917b3558de67bf41fd79bd246cf7935392e0a:include/ratelimiter/core.hpp > /tmp/rl-baseline/ratelimiter/core.hpp
g++ -std=c++20 -O2 -pthread -I/tmp/rl-baseline benchmarks/core_bench.cpp -o /tmp/rl-before
g++ -std=c++20 -O2 -pthread -Iinclude benchmarks/core_bench.cpp -o /tmp/rl-after
for run in 1 2 3 4 5; do
  if [ $((run % 2)) -eq 1 ]; then
    /tmp/rl-before > /tmp/before-$run.csv
    /tmp/rl-after > /tmp/after-$run.csv
  else
    /tmp/rl-after > /tmp/after-$run.csv
    /tmp/rl-before > /tmp/before-$run.csv
  fi
done
```

## Distributed correctness and HTTP benchmark

These require Docker Compose and a live Redis server. CI builds and executes the service, runs the cross-node correctness and failure tests, and publishes `http-benchmark.csv` as an Actions artifact. Local environment lacked Docker, CMake, Redis and the server's development libraries; **no local live HTTP/Redis performance claims are made**.

```bash
docker compose up -d --build redis limiter1 limiter2 limiter3 nginx
python3 tests/integration/distributed_test.py
python3 benchmarks/http_bench.py --url http://127.0.0.1:8081 --requests 1200 --clients 1 8 32 > http-benchmark.csv
python3 benchmarks/http_bench.py --url http://127.0.0.1:8082 --requests 1200 --clients 1 8 32 > direct-node.csv
docker compose down -v
```

The correctness suite sends 60 concurrent login checks to three explicit ports, expecting only five total allowed and 55 rejected. It tests weighted and invalid costs, independent keys, all four algorithms, script-cache flush, Redis outage (503) and reconnect. It uses an ephemeral Redis demo that loses quota state on restart, not production infrastructure.

The HTTP benchmark is closed loop with 1/8/32 clients, each maintaining a connection where the server permits it, rotating across 64 synthetic keys and issuing a fixed number of requests. Each run uses fresh keys. It records allowed, denied, errors, attempts/s, valid decisions/s, p50 and p99 end-to-end milliseconds (includes client scheduling, HTTP, proxy, Redis and output parsing). Non-200/429 outcomes are counted as errors. CI uses 600 requests per case as a smoke benchmark, not a load saturation test. Run larger repeated experiments on a stable machine; record CPU, memory, versions, traffic mix, key distribution and topology. Compare results against a single-node local-mode server separately; throughput alone does not measure correctness.

Do not use the local million-checks-per-second figures as résumé claims for distributed HTTP throughput.

## Verified distributed smoke run (25 Dec 2026)

[GitHub Actions run 51798436950](https://github.com/Mohd-Mujeeb009/Distributed-rate-limiter/actions/runs/51798436950), implementation commit `f41e537`, completed successfully. Runner image was Ubuntu 26.04, version 20261214.36.1; CPU/RAM were not recorded for this run. Service containers used the Release Docker build. Nginx, three limiter containers and Redis 7.4 shared the same runner. The CSV was copied from the completed job log into [the raw HTTP results](../benchmarks/results/http-ci-51798436950.csv). Each case is one short run: 600 attempts, 64 keys, cost one, fresh keys per case. No errors were recorded. These are local-loopback CI smoke results, not a sustained capacity claim.

| Rule | Clients | Allowed | Blocked | Errors | HTTP decisions/s | p50 ms | p99 ms |
|---|---:|---:|---:|---:|---:|---:|---:|
| fixed_demo | 1 | 320 | 280 | 0 | 2441.18 | 0.394 | 0.656 |
| fixed_demo | 8 | 320 | 280 | 0 | 5284.95 | 1.280 | 3.353 |
| fixed_demo | 32 | 320 | 280 | 0 | 4860.03 | 3.265 | 12.997 |
| login_strict | 1 | 320 | 280 | 0 | 2541.17 | 0.387 | 0.478 |
| login_strict | 8 | 320 | 280 | 0 | 5212.19 | 1.330 | 3.260 |
| login_strict | 32 | 320 | 280 | 0 | 5055.95 | 3.473 | 14.030 |
| search | 1 | 600 | 0 | 0 | 2476.61 | 0.383 | 0.737 |
| search | 8 | 600 | 0 | 0 | 5489.31 | 1.291 | 3.381 |
| search | 32 | 600 | 0 | 0 | 5946.37 | 3.101 | 10.151 |
| api_default | 1 | 600 | 0 | 0 | 2500.55 | 0.392 | 0.475 |
| api_default | 8 | 600 | 0 | 0 | 5515.11 | 1.264 | 3.138 |
| api_default | 32 | 600 | 0 | 0 | 5759.57 | 3.328 | 10.427 |

The same run verified exactly 5 allowed and 55 blocked out of 60 concurrent requests sent directly to three replicas, weighted costs, invalid input, isolated keys, all four distributed algorithms, idle TTL expiry, NOSCRIPT recovery, Redis outage rejection (HTTP 503), and reconnect after restart. The 32-client cases show higher tail latency; the CI smoke test is too short to make a statistical capacity comparison. The counters and token buckets accepted all 600 checks in this workload because fewer requests per key were offered than their capacities. Fixed and log blocked 280 checks after 320 allowed, exactly the five-per-key quota in this run. The test does not establish multi-host network behavior or Redis failover.
