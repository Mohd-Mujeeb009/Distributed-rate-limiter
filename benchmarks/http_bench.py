"""Closed-loop HTTP benchmark, standard library only; prints measured CSV."""
import argparse
import concurrent.futures
import csv
import http.client
import json
import math
import sys
import time
import uuid
from urllib.parse import urlparse


def run(url, rule, clients, requests, key_count):
    parsed = urlparse(url)
    prefix = uuid.uuid4().hex

    def worker(worker_id):
        connection = http.client.HTTPConnection(parsed.hostname, parsed.port or 80, timeout=5)
        timings, counts = [], {200: 0, 429: 0, "error": 0}
        try:
            for index in range(worker_id, requests, clients):
                payload = json.dumps({"key": f"bench:{prefix}:{index % key_count}", "rule": rule})
                started = time.perf_counter()
                try:
                    connection.request("POST", "/v1/check", payload, {"Content-Type": "application/json"})
                    response = connection.getresponse()
                    response.read()
                    status = response.status
                    counts[status if status in (200, 429) else "error"] += 1
                except (OSError, http.client.HTTPException):
                    counts["error"] += 1
                    connection.close()
                timings.append((time.perf_counter() - started) * 1000)
        finally:
            connection.close()
        return timings, counts

    started = time.perf_counter()
    with concurrent.futures.ThreadPoolExecutor(max_workers=clients) as pool:
        results = list(pool.map(worker, range(clients)))
    elapsed = time.perf_counter() - started
    times = sorted(t for timings, _ in results for t in timings)
    counts = {k: sum(c[k] for _, c in results) for k in (200, 429, "error")}
    quantile = lambda q: times[max(0, math.ceil(len(times) * q) - 1)]
    return [url, rule, clients, key_count, requests, counts[200], counts[429], counts["error"],
            f"{requests / elapsed:.2f}", f"{(counts[200]+counts[429]) / elapsed:.2f}",
            f"{quantile(.5):.3f}", f"{quantile(.99):.3f}"]


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--url", default="http://127.0.0.1:8081")
    parser.add_argument("--requests", type=int, default=1200)
    parser.add_argument("--clients", type=int, nargs="+", default=[1, 8, 32])
    parser.add_argument("--keys", type=int, default=64)
    args = parser.parse_args()
    if args.requests < 1 or args.keys < 1 or any(n < 1 for n in args.clients):
        parser.error("requests, keys and clients must be positive")
    writer = csv.writer(sys.stdout)
    writer.writerow(["url", "rule", "clients", "keys", "requests", "allowed", "blocked", "errors",
                     "attempts_per_second", "decisions_per_second", "p50_ms", "p99_ms"])
    errors = 0
    for rule in ("fixed_demo", "login_strict", "search", "api_default"):
        for n in args.clients:
            row = run(args.url, rule, n, args.requests, args.keys)
            writer.writerow(row)
            errors += row[7]
    return 1 if errors else 0


if __name__ == "__main__":
    sys.exit(main())
