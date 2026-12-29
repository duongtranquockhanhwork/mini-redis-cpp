FROM ubuntu:24.04 AS build
RUN apt-get update && apt-get install -y --no-install-recommends g++ cmake ninja-build
WORKDIR /src
COPY . .
RUN cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release && cmake --build build && ./build/tests/unit-tests

FROM ubuntu:24.04
# redis-tools provides redis-cli and redis-benchmark for trying the server out.
RUN apt-get update && apt-get install -y --no-install-recommends redis-tools \
    && rm -rf /var/lib/apt/lists/* \
    && useradd --system mini && mkdir /data && chown mini /data
COPY --from=build /src/build/mini-redis /usr/local/bin/
USER mini
WORKDIR /data
VOLUME /data
EXPOSE 6379
# exec form: the server is PID 1 and receives SIGTERM from "docker stop".
ENTRYPOINT ["mini-redis", "--bind", "0.0.0.0", "--appendonly", "yes"]
