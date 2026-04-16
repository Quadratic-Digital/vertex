/*
 * core/src/circuit.c — Per-container circuit breaker
 *
 * States: CLOSED (normal) → OPEN (tripped) → HALF_OPEN (testing) → CLOSED
 *
 * - CLOSED: requests flow. Consecutive failures increment failure_count.
 *   When failure_count >= threshold → trip to OPEN.
 * - OPEN: all requests fast-fail. After recovery_timeout_sec → HALF_OPEN.
 * - HALF_OPEN: limited requests allowed. If they succeed → CLOSED.
 *   If they fail → back to OPEN.
 */

#include <string.h>
#include <time.h>

#include "alb.h"
#include "circuit.h"

void cb_registry_init(CbRegistry *reg, const CbConfig *cfg)
{
    memset(reg, 0, sizeof(*reg));
    reg->cfg = *cfg;
    if (reg->cfg.failure_threshold <= 0)  reg->cfg.failure_threshold = 5;
    if (reg->cfg.recovery_timeout_sec <= 0) reg->cfg.recovery_timeout_sec = 30;
    if (reg->cfg.half_open_requests <= 0) reg->cfg.half_open_requests = 3;
}

CircuitBreaker *cb_get(CbRegistry *reg, const char *id)
{
    /* Find existing */
    for (int i = 0; i < reg->count; i++) {
        if (strcmp(reg->breakers[i].id, id) == 0)
            return &reg->breakers[i];
    }
    /* Create new */
    if (reg->count >= MAX_CONTAINERS) return NULL;
    CircuitBreaker *cb = &reg->breakers[reg->count++];
    memset(cb, 0, sizeof(*cb));
    strncpy(cb->id, id, MAX_ID_LEN - 1);
    atomic_store(&cb->state, CB_CLOSED);
    return cb;
}

int cb_allow(CircuitBreaker *cb, const CbConfig *cfg)
{
    int state = atomic_load(&cb->state);

    if (state == CB_CLOSED)
        return 1;

    if (state == CB_OPEN) {
        /* Check if recovery timeout has elapsed */
        time_t now = time(NULL);
        if (difftime(now, cb->opened_at) >= cfg->recovery_timeout_sec) {
            atomic_store(&cb->state, CB_HALF_OPEN);
            atomic_store(&cb->success_count, 0);
            return 1;  /* allow first half-open probe */
        }
        return 0;  /* still open */
    }

    /* HALF_OPEN: allow limited requests */
    return 1;
}

void cb_record_success(CircuitBreaker *cb, const CbConfig *cfg)
{
    int state = atomic_load(&cb->state);

    if (state == CB_CLOSED) {
        atomic_store(&cb->failure_count, 0);
        return;
    }

    if (state == CB_HALF_OPEN) {
        int succ = atomic_fetch_add(&cb->success_count, 1) + 1;
        if (succ >= cfg->half_open_requests) {
            atomic_store(&cb->state, CB_CLOSED);
            atomic_store(&cb->failure_count, 0);
            atomic_store(&cb->success_count, 0);
        }
    }
}

void cb_record_failure(CircuitBreaker *cb, const CbConfig *cfg)
{
    int state = atomic_load(&cb->state);

    if (state == CB_HALF_OPEN) {
        /* Any failure in half-open → back to open */
        cb->opened_at = time(NULL);
        atomic_store(&cb->state, CB_OPEN);
        return;
    }

    if (state == CB_CLOSED) {
        int fails = atomic_fetch_add(&cb->failure_count, 1) + 1;
        if (fails >= cfg->failure_threshold) {
            cb->opened_at = time(NULL);
            atomic_store(&cb->state, CB_OPEN);
        }
    }
}
