FROM ubuntu:24.04 AS build
RUN apt-get update && apt-get install -y --no-install-recommends build-essential cmake ca-certificates curl pkg-config libhiredis-dev && rm -rf /var/lib/apt/lists/*
WORKDIR /src
COPY . .
RUN cmake -S . -B build -DCMAKE_BUILD_TYPE=Release && cmake --build build -j2 && ctest --test-dir build --output-on-failure

FROM ubuntu:24.04
RUN apt-get update && apt-get install -y --no-install-recommends libhiredis-dev && rm -rf /var/lib/apt/lists/* && useradd --system --uid 10001 limiter
COPY --from=build /src/build/rate-limiter /usr/local/bin/rate-limiter
COPY lua/check.lua /opt/ratelimiter/check.lua
ENV REDIS_SCRIPT_PATH=/opt/ratelimiter/check.lua
USER limiter
EXPOSE 8081
ENTRYPOINT ["rate-limiter"]
