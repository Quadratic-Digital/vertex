#!/bin/sh
set -e

# ── smart-alb single-container entrypoint ────────────────────────────
#
# Starts an embedded etcd instance, waits for it to be healthy,
# then launches smart-alb in the foreground.
#
# Environment overrides:
#   ALB_CONFIG       — path to config file (default: /opt/smart-alb/config/alb.json)
#   ETCD_DATA_DIR    — etcd data directory (default: /var/lib/etcd)
#   EXTERNAL_ETCD    — set to "1" to skip embedded etcd (use external cluster)
#

ALB_CONFIG="${ALB_CONFIG:-/opt/smart-alb/config/alb.json}"
ETCD_DATA_DIR="${ETCD_DATA_DIR:-/var/lib/etcd}"
EXTERNAL_ETCD="${EXTERNAL_ETCD:-0}"

ETCD_PID=""

cleanup() {
    echo "[entrypoint] Shutting down..."
    if [ -n "$ALB_PID" ]; then
        kill "$ALB_PID" 2>/dev/null || true
        wait "$ALB_PID" 2>/dev/null || true
    fi
    if [ -n "$ETCD_PID" ]; then
        kill "$ETCD_PID" 2>/dev/null || true
        wait "$ETCD_PID" 2>/dev/null || true
    fi
    echo "[entrypoint] Clean shutdown complete."
}

trap cleanup TERM INT

# ── Start embedded etcd (unless external) ────────────────────────────
if [ "$EXTERNAL_ETCD" != "1" ]; then
    echo "[entrypoint] Starting embedded etcd..."
    mkdir -p "$ETCD_DATA_DIR"

    etcd \
        --name smart-alb-etcd \
        --data-dir "$ETCD_DATA_DIR" \
        --listen-client-urls http://127.0.0.1:2379 \
        --advertise-client-urls http://127.0.0.1:2379 \
        --listen-peer-urls http://127.0.0.1:2380 \
        --initial-cluster-state new \
        --initial-cluster-token smart-alb-embedded \
        --log-level warn \
        &
    ETCD_PID=$!

    # Wait for etcd to be ready (up to 15 seconds)
    echo "[entrypoint] Waiting for etcd..."
    TRIES=0
    while [ $TRIES -lt 30 ]; do
        if etcdctl --endpoints=http://127.0.0.1:2379 endpoint health >/dev/null 2>&1; then
            echo "[entrypoint] etcd ready."
            break
        fi
        TRIES=$((TRIES + 1))
        sleep 0.5
    done

    if [ $TRIES -ge 30 ]; then
        echo "[entrypoint] ERROR: etcd failed to start within 15 seconds."
        exit 1
    fi
fi

# ── Start smart-alb ──────────────────────────────────────────────────
echo "[entrypoint] Starting smart-alb..."
./smart-alb "$ALB_CONFIG" &
ALB_PID=$!

# ── Wait for either process to exit ──────────────────────────────────
wait -n $ALB_PID $ETCD_PID 2>/dev/null || true
EXIT_CODE=$?

echo "[entrypoint] Process exited (code=$EXIT_CODE), initiating shutdown..."
cleanup
exit $EXIT_CODE
