#include <atomic>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <iterator>
#include <memory>
#include <stdexcept>
#include <string>
#include <unordered_map>

#include <httplib.h>
#include <nlohmann/json.hpp>
#include "ratelimiter/core.hpp"
#include "ratelimiter/redis_store.hpp"

using json = nlohmann::json;
using namespace ratelimiter;

int main() try {
  auto clock = std::make_shared<SystemClock>();
  const std::unordered_map<std::string, Rule> rules{
      {"api_default", {"api_default", Algorithm::token_bucket, 100, 60000, 2}},
      {"login_strict", {"login_strict", Algorithm::sliding_window_log, 5, 60000, 0}},
      {"search", {"search", Algorithm::sliding_window_counter, 50, 10000, 0}},
      {"fixed_demo", {"fixed_demo", Algorithm::fixed_window, 5, 10000, 0}},
  };
  std::shared_ptr<RedisStore> redis;
  if (const auto* url = std::getenv("REDIS_URL"); url && *url) {
    const auto* path = std::getenv("REDIS_SCRIPT_PATH");
    std::ifstream file(path ? path : "lua/check.lua");
    if (!file) throw std::runtime_error("cannot read Redis script");
    redis = std::make_shared<RedisStore>(url, std::string(std::istreambuf_iterator<char>(file), {}));
  }
  const std::string store = redis ? "redis" : "in-memory";
  const std::string instance = std::getenv("INSTANCE_ID") ? std::getenv("INSTANCE_ID") : "local";
  if (instance != "local" && instance != "limiter1" && instance != "limiter2" && instance != "limiter3")
    throw std::invalid_argument("invalid INSTANCE_ID");
  const auto limiters = [&] {
    std::unordered_map<std::string, std::unique_ptr<IRateLimiter>> result;
    for (const auto& [name, rule] : rules) {
      if (redis) result[name] = std::make_unique<RedisLimiter>(rule, redis);
      else result[name] = make_limiter(rule, clock);
    }
    return result;
  }();
  std::atomic<std::uint64_t> allowed{0}, blocked{0}, errors{0}, invalid{0};
  httplib::Server server;
  server.set_payload_max_length(4096);

  server.Get("/healthz", [&](const httplib::Request&, httplib::Response& res) {
    res.set_content(json{{"status", "ok"}, {"store", store}, {"instance", instance}}.dump(), "application/json");
  });
  server.Get("/readyz", [&](const httplib::Request&, httplib::Response& res) {
    try {
      if (redis) redis->ping();
      res.set_content(json{{"status", "ready"}, {"store", store}}.dump(), "application/json");
    } catch (const StoreError&) {
      res.status = 503;
      res.set_content(R"({"status":"unavailable","store":"redis"})", "application/json");
    }
  });
  server.Get("/v1/rules", [&](const httplib::Request&, httplib::Response& res) {
    json out = json::array();
    for (const auto& [name, rule] : rules) out.push_back({{"name", name}, {"limit", rule.limit}, {"window_ms", rule.window_ms}, {"refill_per_sec", rule.refill_per_sec}});
    res.set_content(out.dump(), "application/json");
  });
  server.Get("/metrics", [&](const httplib::Request&, httplib::Response& res) {
    res.set_content("# TYPE rate_limiter_requests_total counter\nrate_limiter_requests_total{decision=\"allowed\"} " +
                    std::to_string(allowed.load()) + "\nrate_limiter_requests_total{decision=\"blocked\"} " +
                    std::to_string(blocked.load()) + "\nrate_limiter_requests_total{decision=\"store_error\"} " +
                    std::to_string(errors.load()) + "\nrate_limiter_requests_total{decision=\"invalid\"} " +
                    std::to_string(invalid.load()) + "\n", "text/plain; version=0.0.4");
  });
  server.Post("/v1/check", [&](const httplib::Request& req, httplib::Response& res) {
    res.set_header("X-Limiter-Node", instance);
    try {
      const auto body = json::parse(req.body);
      const auto key = body.at("key").get<std::string>();
      const auto rule_name = body.at("rule").get<std::string>();
      if (!limiters.contains(rule_name) || key.empty() || key.size() > 256)
        throw std::invalid_argument("invalid key or rule");
      std::uint64_t cost = 1;
      if (body.contains("cost")) {
        const auto& value = body.at("cost");
        if (!value.is_number_integer()) throw std::invalid_argument("cost must be a positive integer");
        if (!value.is_number_unsigned() && value.get<std::int64_t>() <= 0)
          throw std::invalid_argument("cost must be a positive integer");
        cost = value.get<std::uint64_t>();
      }
      if (!cost || cost > rules.at(rule_name).limit) throw std::invalid_argument("cost exceeds rule capacity");
      const auto d = limiters.at(rule_name)->check(key, cost);
      (d.allowed ? allowed : blocked).fetch_add(1);
      res.status = d.allowed ? 200 : 429;
      res.set_header("X-RateLimit-Limit", std::to_string(d.limit));
      res.set_header("X-RateLimit-Remaining", std::to_string(d.remaining));
      if (!d.allowed) res.set_header("Retry-After", std::to_string((d.retry_after_ms + 999) / 1000));
      res.set_content(json{{"allowed", d.allowed}, {"limit", d.limit}, {"remaining", d.remaining},
          {"reset_ms", d.reset_ms}, {"retry_after_ms", d.retry_after_ms}}.dump(), "application/json");
    } catch (const StoreError&) {
      errors.fetch_add(1);
      res.status = 503; // Fail closed: never silently give each replica a new quota.
      res.set_header("Retry-After", "1");
      res.set_content(R"({"error":"quota store unavailable","allowed":false})", "application/json");
    } catch (const json::exception&) {
      invalid.fetch_add(1);
      res.status = 400;
      res.set_content(R"({"error":"invalid JSON request"})", "application/json");
    } catch (const std::invalid_argument& e) {
      invalid.fetch_add(1);
      res.status = 400;
      res.set_content(json{{"error", e.what()}}.dump(), "application/json");
    } catch (const std::exception&) {
      errors.fetch_add(1);
      res.status = 500;
      res.set_content(R"({"error":"internal error"})", "application/json");
    }
  });
  const int port = std::getenv("PORT") ? std::stoi(std::getenv("PORT")) : 8081;
  if (port < 1 || port > 65535 || !server.listen("0.0.0.0", port)) throw std::runtime_error("cannot bind HTTP port");
  return 0;
} catch (const std::exception& e) {
  std::cerr << "rate-limiter: " << e.what() << '\n';
  return 1;
}
