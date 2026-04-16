#pragma once

#include <stdatomic.h>

/* Histogram buckets (seconds) */
#define PROM_HIST_BUCKETS 12
static const double prom_buckets[PROM_HIST_BUCKETS] = {
    0.001, 0.005, 0.01, 0.025, 0.05, 0.1, 0.25, 0.5, 1.0, 2.5, 5.0, 10.0
};

/* Status code buckets: 2xx, 3xx, 4xx, 5xx, other */
#define PROM_STATUS_BUCKETS 5

typedef struct {
    /* Counters */
    atomic_long requests_total;
    atomic_long requests_by_status[PROM_STATUS_BUCKETS]; /* 2xx,3xx,4xx,5xx,other */
    atomic_long retries_total;
    atomic_long circuit_breaks_total;
    atomic_long rate_limited_total;
    atomic_long bytes_in;
    atomic_long bytes_out;

    /* Gauges */
    atomic_int  active_connections;
    atomic_int  upstream_connections;

    /* Latency histogram (request duration in seconds) */
    atomic_long latency_bucket[PROM_HIST_BUCKETS];
    atomic_long latency_count;
    atomic_long latency_sum_us;     /* microseconds to avoid float atomics */
} PromMetrics;

void prom_init(PromMetrics *m);

/* Record a completed request. duration_us in microseconds. */
void prom_record_request(PromMetrics *m, int status_code, long duration_us);

/* Increment/decrement gauges */
void prom_conn_open(PromMetrics *m);
void prom_conn_close(PromMetrics *m);
void prom_upstream_open(PromMetrics *m);
void prom_upstream_close(PromMetrics *m);

/* Increment event counters */
void prom_record_retry(PromMetrics *m);
void prom_record_circuit_break(PromMetrics *m);
void prom_record_rate_limit(PromMetrics *m);
void prom_record_bytes(PromMetrics *m, long in, long out);

/* Render Prometheus exposition format into buf. Returns bytes written. */
int  prom_render(const PromMetrics *m, char *buf, size_t cap);

/* Global metrics instance (shared across workers via atomics) */
extern PromMetrics g_metrics;
