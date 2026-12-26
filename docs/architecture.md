# Engineering guide: distributed rate limiting

## 1. Problem and use cases

Rate limiting restricts how often a principal can use an API. It protects finite resources, isolates noisy tenants, reduces retry storms and prevents one client from consuming everyone else's budget. Authentication endpoints may use an exact rolling window; high-throughput search endpoints may accept a cheap approximate window; a general API may favor bursts within a sustained rate. Rate limiting alone does not authenticate users or stop all abuse.

A single-host mutex protects memory within one process only. With three independent hosts and limit 5, each host can accept five requests for the same principal. Shared Redis state makes all instances consult the same quota. Lua executes each check atomically on Redis; it does not implement replication consensus or a distributed lock.

## 2. Original project vs. revised project

| Component | Original main (761917b) | Revision and reason |
|---|---|---|
| Core engine | Four C++ strategies and injectable clock | Preserved the Strategy/Factory design; fixed cost overflow and weighted retry calculation, switched local sliding log to FIFO deque |
| Distributed mode | Compose passed REDIS_URL but server ignored it | RedisStore and RedisLimiter implement the same interface; configured Redis is mandatory for decisions |
| Redis scripts | Two unused scripts; fixed-window increments even when rejected, token result lacked retry duration | Unified atomic script covers all four algorithms; decisions have uniform shape; denied costs don't consume quota |
| Transport | HTTP endpoint; generic exception mapped to 400 | Validate cost type and bound, cap body/key size, map store failure to 503 separately |
| Clock | Local system wall clock; scripts incomplete | Monotonic local clock; Redis server TIME shared across replicas |
| Script loading | Documented EVALSHA as future work | SCRIPT LOAD + EVALSHA, reload only on explicit NOSCRIPT; ambiguous network failures are not retried |
| Concurrency | Mutex per strategy, thread test for token bucket | Tests for all algorithms and weighted costs; separate Redis connection per worker thread |
| Tests | assert() disappeared under NDEBUG / Release | Always-active CHECK, separate end-to-end 3-node tests with Redis outage and reconnect |
| Observability | Allowed/blocked metrics, health hardcoded memory | Store type, liveness vs readiness, invalid and store-error counters |
| Benchmark | TBD plan | Raw local before/after runs, separate HTTP benchmark and CI artifact |

This is a functional extension of the existing architecture rather than a rewrite.

## 3. Request lifecycle

1. A trusted client sends POST /v1/check with key, rule and cost.
2. Nginx forwards to any replica. Replica validates the JSON and finds the rule.
3. In local mode, the corresponding IRateLimiter locks its state and updates the local quota.
4. In Redis mode, a thread-local hiredis connection loads the Lua script if needed and sends EVALSHA with one namespaced Redis key and arguments. This is a single check/consume command after warm-up.
5. Redis reads its own TIME, reads current state, prunes/refills and evaluates the quota; it updates only the accepted usage and sets a safe state expiry. It returns allowed, remaining, reset duration and retry duration.
6. C++ builds HTTP 200 or 429 and updates metrics. If Redis returns an error or the network times out, C++ returns 503, not a local quota or a misleading 429.

### Key model and TTL

The key includes a version, rule name, algorithm, quota configuration and principal. Including rule parameters prevents a mixed deployment from interpreting state in the wrong format (changing parameters creates a new quota). Fixed window uses a hash containing window epoch and count; sliding log uses a timestamp list; sliding counter uses a hash with epoch/current/previous; token bucket uses a hash of tokens and last refill time.

Fixed-window state expires at the boundary; the counter survives through the next window; log expires after its newest token ages out; a token bucket remains long enough to refill to capacity. Evicting early would grant fresh quota, so the development Redis uses noeviction and a memory cap. Local mode is for trusted tests and does not reclaim inactive keys.

## 4. Algorithms, with examples

### Fixed window

Divide time into intervals of length W: epoch = floor(t/W). Maintain accepted count c in that interval; allow if cost <= L-c. For L=5, five one-token requests pass and the sixth is rejected until a boundary. Five just before and five just after can both pass, so a short burst of ten is possible. Expected O(1) hash lookup.

### Sliding log

Keep timestamps of accepted tokens in FIFO order. Remove entries with timestamp + W <= now; allow if the remaining count plus the requested cost fits L. For a 60-second login rule, the sixth attempt is rejected until sufficient prior entries age out. A weighted cost of two consumes two timestamp entries; retry is calculated from the timestamp of the second necessary expiry, not blindly the first. Local deque removal is amortized O(1) per expired item. Redis list operations occur inside the atomic script. Cost/limit should stay small for this algorithm.

### Sliding counter

Estimate used = current + previous * (1 - elapsed/W). With 50 previous tokens, half a window elapsed and 10 current tokens, estimated usage is 35. The decision uses that weighted estimate. It costs constant memory but does not know the true distribution of earlier traffic. Retry is an estimate using the decay of the previous counter, then the next window if necessary.

### Token bucket

Maintain a bounded token balance, replenished by rate * elapsed_time. Allow if balance >= cost; subtract cost only on acceptance. Capacity 100 and rate 2 tokens/sec permits a burst of 100, then roughly one token per 500 ms. Redis stores floating-point tokens; numerical precision and time granularity apply. TTL is at least a full refill period, so idle expiration is equivalent to having a full bucket.

## 5. Core CSE engineering

- **DSA:** hash maps, deque, FIFO expiry, weighted arithmetic and algorithm complexity.
- **OS:** thread scheduling, mutex critical sections, thread-local resources, clock choices, memory pressure. The local mutex protects one process; it cannot coordinate machines.
- **Networking:** HTTP, request/response status, TCP Redis connection, connection/read-write timeout, Nginx routing. A timeout can mean an operation completed without a response; treating it as a safe retry can double-charge quota.
- **DBMS:** atomic read-modify-write, shared key-value storage, TTL and memory policies; Lua atomicity is not ACID rollback (script errors can leave partial writes).
- **OOP:** IRateLimiter interface, interchangeable Strategy implementations, factory, dependency injection of IClock, RedisStore adapter.
- **Distributed systems:** shared state and cross-node consistency for a single Redis primary; availability vs quota enforcement (fail closed). No Raft, multi-primary replication or exactly-once delivery is implemented.
- **Software engineering:** CI, release-mode checks, integration tests, metrics, benchmark methodology and explicit limits.

## 6. Failure behavior and operational constraints

Transport or store errors return 503 and no traffic is silently approved. The caller must honor this; a service that ignores 503 defeats enforcement. The connection is discarded on I/O error and a subsequent request reconnects. Explicit NOSCRIPT means no check happened and is safe to reload/re-execute; a timeout is ambiguous and is not retried. Redis TIME reduces cross-host skew; abrupt Redis wall-clock adjustment can still change window behavior.

The Redis server is one point of failure and the demo has no persistence; restarting resets quota state. Authentication, TLS, trusted principal derivation, Redis ACLs, HA/persistence, config loading, local eviction and a production load test remain next steps. Do not expose this decision API publicly. The demo accepts caller-generated keys and assumes trusted callers enforce decisions.

See [benchmarks](benchmarks.md) for measured local performance versus HTTP test methodology.

## 7. Dashboard and public demonstration

Nginx serves the checked-in dashboard at / and forwards other paths to C++ replicas. Each configured replica includes an X-Limiter-Node response header for dashboard attribution. Live mode sends bounded synthetic checks to the same local origin (only enabled on loopback after a health check); it never uses the public simulation to grant real quotas. The separate browser simulation models all four rules and allows shared vs independent state experiments with a virtual clock. Its results are educational, and the evidence section labels real CI measurements separately.
