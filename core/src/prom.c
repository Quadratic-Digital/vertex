/*
 * core/src/prom.c — Prometheus exposition format metrics
 *
 * All counters use atomics — safe for concurrent workers.
 */

#include <stdio.h>
#include <string.h>
#include <stdatomic.h>

#include "prom.h"

PromMetrics g_metrics;

void prom_init(PromMetrics *m)
{
    memset(m, 0, sizeof(*m));
}

static int status_bucket(int code)
{
    if (code >= 200 && code < 300) return 0;
    if (code >= 300 && code < 400) return 1;
    if (code >= 400 && code < 500) return 2;
    if (code >= 500 && code < 600) return 3;
    return 4;
}

void prom_record_request(PromMetrics *m, int status_code, long duration_us)
{
    atomic_fetch_add(&m->requests_total, 1);
    atomic_fetch_add(&m->requests_by_status[status_bucket(status_code)], 1);

    /* Histogram: increment all buckets where duration <= bucket boundary */
    double duration_sec = duration_us / 1e6;
    for (int i = 0; i < PROM_HIST_BUCKETS; i++) {
        if (duration_sec <= prom_buckets[i])
            atomic_fetch_add(&m->latency_bucket[i], 1);
    }
    atomic_fetch_add(&m->latency_count, 1);
    atomic_fetch_add(&m->latency_sum_us, duration_us);
}

void prom_conn_open(PromMetrics *m)     { atomic_fetch_add(&m->active_connections, 1); }
void prom_conn_close(PromMetrics *m)    { atomic_fetch_sub(&m->active_connections, 1); }
void prom_upstream_open(PromMetrics *m)  { atomic_fetch_add(&m->upstream_connections, 1); }
void prom_upstream_close(PromMetrics *m) { atomic_fetch_sub(&m->upstream_connections, 1); }

void prom_record_retry(PromMetrics *m)        { atomic_fetch_add(&m->retries_total, 1); }
void prom_record_circuit_break(PromMetrics *m) { atomic_fetch_add(&m->circuit_breaks_total, 1); }
void prom_record_rate_limit(PromMetrics *m)    { atomic_fetch_add(&m->rate_limited_total, 1); }

void prom_record_bytes(PromMetrics *m, long in, long out)
{
    atomic_fetch_add(&m->bytes_in, in);
    atomic_fetch_add(&m->bytes_out, out);
}

int prom_render(const PromMetrics *m, char *buf, size_t cap)
{
    int n = 0;

#define W(fmt, ...) do { \
    int r = snprintf(buf + n, cap - n, fmt, ##__VA_ARGS__); \
    if (r > 0) n += r; \
} while(0)

    /* Counters */
    W("# HELP alb_requests_total Total requests handled.\n");
    W("# TYPE alb_requests_total counter\n");
    W("alb_requests_total %ld\n", atomic_load(&m->requests_total));

    W("# TYPE alb_requests_by_status counter\n");
    W("alb_requests_by_status{status=\"2xx\"} %ld\n", atomic_load(&m->requests_by_status[0]));
    W("alb_requests_by_status{status=\"3xx\"} %ld\n", atomic_load(&m->requests_by_status[1]));
    W("alb_requests_by_status{status=\"4xx\"} %ld\n", atomic_load(&m->requests_by_status[2]));
    W("alb_requests_by_status{status=\"5xx\"} %ld\n", atomic_load(&m->requests_by_status[3]));

    W("# TYPE alb_retries_total counter\n");
    W("alb_retries_total %ld\n", atomic_load(&m->retries_total));

    W("# TYPE alb_circuit_breaks_total counter\n");
    W("alb_circuit_breaks_total %ld\n", atomic_load(&m->circuit_breaks_total));

    W("# TYPE alb_rate_limited_total counter\n");
    W("alb_rate_limited_total %ld\n", atomic_load(&m->rate_limited_total));

    W("# TYPE alb_bytes_in counter\n");
    W("alb_bytes_in %ld\n", atomic_load(&m->bytes_in));
    W("# TYPE alb_bytes_out counter\n");
    W("alb_bytes_out %ld\n", atomic_load(&m->bytes_out));

    /* Gauges */
    W("# TYPE alb_active_connections gauge\n");
    W("alb_active_connections %d\n", atomic_load(&m->active_connections));
    W("# TYPE alb_upstream_connections gauge\n");
    W("alb_upstream_connections %d\n", atomic_load(&m->upstream_connections));

    /* Histogram */
    W("# HELP alb_request_duration_seconds Request latency histogram.\n");
    W("# TYPE alb_request_duration_seconds histogram\n");
    for (int i = 0; i < PROM_HIST_BUCKETS; i++) {
        W("alb_request_duration_seconds_bucket{le=\"%.3f\"} %ld\n",
          prom_buckets[i], atomic_load(&m->latency_bucket[i]));
    }
    W("alb_request_duration_seconds_bucket{le=\"+Inf\"} %ld\n",
      atomic_load(&m->latency_count));
    W("alb_request_duration_seconds_count %ld\n",
      atomic_load(&m->latency_count));
    W("alb_request_duration_seconds_sum %.6f\n",
      atomic_load(&m->latency_sum_us) / 1e6);

#undef W

    return n;
}
