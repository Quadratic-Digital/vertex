/*
 * core/src/rate_limit.c — Token bucket rate limiter per client IP
 */

#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "rate_limit.h"

static unsigned int rl_hash(const char *ip)
{
    unsigned int h = 5381;
    while (*ip) h = ((h << 5) + h) + (unsigned char)*ip++;
    return h % RL_HASH_SIZE;
}

static double timespec_diff(struct timespec *a, struct timespec *b)
{
    return (a->tv_sec - b->tv_sec) + (a->tv_nsec - b->tv_nsec) / 1e9;
}

void rl_init(RateLimiter *rl, int enabled, double rate, double burst)
{
    memset(rl, 0, sizeof(*rl));
    rl->enabled = enabled;
    rl->rate    = rate  > 0 ? rate  : 1000.0;
    rl->burst   = burst > 0 ? burst : 200.0;
    pthread_mutex_init(&rl->lock, NULL);
}

int rl_allow(RateLimiter *rl, const char *client_ip)
{
    if (!rl->enabled) return 1;

    unsigned int idx = rl_hash(client_ip);

    pthread_mutex_lock(&rl->lock);

    /* Find or create bucket */
    RlBucket *b = rl->table[idx];
    while (b) {
        if (strcmp(b->ip, client_ip) == 0) break;
        b = b->next;
    }

    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);

    if (!b) {
        b = calloc(1, sizeof(RlBucket));
        if (!b) { pthread_mutex_unlock(&rl->lock); return 1; }
        strncpy(b->ip, client_ip, RL_MAX_IP_LEN - 1);
        b->tokens = rl->burst;
        b->last_refill = now;
        b->next = rl->table[idx];
        rl->table[idx] = b;
    }

    /* Refill tokens based on elapsed time */
    double elapsed = timespec_diff(&now, &b->last_refill);
    if (elapsed > 0) {
        b->tokens += elapsed * rl->rate;
        if (b->tokens > rl->burst) b->tokens = rl->burst;
        b->last_refill = now;
    }

    /* Try to consume one token */
    int allowed;
    if (b->tokens >= 1.0) {
        b->tokens -= 1.0;
        allowed = 1;
    } else {
        allowed = 0;
    }

    pthread_mutex_unlock(&rl->lock);
    return allowed;
}

void rl_cleanup(RateLimiter *rl, int max_age_sec)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);

    pthread_mutex_lock(&rl->lock);
    for (int i = 0; i < RL_HASH_SIZE; i++) {
        RlBucket **pp = &rl->table[i];
        while (*pp) {
            if (timespec_diff(&now, &(*pp)->last_refill) > max_age_sec) {
                RlBucket *old = *pp;
                *pp = old->next;
                free(old);
            } else {
                pp = &(*pp)->next;
            }
        }
    }
    pthread_mutex_unlock(&rl->lock);
}

void rl_destroy(RateLimiter *rl)
{
    for (int i = 0; i < RL_HASH_SIZE; i++) {
        RlBucket *b = rl->table[i];
        while (b) {
            RlBucket *next = b->next;
            free(b);
            b = next;
        }
        rl->table[i] = NULL;
    }
    pthread_mutex_destroy(&rl->lock);
}
