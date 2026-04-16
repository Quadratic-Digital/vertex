<p align="center">
  <img src="ui/vertex-logo.png" alt="Vertex" width="200">
</p>

<h1 align="center">Vertex</h1>
<p align="center"><strong>See inside. Scale ahead.</strong></p>
<p align="center">
  A metrics-aware, self-scaling load balancer written in C.<br>
  By <a href="https://quadratic-digital.com">Quadratic Digital</a>.
</p>

---

Every load balancer guesses which backend is least loaded — by measuring response times, counting connections, or round-robining and hoping for the best. Vertex doesn't guess. Containers push their actual CPU and memory usage to Vertex every two seconds via a 22 KB sidecar agent. Vertex routes each request to the container with the lowest real load, and when it sees utilisation trending upward, it scales out before the threshold is crossed.

## Quick start

```bash
# Single container — embedded etcd, zero config
docker build -t vertex .
docker run -d -p 8080:8080 -p 9090:9090 vertex

# Or with docker compose (ALB + etcd + demo apps)
docker compose up --build
```

Then open [http://localhost:9090/ui](http://localhost:9090/ui) for the dashboard.

## Features

### HTTP/1.1 reverse proxy
Full request and response parsing with header inspection. Host-header virtual hosting and path-prefix routing with longest-match wins. `X-Forwarded-For` and `X-Real-IP` injection. Keep-alive on both client and upstream sides. WebSocket upgrade detection with automatic switch to bidirectional forwarding.

### Multi-service routing
Route table maps Host + path prefix → service name. Containers register with a service name via the agent. Requests are routed only to containers in the matching service pool. Wildcard host (`*`) for catch-all routes. Longest path prefix wins when multiple routes match.

```json
"routes": [
  { "host": "api.example.com", "path_prefix": "/", "service": "api" },
  { "host": "*", "path_prefix": "/api/v2", "service": "api-v2" },
  { "host": "*", "path_prefix": "/", "service": "frontend" }
]
```

### Sticky sessions
Per-route cookie-based session affinity. When enabled, Vertex injects a `Set-Cookie` header on first response binding the client to a specific container. Subsequent requests from that client go to the same container as long as it's healthy. Configurable cookie name and TTL.

### Metrics-aware routing
Each container pushes CPU and memory percentages every 2 seconds. Vertex computes a composite score (`0.6 × cpu + 0.4 × mem`, configurable weights) and routes to the container with the lowest score. New containers ramp from 10% → 100% routing weight over 90 seconds to avoid cold-start overload.

### Predictive auto-scaling
A 30-sample sliding window of composite scores feeds an OLS linear regression. Vertex extrapolates 60 seconds ahead. If the predicted load crosses the scale-out threshold while current load hasn't, Vertex fires a pre-emptive scale-out — scaling before the problem hits. Events are logged as `PREDICTIVE` vs `REACTIVE` so you can measure accuracy.

### Reactive auto-scaling
Scale-out when average composite score exceeds the threshold for N consecutive monitor intervals. Scale-in when it drops below a lower threshold for N intervals (respects a `min_containers` floor). Leader election via etcd ensures only one ALB node fires scale events. Configurable cooldowns prevent thrash.

### Circuit breaker
Per-container circuit breaker with three states: closed (normal) → open (tripped after consecutive failures) → half-open (testing with limited probes) → closed. Tripped containers are bypassed immediately — no wasted retries or timeouts on known-bad backends.

### Automatic retries
Retries up to 2 times on 502, 503, and 504 responses, each time selecting a different upstream via the router. Retry count is tracked in Prometheus metrics and access logs.

### Connection pooling
Per-worker upstream keep-alive connection pools. LIFO ordering (most recently used = most likely still alive). Configurable per-host limits and idle timeout with automatic reaping of stale connections.

### Rate limiting
Token bucket algorithm per client IP. Configurable rate (requests/sec) and burst size. Returns 429 Too Many Requests when exceeded. Stale entries automatically cleaned up.

### TLS termination
OpenSSL-based TLS 1.2+ at the proxy layer with session caching. Configure cert, key, and optional CA for mutual TLS.

### Active health checks
Background thread sends `GET /healthz` to every upstream container periodically. Containers that fail health checks are excluded from routing even if their agent is still pushing metrics. Catches application deadlocks that don't affect system-level CPU/memory.

### Stale container reaping
If a container hasn't pushed metrics in `2 × lease_ttl_sec`, it's evicted from the pool. No routing to dead backends regardless of etcd key state.

### Worker thread pool
Fixed pool of N workers (auto-detected: 1 per CPU core, max 32). No thread-per-connection — bounded resource usage under any load. Connections dispatched round-robin via mutex+condvar queue.

### Prometheus metrics
Atomic counters across all workers. Exposed at `GET /prometheus` in standard exposition format.

- `alb_requests_total` — total requests
- `alb_requests_by_status{status="2xx|3xx|4xx|5xx"}` — by status class
- `alb_request_duration_seconds` — latency histogram (12 buckets, 1ms → 10s)
- `alb_active_connections` — current client connections (gauge)
- `alb_upstream_connections` — current upstream connections (gauge)
- `alb_retries_total`, `alb_circuit_breaks_total`, `alb_rate_limited_total`
- `alb_bytes_in`, `alb_bytes_out`

### Structured access logs
Every request logged as one-line JSON to stderr: timestamp, client IP, method, path, host, status, bytes sent/received, duration, upstream host:port, retry count, keep-alive flag. Pipe to any log aggregator.

### Web dashboard
Browser-based dashboard at `/ui` on the metrics port. Live-refreshing stats, route table with add/edit/delete, container pool with CPU/memory meters and drain buttons, scale controls, threshold adjustment. Auto-refreshes every 3 seconds.

### Admin REST API
Runtime control without restarts. All endpoints on the metrics port, protected by bearer token auth.

| Method | Path | Description |
|--------|------|-------------|
| `GET` | `/admin/routes` | List all routes |
| `POST` | `/admin/routes` | Add a route |
| `PUT` | `/admin/routes` | Update a route |
| `DELETE` | `/admin/routes` | Remove a route |
| `POST` | `/admin/drain/{id}` | Drain a container |
| `POST` | `/admin/scale/out` | Force scale-out |
| `POST` | `/admin/scale/in` | Force scale-in |
| `PUT` | `/admin/config/threshold` | Update thresholds live |

### Admin authentication
Admin endpoints require a bearer token when `admin.token` is set in config (or `ALB_ADMIN_TOKEN` environment variable). No token configured = auth disabled (development mode). When enabled, all `/admin/*` requests must include `Authorization: Bearer <token>`.

### CLI tool (`albctl`)
Shell-based CLI wrapping the admin API. Ships in the container at `/usr/local/bin/albctl`.

```bash
albctl routes list
albctl routes add --host api.example.com --path / --service api
albctl routes add --path /ws --service websocket --sticky
albctl routes remove --path /old-api
albctl routes update --path /api --service api-v2
albctl pool
albctl health
albctl metrics
albctl drain container-3
albctl scale out
albctl threshold --out 0.80 --in 0.25
```

### Graceful config reload
`SIGHUP` reloads the config file: thresholds updated live, route table atomically swapped under rwlock. No dropped connections. `albctl reload` sends the signal via Docker.

### Cloud adapters
Pluggable `.so` shared libraries. Swap clouds without recompiling the core.

| Plugin | Method |
|--------|--------|
| AWS ECS | CLI subprocess, works with IAM roles |
| Azure Container Instances | OAuth2 → ARM REST API |
| Azure Kubernetes Service | OAuth2 → kubeconfig → K8s API |
| GCP Cloud Run | RS256 JWT → maxInstanceCount PATCH |
| GCP GKE | RS256 JWT → cluster endpoint → K8s API |

### Single-container deployment
Embedded etcd inside the container. Zero external dependencies. One `docker run` command.

```bash
docker run -d -p 8080:8080 -p 9090:9090 vertex
```

Set `EXTERNAL_ETCD=1` to skip embedded etcd and point at your own cluster for HA.

## Build from source

```bash
apt-get install cmake gcc make libcurl4-openssl-dev libssl-dev git
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j$(nproc)
./build/smart-alb-tests   # 27 tests, all passing
```

Produces: `smart-alb` (96 KB), `alb-agent` (22 KB), 5 plugin `.so` files, `smart-alb-tests`.

## Configuration

```jsonc
{
  "listen_port":  8080,
  "metrics_port": 9090,

  "etcd": {
    "endpoints": ["http://localhost:2379"],
    "prefix": "/alb"
  },

  "routing": {
    "cpu_weight":         0.6,
    "mem_weight":         0.4,
    "scale_threshold":    0.75,    // Scale-out at 75%
    "scale_in_threshold": 0.30,    // Scale-in at 30%
    "eval_intervals":     3,       // Sustained intervals before action
    "ramp_duration_sec":  90       // New container ramp-up
  },

  "scaler": {
    "plugin_path": "./libplugin-aws-ecs.so",
    "service_id":  "my-service",
    "scale_out_cooldown_sec": 120,
    "scale_in_cooldown_sec":  120,
    "drain_window_sec":        30,
    "min_containers":           1,
    "plugin_config": { ... }
  },

  "timing": {
    "push_interval_sec":    2,
    "lease_ttl_sec":        6,
    "monitor_interval_sec": 5
  },

  "tls": {
    "enabled":   1,
    "cert_path": "/etc/vertex/cert.pem",
    "key_path":  "/etc/vertex/key.pem"
  },

  "admin": {
    "token": "your-secret-token-here"
  },

  "default_service": "default",
  "routes": [
    { "host": "*", "path_prefix": "/api", "service": "api" },
    { "host": "*", "path_prefix": "/", "service": "frontend" }
  ]
}
```

Admin token can also be set via `ALB_ADMIN_TOKEN` environment variable (takes precedence over config file).

## Agent sidecar

Deploy `alb-agent` alongside your application container. 22 KB binary, no libcurl dependency.

| Env var | Required | Description |
|---------|----------|-------------|
| `ALB_INGESTION_URL` | Yes | `http://vertex:9090/metrics` |
| `CONTAINER_ID` | Yes | Unique container identifier |
| `CONTAINER_HOST` | Yes | IP/hostname reachable by Vertex |
| `CONTAINER_PORT` | No | App listen port (default 8080) |
| `SERVICE_NAME` | No | Service name (default "default") |
| `PUSH_INTERVAL_SEC` | No | Push interval (default 2) |

On `SIGTERM`, the agent sends a final push with `status: draining` and exits. Vertex stops routing new traffic immediately.

## Container lifecycle

```
PENDING  → first metric push    → RAMPING  (10% routing weight)
RAMPING  → ramp_duration_sec    → ACTIVE   (100% routing weight)
ACTIVE   → scale-in / SIGTERM   → DRAINING (excluded from routing)
DRAINING → drain_window_sec     → removed from pool
     ×   → 2× lease_ttl silence → reaped (stale eviction)
     ×   → health check fail    → excluded from routing
```

## API reference

### Proxy port (default 8080)
All HTTP traffic is routed to the least-loaded upstream in the matched service pool.

### Metrics port (default 9090)

| Method | Path | Auth | Description |
|--------|------|------|-------------|
| `POST` | `/metrics` | No | Agent metric push |
| `GET` | `/pool` | No | Container pool state |
| `GET` | `/health` | No | Health check |
| `GET` | `/ready` | No | Alias for `/health` |
| `GET` | `/prometheus` | No | Prometheus metrics |
| `GET` | `/ui` | No | Web dashboard |
| `GET` | `/` | No | Web dashboard |
| `*` | `/admin/*` | **Yes** | Admin API (see above) |

## Comparison

| Feature | Vertex | AWS ALB | HAProxy | Envoy |
|---------|--------|---------|---------|-------|
| Real-time backend CPU/mem | **Yes** | No | No | No |
| Predictive auto-scaling | **Yes** | No | No | No |
| Integrated auto-scaling | **Yes** | Separate | No | No |
| Per-request cloud charges | **None** | Yes | None | None |
| Multi-cloud adapters | **5 clouds** | AWS only | N/A | N/A |
| Binary size | **96 KB** | Managed | 2.8 MB | 60+ MB |
| Web dashboard | **Built-in** | Console | Stats page | Admin UI |
| Circuit breaking | Yes | No | No | Yes |
| Sticky sessions | Yes | Yes | Yes | Yes |
| WebSocket | Yes | Yes | Yes | Yes |
| Prometheus metrics | Yes | CloudWatch | Yes | Yes |
| Admin API | Yes | AWS API | Runtime API | xDS |
| Single-container deploy | **Yes** | No | Yes | Yes |

## Project structure

```
vertex/
├── CMakeLists.txt               ├── Dockerfile
├── Dockerfile.agent             ├── docker-compose.yml
├── entrypoint.sh                ├── LICENSE
├── README.md
├── config/
│   ├── alb.json                 ← Reference config
│   └── alb-standalone.json      ← Single-container config
├── core/
│   ├── include/                 ← 15 headers
│   └── src/                     ← 17 source files
├── plugins/
│   ├── common/                  ← HTTP + K8s helpers
│   ├── aws/ecs.c
│   ├── azure/aci.c, aks.c
│   └── gcp/cloudrun.c, gke.c
├── agent/agent.c                ← 22 KB sidecar
├── cli/albctl                   ← Management CLI
├── ui/
│   ├── dashboard.html           ← Web dashboard
│   └── vertex-logo.png          ← Logo
├── tests/test_main.c            ← 27 unit tests
├── bench/benchmark.sh           ← wrk benchmark
└── demo/                        ← Docker demo apps
```

## License

MIT — see [LICENSE](LICENSE).

---

<p align="center">
  <strong>Vertex</strong> by <a href="https://quadratic-digital.com">Quadratic Digital</a><br>
  <em>Exponential Value. Delivered.</em>
</p>
