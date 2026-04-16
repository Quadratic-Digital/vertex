/*
 * core/src/router.c — Least-loaded routing with service filter + sticky
 *
 * composite_score(c) = cpu_weight * cpu_pct + mem_weight * mem_pct
 * ramp_factor(c)     = clamp(age_sec / ramp_duration_sec, 0.1, 1.0)
 * effective_score(c) = composite_score(c) / ramp_factor(c)
 *
 * Selects the container with the lowest effective_score from the
 * specified service pool.  If sticky_id is set, prefers that container
 * unless it's unhealthy.
 */

#include <string.h>
#include <math.h>
#include <time.h>
#include <stdatomic.h>

#include "alb.h"
#include "config.h"
#include "router.h"
#include "state.h"

static double g_cpu_weight;
static double g_mem_weight;
static int    g_ramp_sec;

int router_init(const AlbConfig *cfg)
{
    g_cpu_weight = cfg->routing.cpu_weight;
    g_mem_weight = cfg->routing.mem_weight;
    g_ramp_sec   = cfg->routing.ramp_duration_sec;
    LOG_INFO("Router init: cpu_w=%.2f mem_w=%.2f ramp=%ds",
             g_cpu_weight, g_mem_weight, g_ramp_sec);
    return 0;
}

void router_destroy(void) { }

static double clamp(double v, double lo, double hi)
{
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static int is_eligible(const Container *c)
{
    if (c->status != CONTAINER_RAMPING && c->status != CONTAINER_ACTIVE)
        return 0;
    if (!c->health_ok)
        return 0;
    return 1;
}

int router_select(const char *service, const char *sticky_id,
                  char *host, int *port, char *container_id)
{
    const ContainerPool *pool = state_pool_acquire();
    time_t now = time(NULL);

    /* If sticky_id is set, check if that container is still eligible */
    if (sticky_id && sticky_id[0]) {
        for (int i = 0; i < pool->count; i++) {
            const Container *c = &pool->containers[i];
            if (strcmp(c->id, sticky_id) != 0) continue;
            if (!is_eligible(c)) break;  /* stale sticky — fall through */
            if (service && service[0] && strcmp(c->service, service) != 0) break;

            strncpy(host, c->host, MAX_HOST_LEN - 1);
            host[MAX_HOST_LEN - 1] = '\0';
            *port = c->port;
            if (container_id) {
                strncpy(container_id, c->id, MAX_ID_LEN - 1);
                container_id[MAX_ID_LEN - 1] = '\0';
            }
            state_pool_release();
            return 0;
        }
    }

    /* Least-loaded selection within service */
    int    best_idx   = -1;
    double best_score = 1e18;

    for (int i = 0; i < pool->count; i++) {
        const Container *c = &pool->containers[i];

        if (!is_eligible(c)) continue;

        /* Service filter: NULL or empty means "any" */
        if (service && service[0] && strcmp(c->service, service) != 0)
            continue;

        double composite = g_cpu_weight * c->cpu_pct + g_mem_weight * c->mem_pct;
        double age = difftime(now, c->registered_at);
        double ramp = clamp(age / (double)g_ramp_sec, 0.1, 1.0);
        double effective = composite / ramp;

        if (effective < best_score) {
            best_score = effective;
            best_idx   = i;
        }
    }

    if (best_idx >= 0) {
        const Container *c = &pool->containers[best_idx];
        strncpy(host, c->host, MAX_HOST_LEN - 1);
        host[MAX_HOST_LEN - 1] = '\0';
        *port = c->port;
        if (container_id) {
            strncpy(container_id, c->id, MAX_ID_LEN - 1);
            container_id[MAX_ID_LEN - 1] = '\0';
        }
    }

    state_pool_release();
    return (best_idx >= 0) ? 0 : -1;
}

void router_inc_inflight(const char *host, int port)
{
    const ContainerPool *pool = state_pool_acquire();
    for (int i = 0; i < pool->count; i++) {
        if (pool->containers[i].port == port &&
            strcmp(pool->containers[i].host, host) == 0) {
            __atomic_fetch_add((int *)&pool->containers[i].inflight, 1,
                               __ATOMIC_RELAXED);
            break;
        }
    }
    state_pool_release();
}

void router_dec_inflight(const char *host, int port)
{
    const ContainerPool *pool = state_pool_acquire();
    for (int i = 0; i < pool->count; i++) {
        if (pool->containers[i].port == port &&
            strcmp(pool->containers[i].host, host) == 0) {
            __atomic_fetch_sub((int *)&pool->containers[i].inflight, 1,
                               __ATOMIC_RELAXED);
            break;
        }
    }
    state_pool_release();
}
