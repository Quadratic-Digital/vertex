#pragma once

#include <time.h>
#include "alb.h"

#define CPOOL_MAX_PER_HOST  64
#define CPOOL_MAX_TOTAL    1024

typedef struct {
    int     fd;
    char    host[MAX_HOST_LEN];
    int     port;
    time_t  last_used;
} PooledConn;

typedef struct {
    PooledConn conns[CPOOL_MAX_TOTAL];
    int        count;
    int        max_per_host;
    int        idle_timeout_sec;
} ConnPool;

void conn_pool_init(ConnPool *cp, int max_per_host, int idle_timeout_sec);

/* Get a pooled connection to host:port, or -1 if none available. */
int  conn_pool_get(ConnPool *cp, const char *host, int port);

/* Return a connection to the pool. Returns 0 on success, -1 if pool full
 * (caller should close the fd in that case). */
int  conn_pool_put(ConnPool *cp, int fd, const char *host, int port);

/* Evict idle connections older than idle_timeout_sec. */
void conn_pool_reap(ConnPool *cp);

/* Close all pooled connections. */
void conn_pool_destroy(ConnPool *cp);
