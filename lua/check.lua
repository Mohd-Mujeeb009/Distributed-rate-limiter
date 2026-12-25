-- One atomic check; Redis TIME is the shared clock for all replicas.
-- KEYS[1]: isolated rule/key; ARGV: algorithm, limit, window_ms, refill_per_sec, cost.
local algorithm = ARGV[1]
local limit, window, rate, cost = tonumber(ARGV[2]), tonumber(ARGV[3]), tonumber(ARGV[4]), tonumber(ARGV[5])
if not limit or not window or not rate or not cost or limit < 1 or limit > 1000000
    or window < 1 or window > 86400000 or cost < 1 or cost > limit or cost ~= math.floor(cost) then
  return redis.error_reply('invalid rule or cost')
end
local time = redis.call('TIME')
local now = tonumber(time[1]) * 1000 + math.floor(tonumber(time[2]) / 1000)
local key = KEYS[1]
local allowed, remaining, reset, retry
if algorithm == 'fixed_window' then
  local epoch = math.floor(now / window)
  local state = redis.call('HMGET', key, 'epoch', 'count')
  local count = tonumber(state[1]) == epoch and tonumber(state[2]) or 0
  allowed = cost <= limit - count
  if allowed then count = count + cost end
  reset = window - now % window
  redis.call('HSET', key, 'epoch', epoch, 'count', count)
  redis.call('PEXPIRE', key, reset)
  remaining, retry = limit - count, reset
elseif algorithm == 'sliding_window_log' then
  -- A FIFO list stores one timestamp per accepted token (weighted costs supported).
  while true do
    local oldest = redis.call('LINDEX', key, 0)
    if not oldest or tonumber(oldest) + window > now then break end
    redis.call('LPOP', key)
  end
  local count = redis.call('LLEN', key)
  allowed = cost <= limit - count
  if allowed then
    for i = 1, cost do redis.call('RPUSH', key, now) end
    count = count + cost
  end
  remaining = limit - count
  local oldest = redis.call('LINDEX', key, 0)
  reset = oldest and math.max(1, tonumber(oldest) + window - now) or 0
  retry = reset
  if not allowed then
    retry = math.max(1, tonumber(redis.call('LINDEX', key, cost - remaining - 1)) + window - now)
  end
  local newest = redis.call('LINDEX', key, -1)
  if newest then redis.call('PEXPIRE', key, math.max(1, tonumber(newest) + window - now)) end
elseif algorithm == 'sliding_window_counter' then
  local epoch = math.floor(now / window)
  local state = redis.call('HMGET', key, 'epoch', 'current', 'previous')
  local old = tonumber(state[1])
  local current, previous = tonumber(state[2]) or 0, tonumber(state[3]) or 0
  if old ~= epoch then
    previous = old == epoch - 1 and current or 0
    current = 0
  end
  local estimated = previous * (1 - (now % window) / window) + current
  allowed = estimated + cost <= limit
  if allowed then current = current + cost end
  remaining = limit - math.min(limit, math.ceil(estimated + (allowed and cost or 0)))
  reset = window - now % window
  retry = reset
  if not allowed then
    local within = previous > 0 and math.ceil(math.max(0, estimated + cost - limit) * window / previous) or reset + 1
    if within <= reset then retry = within
    elseif current > 0 then retry = reset + math.ceil(math.max(0, current + cost - limit) * window / current) end
  end
  redis.call('HSET', key, 'epoch', epoch, 'current', current, 'previous', previous)
  redis.call('PEXPIRE', key, reset + window)
elseif algorithm == 'token_bucket' then
  if rate <= 0 or rate > 1000000 then return redis.error_reply('invalid refill rate') end
  local state = redis.call('HMGET', key, 'tokens', 'updated')
  local tokens = tonumber(state[1]) or limit
  local updated = tonumber(state[2]) or now
  tokens = math.min(limit, tokens + math.max(0, now - updated) * rate / 1000)
  allowed = tokens >= cost
  if allowed then tokens = tokens - cost end
  remaining = math.floor(tokens)
  reset = math.ceil((allowed and (limit - tokens) or math.max(0, cost - tokens)) * 1000 / rate)
  retry = reset
  redis.call('HSET', key, 'tokens', string.format('%.17g', tokens), 'updated', math.max(now, updated))
  redis.call('PEXPIRE', key, math.max(1, math.ceil(limit * 1000 / rate)))
else
  return redis.error_reply('unknown algorithm')
end
return {allowed and 1 or 0, remaining, reset, allowed and 0 or math.max(1, retry)}
