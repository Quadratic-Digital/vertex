#!/usr/bin/env bash
#
# bench/benchmark.sh — smart-alb performance benchmark
#
# Prerequisites:
#   - smart-alb running (docker compose up --build)
#   - wrk installed (apt install wrk / brew install wrk)
#
# Usage:
#   ./bench/benchmark.sh [host] [port]
#
# Runs a series of benchmarks and prints results in a comparison-friendly
# format. Captures req/s, latency percentiles, and error counts.
#
set -euo pipefail

HOST="${1:-localhost}"
PORT="${2:-8080}"
BASE="http://${HOST}:${PORT}"
METRICS="http://${HOST}:9090"
DURATION=30
THREADS=4
CONNECTIONS=100

# Colors
G='\033[0;32m'; Y='\033[1;33m'; C='\033[0;36m'; R='\033[0m'

check_deps() {
    if ! command -v wrk &>/dev/null; then
        echo "ERROR: wrk not found. Install with: apt install wrk"
        exit 1
    fi
    if ! curl -sf "${METRICS}/health" &>/dev/null; then
        echo "ERROR: smart-alb not reachable at ${METRICS}/health"
        echo "Start it with: docker compose up --build"
        exit 1
    fi
}

header() {
    echo ""
    echo -e "${C}━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━${R}"
    echo -e "${Y}  $1${R}"
    echo -e "${C}━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━${R}"
    echo ""
}

run_bench() {
    local label="$1"
    local url="$2"
    local extra="${3:-}"

    echo -e "${G}► ${label}${R}"
    echo "  URL:         ${url}"
    echo "  Threads:     ${THREADS}"
    echo "  Connections: ${CONNECTIONS}"
    echo "  Duration:    ${DURATION}s"
    echo ""

    wrk -t${THREADS} -c${CONNECTIONS} -d${DURATION}s \
        --latency ${extra} "${url}" 2>&1 | sed 's/^/  /'

    echo ""

    # Grab prometheus metrics snapshot
    echo "  Prometheus snapshot:"
    curl -sf "${METRICS}/prometheus" 2>/dev/null | grep -E "^alb_" | sed 's/^/    /'
    echo ""
}

# ── Main ──────────────────────────────────────────────────────────

check_deps

header "smart-alb v$(curl -sf ${METRICS}/health | python3 -c 'import sys,json; print(json.load(sys.stdin).get("version","?"))' 2>/dev/null || echo '?') benchmark"

echo "Target:      ${BASE}"
echo "Metrics:     ${METRICS}"
echo ""

# Show pool state
echo "Container pool:"
curl -sf "${METRICS}/pool" | python3 -m json.tool 2>/dev/null | sed 's/^/  /' || echo "  (unavailable)"
echo ""

# ── Benchmark 1: Simple GET throughput ────────────────────────────
run_bench "GET / — raw throughput" "${BASE}/"

# ── Benchmark 2: Keep-alive connections ───────────────────────────
run_bench "GET / — keep-alive (high concurrency)" "${BASE}/" \
    "-H 'Connection: keep-alive'"

# ── Benchmark 3: Higher connection count ──────────────────────────
CONNECTIONS=500
run_bench "GET / — 500 connections" "${BASE}/"
CONNECTIONS=100

# ── Benchmark 4: POST with body ──────────────────────────────────

# Create a wrk script for POST
cat > /tmp/wrk_post.lua <<'EOF'
wrk.method = "POST"
wrk.headers["Content-Type"] = "application/json"
wrk.body = '{"key":"value","data":"benchmark test payload with some content"}'
EOF

run_bench "POST /api — with JSON body" "${BASE}/api" \
    "-s /tmp/wrk_post.lua"

# ── Summary ───────────────────────────────────────────────────────
header "Final metrics"
curl -sf "${METRICS}/prometheus" 2>/dev/null | grep -E "^alb_" | sed 's/^/  /'

header "Health"
curl -sf "${METRICS}/health" | python3 -m json.tool 2>/dev/null | sed 's/^/  /' || echo "  (unavailable)"

echo ""
echo -e "${G}Benchmark complete.${R}"
echo ""
echo "To compare with nginx/HAProxy, run the same wrk commands against"
echo "them with identical upstream containers and connection counts."
echo ""
