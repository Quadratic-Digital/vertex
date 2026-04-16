#pragma once

#include <time.h>
#include <stdatomic.h>
#include "alb.h"

typedef enum {
    CB_CLOSED    = 0,   /* Normal — requests flow through */
    CB_OPEN      = 1,   /* Tripped — all requests fast-fail */
    CB_HALF_OPEN = 2,   /* Testing — limited requests allowed */
} CbState;

typedef struct {
    char          id[MAX_ID_LEN];
    atomic_int    state;
    atomic_int    failure_count;
    atomic_int    success_count;     /* in half-open state */
    time_t        opened_at;         /* when breaker tripped */
} CircuitBreaker;

typedef struct {
    int failure_threshold;       /* consecutive failures to trip */
    int recovery_timeout_sec;    /* seconds in OPEN before HALF_OPEN */
    int half_open_requests;      /* successes needed to close */
} CbConfig;

typedef struct {
    CircuitBreaker breakers[MAX_CONTAINERS];
    int            count;
    CbConfig       cfg;
} CbRegistry;

void cb_registry_init(CbRegistry *reg, const CbConfig *cfg);

/* Get or create a breaker for the given container id. */
CircuitBreaker *cb_get(CbRegistry *reg, const char *id);

/* Returns 1 if the request should be allowed through, 0 if blocked. */
int  cb_allow(CircuitBreaker *cb, const CbConfig *cfg);

/* Record success — decrements failure count / closes half-open breaker. */
void cb_record_success(CircuitBreaker *cb, const CbConfig *cfg);

/* Record failure — may trip the breaker to OPEN. */
void cb_record_failure(CircuitBreaker *cb, const CbConfig *cfg);
