#!/usr/bin/env sh
set -eu
key="demo:$(date +%s):$$"
# Exactly five successes and two rejections, absent another caller using this key.
for i in 1 2 3 4 5 6 7; do
  curl -sS -o /dev/null -w '%{http_code}\n' -H 'Content-Type: application/json' \
    -d "{\"key\":\"$key\",\"rule\":\"login_strict\",\"cost\":1}" http://localhost:8081/v1/check
done
