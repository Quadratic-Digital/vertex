#pragma once

#include <time.h>
#include <pthread.h>

#define RL_HASH_SIZE  4096
#define RL_MAX_IP_LEN 46       /* IPv6 max */

typedef struct RlBucket {
    char              ip[RL_MAX_IP_LEN];
    double            tokens;
    struct timespec   last_refill;
    struct RlBucket  *next;
} RlBucket;

typedef struct {
    int            enabled;
    double         rate;           /* tokens per second */
    double         burst;          /* max tokens */
    RlBucket      *table[RL_HASH_SIZE];
    pthread_mutex_t lock;
} RateLimiter;

void rl_init(RateLimiter *rl, int enabled, double rate, double burst);

/* Returns 1 if the request is allowed, 0 if rate-limited. */
int  rl_allow(RateLimiter *rl, const char *client_ip);

/* Evict stale entries (call periodically). */
void rl_cleanup(RateLimiter *rl, int max_age_sec);

void rl_destroy(RateLimiter *rl);
