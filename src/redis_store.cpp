#include "ratelimiter/redis_store.hpp"
#include <charconv>
#include <string_view>
#include <vector>

namespace ratelimiter {
namespace {
using Context = std::unique_ptr<redisContext, decltype(&redisFree)>;
using Reply = std::unique_ptr<redisReply, decltype(&freeReplyObject)>;

struct Connection {
  Context context{nullptr, redisFree};
  std::string host, script, sha;
  int port{};
};

thread_local Connection connection;

redisContext* connect(const std::string& host, int port) {
  if (connection.host != host || connection.port != port || !connection.context || connection.context->err) {
    connection.context.reset();
    connection.sha.clear();
    connection.script.clear();
    const timeval timeout{0, 500000};
    connection.context.reset(redisConnectWithTimeout(host.c_str(), port, timeout));
    if (!connection.context || connection.context->err || redisSetTimeout(connection.context.get(), timeout) != REDIS_OK) {
      connection.context.reset();
      throw StoreError("Redis connection unavailable");
    }
    connection.host = host;
    connection.port = port;
  }
  return connection.context.get();
}

Reply command(redisContext* ctx, const std::vector<std::string>& args) {
  std::vector<const char*> argv;
  std::vector<std::size_t> lengths;
  for (const auto& arg : args) { argv.push_back(arg.data()); lengths.push_back(arg.size()); }
  Reply reply(static_cast<redisReply*>(redisCommandArgv(ctx, static_cast<int>(argv.size()), argv.data(), lengths.data())), freeReplyObject);
  if (!reply) {
    // A timed-out check might already have committed. Never blindly retry it.
    connection.context.reset();
    connection.sha.clear();
    throw StoreError("Redis command unavailable; outcome may be unknown");
  }
  return reply;
}

void load_script(redisContext* ctx, const std::string& script) {
  auto reply = command(ctx, {"SCRIPT", "LOAD", script});
  if (reply->type != REDIS_REPLY_STRING || reply->len != 40) throw StoreError("Redis script load failed");
  connection.sha.assign(reply->str, reply->len);
  connection.script = script;
}

std::string algorithm_name(Algorithm algorithm) {
  switch (algorithm) {
    case Algorithm::fixed_window: return "fixed_window";
    case Algorithm::sliding_window_log: return "sliding_window_log";
    case Algorithm::sliding_window_counter: return "sliding_window_counter";
    case Algorithm::token_bucket: return "token_bucket";
  }
  throw std::invalid_argument("unknown algorithm");
}
}  // namespace

RedisStore::RedisStore(const std::string& url, std::string script) : script_(std::move(script)) {
  constexpr std::string_view scheme = "redis://";
  if (!url.starts_with(scheme) || script_.empty()) throw std::invalid_argument("expected redis://host:port and nonempty script");
  auto authority = url.substr(scheme.size());
  const auto colon = authority.rfind(':');
  host_ = authority.substr(0, colon);
  if (host_.empty() || host_.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.-") != std::string::npos)
    throw std::invalid_argument("Redis URL must be a standalone hostname or IPv4 address");
  if (colon != std::string::npos) {
    auto port = authority.substr(colon + 1);
    const auto [end, ec] = std::from_chars(port.data(), port.data() + port.size(), port_);
    if (ec != std::errc{} || end != port.data()+port.size() || port_ < 1 || port_ > 65535)
      throw std::invalid_argument("invalid Redis port");
  }
}

void RedisStore::ping() const {
  auto reply = command(connect(host_, port_), {"PING"});
  if (reply->type != REDIS_REPLY_STATUS || std::string_view(reply->str, reply->len) != "PONG")
    throw StoreError("Redis ping failed");
}

Decision RedisStore::check(const Rule& rule, const std::string& key, std::uint64_t cost) const {
  if (cost == 0 || cost > rule.limit) throw std::invalid_argument("cost outside quota");
  auto* ctx = connect(host_, port_);
  if (connection.sha.empty() || connection.script != script_) load_script(ctx, script_);
  const auto algorithm = algorithm_name(rule.algorithm);
  const std::string redis_key = "ratelimiter:v2:" + rule.name + ":" + algorithm + ":" + std::to_string(rule.limit)
      + ":" + std::to_string(rule.window_ms) + ":" + std::to_string(rule.refill_per_sec) + ":" + key;
  std::vector<std::string> args{"EVALSHA", connection.sha, "1", redis_key, algorithm, std::to_string(rule.limit),
      std::to_string(rule.window_ms), std::to_string(rule.refill_per_sec), std::to_string(cost)};
  auto reply = command(ctx, args);
  if (reply->type == REDIS_REPLY_ERROR && std::string_view(reply->str, reply->len).starts_with("NOSCRIPT")) {
    load_script(ctx, script_);  // NOSCRIPT proves the check was not executed.
    args[1] = connection.sha;
    reply = command(ctx, args);
  }
  if (reply->type != REDIS_REPLY_ARRAY || reply->elements != 4) throw StoreError("Redis script failed");
  std::uint64_t values[4]{};
  for (std::size_t i = 0; i < 4; ++i) {
    auto* e = reply->element[i];
    if (!e || e->type != REDIS_REPLY_INTEGER || e->integer < 0) throw StoreError("invalid Redis decision");
    values[i] = static_cast<std::uint64_t>(e->integer);
  }
  if (values[0] > 1 || values[1] > rule.limit) throw StoreError("invalid Redis quota");
  return {values[0] == 1, rule.limit, values[1], values[2], values[3]};
}
}  // namespace ratelimiter
