#include <algorithm>
#include <atomic>
#include <chrono>
#include <iomanip>
#include <iostream>
#include <memory>
#include <string>
#include <thread>
#include <vector>
#include "ratelimiter/core.hpp"
using namespace ratelimiter;
using Timer = std::chrono::steady_clock;
int main() {
  constexpr int requests = 120000;
  std::cout << "algorithm,threads,keys,requests,allowed,checks_per_second,p50_us,p99_us\n";
  for (const auto& [name, alg] : std::vector<std::pair<std::string, Algorithm>>{
      {"fixed", Algorithm::fixed_window}, {"log", Algorithm::sliding_window_log},
      {"counter", Algorithm::sliding_window_counter}, {"bucket", Algorithm::token_bucket}}) {
    for (int threads : {1, 8}) for (int keys : {1, 256}) {
      auto clock = std::make_shared<FakeClock>(10000);
      auto limiter = make_limiter({name, alg, 64, 1000, 64}, clock);
      std::vector<std::string> ids;
      for (int k = 0; k < keys; ++k) ids.push_back(std::to_string(k));
      std::vector<std::vector<double>> samples(threads);
      std::vector<int> accepted(threads);
      std::atomic<int> ready{0}; std::atomic<bool> start{false};
      std::vector<std::thread> workers;
      for (int t = 0; t < threads; ++t) workers.emplace_back([&, t] {
        auto& s = samples[t]; s.reserve(requests / threads);
        ++ready; while (!start.load(std::memory_order_acquire)) std::this_thread::yield();
        for (int i = t; i < requests; i += threads) {
          auto b = Timer::now(); auto d = limiter->check(ids[i % keys]); auto e = Timer::now();
          s.push_back(std::chrono::duration<double, std::micro>(e-b).count()); accepted[t] += d.allowed;
        }
      });
      while (ready.load() != threads) std::this_thread::yield();
      auto b = Timer::now(); start.store(true, std::memory_order_release);
      for (auto& w : workers) w.join();
      double seconds = std::chrono::duration<double>(Timer::now()-b).count();
      std::vector<double> all; int count = 0;
      for (int t = 0; t < threads; ++t) { all.insert(all.end(), samples[t].begin(), samples[t].end()); count += accepted[t]; }
      std::sort(all.begin(), all.end());
      std::cout << name << ',' << threads << ',' << keys << ',' << requests << ',' << count << ','
                << std::fixed << std::setprecision(2) << requests/seconds << ',' << all[(all.size()-1)/2] << ',' << all[(all.size()-1)*99/100] << '\n';
    }
  }
}
