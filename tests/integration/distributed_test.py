"""Run against the local compose topology. Stops and restarts only its Redis service."""
import concurrent.futures
import json
from pathlib import Path
import subprocess
import time
import urllib.error
import urllib.request
import uuid

NODES = [8082, 8083, 8084]


def request(port, path, body=None):
    data = None if body is None else json.dumps(body).encode()
    req = urllib.request.Request(f"http://127.0.0.1:{port}{path}", data=data,
                                 headers={"Content-Type": "application/json"})
    try:
        with urllib.request.urlopen(req, timeout=5) as response:
            return response.status, json.load(response)
    except urllib.error.HTTPError as exc:
        return exc.code, json.load(exc)


def check(port, key, rule="login_strict", cost=1):
    return request(port, "/v1/check", {"key": key, "rule": rule, "cost": cost})


def wait_ready():
    deadline = time.monotonic() + 60
    while time.monotonic() < deadline:
        try:
            if all(request(p, "/readyz")[0] == 200 for p in NODES + [8081]):
                return
        except (OSError, urllib.error.URLError):
            pass
        time.sleep(0.5)
    raise RuntimeError("Compose nodes not ready")


def compose(*args):
    subprocess.run(["docker", "compose", *args], check=True)


def key(label):
    return label + ":" + uuid.uuid4().hex


def main():
    wait_ready()
    assert all(request(p, "/healthz")[1]["store"] == "redis" for p in NODES)
    with urllib.request.urlopen("http://127.0.0.1:8081/", timeout=5) as response:
        assert "RateLimit Lab" in response.read().decode()
        assert "text/html" in response.headers.get("Content-Type", "")
    for i, port in enumerate(NODES, start=1):
        req = urllib.request.Request(f"http://127.0.0.1:{port}/v1/check",
            data=json.dumps({"key": key("node"), "rule": "login_strict", "cost": 1}).encode(),
            headers={"Content-Type": "application/json"})
        with urllib.request.urlopen(req, timeout=5) as response:
            assert response.headers["X-Limiter-Node"] == f"limiter{i}"
    req = urllib.request.Request("http://127.0.0.1:8081/v1/check",
        data=json.dumps({"key": key("proxy"), "rule": "login_strict", "cost": 1}).encode(),
        headers={"Content-Type": "application/json"})
    with urllib.request.urlopen(req, timeout=5) as response:
        assert response.headers["X-Limiter-Node"] in {"limiter1", "limiter2", "limiter3"}
    print("PASS: dashboard HTML and real replica headers through direct nodes and proxy")
    # Concurrent clients hit different replicas. A local counter per node would allow 15.
    shared = key("shared")
    with concurrent.futures.ThreadPoolExecutor(max_workers=16) as pool:
        results = list(pool.map(lambda i: check(NODES[i % 3], shared), range(60)))
    assert sum(code == 200 for code, _ in results) == 5, results
    assert sum(code == 429 for code, _ in results) == 55, results
    assert check(8081, shared)[0] == 429  # also verify the public proxy
    print("PASS: 60 concurrent checks across three replicas: exactly 5 allowed")

    weighted = key("weighted")
    assert check(8082, weighted, cost=4)[1]["remaining"] == 1
    assert check(8083, weighted, cost=2)[0] == 429
    assert check(8084, weighted)[0] == 200  # denied cost did not consume quota
    assert check(8082, weighted)[0] == 429
    assert check(8082, key("independent"), cost=5)[0] == 200
    for cost in [0, -1, 1.5, "1", 6, 2**64 - 1]:
        assert check(8082, key("invalid"), cost=cost)[0] == 400
    print("PASS: weighted costs, rejected cost, key isolation, invalid input")

    token = key("bucket")
    assert check(8082, token, "api_default", 100)[0] == 200
    assert check(8083, token, "api_default", 100)[0] == 429
    time.sleep(0.65)  # refill rate is 2 tokens per second
    assert check(8084, token, "api_default")[0] == 200
    # Do not accidentally test across fixed-window boundaries.
    for _ in range(10):
        fixed = key("fixed")
        status, decision = check(8082, fixed, "fixed_demo", 5)
        assert status == 200
        if decision["reset_ms"] > 2000:
            assert check(8083, fixed, "fixed_demo")[0] == 429
            break
        time.sleep(0.5)
    else:
        raise AssertionError("could not obtain a stable fixed window")
    counter = key("counter")
    assert check(8082, counter, "search", 50)[0] == 200
    assert check(8083, counter, "search", 50)[0] == 429
    print("PASS: Redis token bucket, fixed window and sliding counter")

    # Exercise expiration quickly through the same Lua script, using a test-only key.
    script = (Path(__file__).resolve().parents[2] / "lua/check.lua").read_text()
    cmd = ["docker", "compose", "exec", "-T", "redis", "redis-cli", "--raw"]
    sha = subprocess.check_output(cmd + ["-x", "SCRIPT", "LOAD"], input=script, text=True).strip()
    expiry_key = key("integration:expiry")
    def expiry_check():
        return subprocess.check_output(cmd + ["EVALSHA", sha, "1", expiry_key,
                                             "sliding_window_log", "1", "2000", "0", "1"], text=True).splitlines()
    assert expiry_check()[0] == "1"
    ttl = int(subprocess.check_output(cmd + ["PTTL", expiry_key], text=True))
    assert 0 < ttl <= 2000, ttl
    time.sleep(2.1)
    assert expiry_check()[0] == "1"
    print("PASS: idle quota state expires and restores capacity")

    compose("exec", "-T", "redis", "redis-cli", "SCRIPT", "FLUSH")
    assert check(8083, weighted)[0] == 429
    print("PASS: NOSCRIPT reload retains quota state")

    try:
        compose("stop", "redis")
        assert request(8082, "/healthz")[0] == 200
        assert request(8082, "/readyz")[0] == 503
        assert check(8083, key("outage"))[0] == 503
        print("PASS: Redis outage returns 503, never a fresh local quota")
    finally:
        compose("start", "redis")
    wait_ready()
    assert check(8084, key("recovered"))[0] == 200
    print("PASS: reconnect after Redis restart (ephemeral demo state resets)")


if __name__ == "__main__":
    main()
