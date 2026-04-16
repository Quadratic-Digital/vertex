/*
 * core/src/monitor.c — Scale-trigger monitor (reactive + predictive)
 *
 * Polls pool_avg_composite() every monitor_interval_sec.
 *
 * Reactive:
 *   Scale-out: fires when avg composite >= scale_threshold for N intervals.
 *   Scale-in:  fires when avg composite <= scale_in_threshold for N intervals
 *              AND pool has more than min_containers active containers.
 *
 * Predictive:
 *   Maintains a sliding window of composite scores.  Fits a linear
 *   regression (OLS) over the window and extrapolates.  If the
 *   predicted value 60s ahead exceeds scale_threshold, fires a
 *   pre-emptive scale-out even before the reactive threshold trips.
 *
 * Both require: state_is_leader() AND cooldown elapsed.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <time.h>
#include <math.h>

#include "alb.h"
#include "config.h"
#include "state.h"
#include "plugin.h"
#include "services.h"

static const AlbConfig *g_cfg;
static volatile int g_running = 1;

extern volatile int *alb_running_flag(void);
extern ScalerPlugin *alb_active_plugin(void);

/* ------------------------------------------------------------------ */
/* Predictive scaling — sliding window + linear regression             */
/* ------------------------------------------------------------------ */
#define PREDICT_WINDOW 30   /* number of samples to keep */
#define PREDICT_HORIZON_SEC 60  /* how far ahead to predict */

static double g_window[PREDICT_WINDOW];
static int    g_window_count = 0;
static int    g_window_pos   = 0;     /* ring buffer write position */

static void window_push(double val)
{
    g_window[g_window_pos] = val;
    g_window_pos = (g_window_pos + 1) % PREDICT_WINDOW;
    if (g_window_count < PREDICT_WINDOW) g_window_count++;
}

/*
 * Simple OLS linear regression: y = a + b*x
 * x = sample index (0, 1, 2, ..., n-1)
 * Returns predicted value at x = n + steps_ahead
 */
static double predict_linear(int steps_ahead)
{
    if (g_window_count < 5) return -1.0;  /* not enough data */

    int n = g_window_count;
    double sx = 0, sy = 0, sxx = 0, sxy = 0;

    /* Read ring buffer in chronological order */
    for (int i = 0; i < n; i++) {
        int idx = (g_window_pos - n + i + PREDICT_WINDOW) % PREDICT_WINDOW;
        double x = (double)i;
        double y = g_window[idx];
        sx  += x;
        sy  += y;
        sxx += x * x;
        sxy += x * y;
    }

    double denom = n * sxx - sx * sx;
    if (fabs(denom) < 1e-9) return -1.0;

    double b = (n * sxy - sx * sy) / denom;
    double a = (sy - b * sx) / n;

    return a + b * (n - 1 + steps_ahead);
}

/* ------------------------------------------------------------------ */
/* Pool stats (acquired under read lock)                               */
/* ------------------------------------------------------------------ */
static double pool_avg_composite(int *active_count)
{
    const ContainerPool *pool = state_pool_acquire();

    double sum = 0.0;
    int    n   = 0;

    for (int i = 0; i < pool->count; i++) {
        const Container *c = &pool->containers[i];
        if (c->status != CONTAINER_ACTIVE && c->status != CONTAINER_RAMPING)
            continue;
        double composite = g_cfg->routing.cpu_weight * c->cpu_pct
                         + g_cfg->routing.mem_weight * c->mem_pct;
        sum += composite;
        n++;
    }

    state_pool_release();
    if (active_count) *active_count = n;
    return (n > 0) ? sum / n : 0.0;
}

/* ------------------------------------------------------------------ */
/* Public API                                                          */
/* ------------------------------------------------------------------ */
int monitor_init(const AlbConfig *cfg)
{
    g_cfg = cfg;
    LOG_INFO("Monitor init: out_threshold=%.2f in_threshold=%.2f intervals=%d "
             "out_cooldown=%ds in_cooldown=%ds min_containers=%d",
             cfg->routing.scale_threshold,
             cfg->routing.scale_in_threshold,
             cfg->routing.eval_intervals,
             cfg->scaler.scale_out_cooldown_sec,
             cfg->scaler.scale_in_cooldown_sec,
             cfg->scaler.min_containers);
    return 0;
}

void monitor_destroy(void)
{
    g_running = 0;
}

int monitor_run(void)
{
    int    above_count = 0;
    int    below_count = 0;
    time_t last_scale_out = 0;
    time_t last_scale_in  = 0;

    double hi_threshold = g_cfg->routing.scale_threshold    * 100.0;
    double lo_threshold = g_cfg->routing.scale_in_threshold * 100.0;
    int    eval_n       = g_cfg->routing.eval_intervals;

    while (g_running && *alb_running_flag()) {
        sleep((unsigned)g_cfg->timing.monitor_interval_sec);
        if (!g_running || !*alb_running_flag()) break;

        int active_n = 0;
        double avg = pool_avg_composite(&active_n);

        /* Push to prediction window */
        window_push(avg);

        /* ── Predictive scaling ───────────────────────────────── */
        int predict_triggered = 0;
        if (g_window_count >= 5 && active_n > 0) {
            int steps = PREDICT_HORIZON_SEC / g_cfg->timing.monitor_interval_sec;
            double predicted = predict_linear(steps);
            if (predicted >= 0 && predicted >= hi_threshold && avg < hi_threshold) {
                /* Trend predicts we'll cross the threshold soon */
                predict_triggered = 1;
                LOG_INFO("Monitor: PREDICTIVE — current=%.1f, predicted=%.1f "
                         "in %ds (threshold=%.1f)",
                         avg, predicted, PREDICT_HORIZON_SEC, hi_threshold);
            }
        }

        /* ── Scale-out tracking ───────────────────────────────── */
        if (avg >= hi_threshold) {
            above_count++;
            below_count = 0;
        }
        /* ── Scale-in tracking ────────────────────────────────── */
        else if (avg <= lo_threshold && active_n > g_cfg->scaler.min_containers) {
            below_count++;
            above_count = 0;
        }
        /* ── In the middle — reset both ───────────────────────── */
        else {
            above_count = 0;
            below_count = 0;
        }

        /* Nothing sustained yet (and no prediction trigger) */
        if (above_count < eval_n && below_count < eval_n && !predict_triggered)
            continue;

        /* Only the leader fires scale events */
        if (!state_is_leader())
            continue;

        ScalerPlugin *plugin = alb_active_plugin();
        if (!plugin) {
            LOG_WARN("Monitor: no scaler plugin loaded");
            above_count = below_count = 0;
            continue;
        }

        time_t now = time(NULL);

        /* ── Fire scale-out (reactive OR predictive) ──────────────── */
        if (above_count >= eval_n || predict_triggered) {
            if (difftime(now, last_scale_out) < g_cfg->scaler.scale_out_cooldown_sec) {
                LOG_INFO("Monitor: scale-out cooldown (%lds remaining)",
                         (long)(g_cfg->scaler.scale_out_cooldown_sec -
                                difftime(now, last_scale_out)));
            } else {
                const char *mode = predict_triggered ? "PREDICTIVE" : "REACTIVE";
                LOG_INFO("Monitor: %s scale_out — avg=%.1f threshold=%.1f (+1)",
                         mode, avg, hi_threshold);

                if (plugin->scale_out(g_cfg->scaler.service_id, 1) == 0) {
                    last_scale_out = now;
                    state_log_scale_event("out", g_cfg->scaler.service_id, 1);
                    LOG_INFO("Monitor: scale_out succeeded");
                } else {
                    LOG_ERROR("Monitor: scale_out failed");
                }
            }
            above_count = 0;
        }

        /* ── Fire scale-in ────────────────────────────────────── */
        if (below_count >= eval_n) {
            if (active_n <= g_cfg->scaler.min_containers) {
                LOG_INFO("Monitor: at min_containers (%d) — skip scale-in", active_n);
            } else if (difftime(now, last_scale_in) < g_cfg->scaler.scale_in_cooldown_sec) {
                LOG_INFO("Monitor: scale-in cooldown (%lds remaining)",
                         (long)(g_cfg->scaler.scale_in_cooldown_sec -
                                difftime(now, last_scale_in)));
            } else {
                LOG_INFO("Monitor: avg=%.1f <= %.1f for %d intervals — scaling in "
                         "(pool=%d, min=%d)",
                         avg, lo_threshold, eval_n,
                         active_n, g_cfg->scaler.min_containers);

                if (plugin->scale_in(g_cfg->scaler.service_id) == 0) {
                    last_scale_in = now;
                    state_log_scale_event("in", g_cfg->scaler.service_id, -1);
                    LOG_INFO("Monitor: scale_in succeeded");
                } else {
                    LOG_ERROR("Monitor: scale_in failed");
                }
            }
            below_count = 0;
        }
    }
    return 0;
}
