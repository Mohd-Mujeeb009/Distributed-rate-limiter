#include <atomic>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <memory>
#include <thread>
#include <vector>
#include "ratelimiter/core.hpp"

using namespace ratelimiter;
#define CHECK(expr) do { if (!(expr)) { std::cerr << "FAILED line " << __LINE__ << ": " << #expr << '\n'; std::exit(1); } } while (false)

int main() {
  auto clock = std::make_shared<FakeClock>();
  auto bucket = make_limiter({"bucket", Algorithm::token_bucket, 5, 1000, 1}, clock);
  CHECK(bucket->check("alice", 5).allowed);
  CHECK(!bucket->check("alice").allowed);
  CHECK(bucket->check("alice").retry_after_ms == 1000);
  clock->advance(500);
  CHECK(!bucket->check("alice").allowed);
  clock->advance(500);
  CHECK(bucket->check("alice").allowed);
  CHECK(bucket->check("bob", 5).allowed);

  auto fixed = make_limiter({"fixed", Algorithm::fixed_window, 2, 1000, 0}, clock);
  CHECK(fixed->check("a").allowed);
  CHECK(!fixed->check("a", std::numeric_limits<std::uint64_t>::max()).allowed);
  CHECK(fixed->check("a").allowed);
  CHECK(!fixed->check("a").allowed);
  clock->advance(1000);
  CHECK(fixed->check("a", 2).allowed);

  auto log = make_limiter({"log", Algorithm::sliding_window_log, 3, 1000, 0}, clock);
  CHECK(log->check("a").allowed);
  clock->advance(400);
  CHECK(log->check("a", 2).allowed);
  CHECK(log->check("a", 2).retry_after_ms == 1000);
  clock->advance(600);
  CHECK(log->check("a").allowed);
  CHECK(!log->check("a").allowed);
  clock->advance(400);
  CHECK(log->check("a", 2).allowed);

  auto rolling = std::make_shared<FakeClock>();
  auto counter = make_limiter({"counter", Algorithm::sliding_window_counter, 10, 1000, 0}, rolling);
  CHECK(counter->check("a", 10).allowed);
  rolling->advance(1000);
  CHECK(!counter->check("a").allowed);
  CHECK(counter->check("a").retry_after_ms == 100);
  rolling->advance(500);
  CHECK(counter->check("a", 5).allowed);
  CHECK(!counter->check("a").allowed);
  rolling->advance(2000);
  CHECK(counter->check("a", 10).allowed);

  for (auto alg : {Algorithm::fixed_window, Algorithm::sliding_window_log,
                   Algorithm::sliding_window_counter, Algorithm::token_bucket}) {
    auto concurrent = make_limiter({"c", alg, 100, 1000, 0}, std::make_shared<FakeClock>());
    CHECK(!concurrent->check("shared", 0).allowed);
    std::atomic<int> accepted{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < 16; ++t) threads.emplace_back([&] { for (int i = 0; i < 100; ++i) accepted += concurrent->check("shared").allowed; });
    for (auto& thread : threads) thread.join();
    CHECK(accepted == 100);
    CHECK(concurrent->check("other", 100).allowed);
  }
  try {
    (void)make_limiter({"bad", Algorithm::fixed_window, 1, 0, 0}, clock);
    CHECK(false);
  } catch (const std::invalid_argument&) {}
  std::cout << "all algorithm, validation, weighted-cost and concurrency tests passed\n";
}
