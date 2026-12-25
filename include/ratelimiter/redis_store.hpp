#pragma once
#include "ratelimiter/core.hpp"
#include <hiredis/hiredis.h>

namespace ratelimiter {
class StoreError : public std::runtime_error {
 public:
  using std::runtime_error::runtime_error;
};

// Standalone Redis, one connection per HTTP worker thread; no shared socket races.
class RedisStore {
 public:
  RedisStore(const std::string& url, std::string script);
  Decision check(const Rule& rule, const std::string& key, std::uint64_t cost) const;
  void ping() const;
 private:
  std::string host_, script_;
  int port_{6379};
};

class RedisLimiter final : public IRateLimiter {
 public:
  RedisLimiter(Rule rule, std::shared_ptr<RedisStore> store)
      : rule_(std::move(rule)), store_(std::move(store)) {}
  Decision check(const std::string& key, std::uint64_t cost = 1) override {
    return store_->check(rule_, key, cost);
  }
 private:
  Rule rule_;
  std::shared_ptr<RedisStore> store_;
};
}  // namespace ratelimiter
