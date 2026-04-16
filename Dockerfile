# ── Build stage ───────────────────────────────────────────────────────
FROM ubuntu:24.04 AS builder

RUN apt-get update && apt-get install -y --no-install-recommends \
        cmake gcc g++ make git \
        libcurl4-openssl-dev libssl-dev ca-certificates \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /src
COPY . .

RUN cmake -B build -DCMAKE_BUILD_TYPE=Release \
    && cmake --build build -j$(nproc)

# ── etcd binary (static, from official release) ──────────────────────
FROM ubuntu:24.04 AS etcd-fetch

RUN apt-get update && apt-get install -y --no-install-recommends curl ca-certificates \
    && rm -rf /var/lib/apt/lists/*

ARG ETCD_VERSION=v3.5.12
ARG TARGETARCH=amd64

RUN curl -fsSL "https://github.com/etcd-io/etcd/releases/download/${ETCD_VERSION}/etcd-${ETCD_VERSION}-linux-${TARGETARCH}.tar.gz" \
    | tar xz --strip-components=1 -C /usr/local/bin/ \
        etcd-${ETCD_VERSION}-linux-${TARGETARCH}/etcd \
        etcd-${ETCD_VERSION}-linux-${TARGETARCH}/etcdctl

# ── Runtime stage ─────────────────────────────────────────────────────
FROM ubuntu:24.04

RUN apt-get update && apt-get install -y --no-install-recommends \
        libcurl4t64 libssl3t64 ca-certificates curl \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /opt/smart-alb

# etcd
COPY --from=etcd-fetch /usr/local/bin/etcd     /usr/local/bin/etcd
COPY --from=etcd-fetch /usr/local/bin/etcdctl  /usr/local/bin/etcdctl

# smart-alb binaries + plugins
COPY --from=builder /src/build/smart-alb            ./smart-alb
COPY --from=builder /src/build/libplugin-*.so        ./
COPY --from=builder /src/build/_deps/cjson-build/libcjson.so* /usr/lib/

# Configs
COPY config/alb-standalone.json  ./config/alb.json
COPY config/alb.json             ./config/alb-full.json
COPY entrypoint.sh               ./entrypoint.sh
COPY cli/albctl                  /usr/local/bin/albctl
COPY ui/dashboard.html           ./ui/dashboard.html
COPY ui/vertex-logo.png          ./ui/vertex-logo.png

RUN ldconfig && chmod +x ./entrypoint.sh /usr/local/bin/albctl

# Persistent etcd data
VOLUME /var/lib/etcd

EXPOSE 8080 9090

HEALTHCHECK --interval=5s --timeout=2s --retries=3 \
    CMD curl -sf http://localhost:9090/health || exit 1

# ── Run modes ─────────────────────────────────────────────────────────
#
# Single container (embedded etcd):
#   docker run -p 8080:8080 -p 9090:9090 smart-alb
#
# With custom config:
#   docker run -v /my/alb.json:/opt/smart-alb/config/alb.json smart-alb
#
# External etcd (skip embedded):
#   docker run -e EXTERNAL_ETCD=1 -v /my/alb.json:/opt/smart-alb/config/alb.json smart-alb
#
ENTRYPOINT ["./entrypoint.sh"]
