/*
 * core/src/conn_pool.c — Per-worker upstream connection pool
 *
 * Each worker has its own pool — no cross-thread locking needed.
 * Connections are matched on host+port and returned LIFO (most
 * recently used first, since those are most likely still alive).
 */

#include <string.h>
#include <unistd.h>
#include <time.h>

#include "alb.h"
#include "conn_pool.h"

void conn_pool_init(ConnPool *cp, int max_per_host, int idle_timeout_sec)
{
    memset(cp, 0, sizeof(*cp));
    cp->max_per_host    = max_per_host > 0 ? max_per_host : CPOOL_MAX_PER_HOST;
    cp->idle_timeout_sec = idle_timeout_sec > 0 ? idle_timeout_sec : 60;
}

int conn_pool_get(ConnPool *cp, const char *host, int port)
{
    /* Search from end (LIFO — most recent is most likely alive) */
    for (int i = cp->count - 1; i >= 0; i--) {
        if (cp->conns[i].port == port &&
            strcmp(cp->conns[i].host, host) == 0) {
            int fd = cp->conns[i].fd;
            /* Remove by swapping with last */
            cp->conns[i] = cp->conns[cp->count - 1];
            cp->count--;
            return fd;
        }
    }
    return -1;
}

int conn_pool_put(ConnPool *cp, int fd, const char *host, int port)
{
    if (cp->count >= CPOOL_MAX_TOTAL)
        return -1;

    /* Check per-host limit */
    int host_count = 0;
    for (int i = 0; i < cp->count; i++) {
        if (cp->conns[i].port == port &&
            strcmp(cp->conns[i].host, host) == 0)
            host_count++;
    }
    if (host_count >= cp->max_per_host)
        return -1;

    PooledConn *pc = &cp->conns[cp->count++];
    pc->fd = fd;
    strncpy(pc->host, host, MAX_HOST_LEN - 1);
    pc->host[MAX_HOST_LEN - 1] = '\0';
    pc->port = port;
    pc->last_used = time(NULL);
    return 0;
}

void conn_pool_reap(ConnPool *cp)
{
    time_t now = time(NULL);
    for (int i = 0; i < cp->count; ) {
        if (difftime(now, cp->conns[i].last_used) > cp->idle_timeout_sec) {
            close(cp->conns[i].fd);
            cp->conns[i] = cp->conns[cp->count - 1];
            cp->count--;
        } else {
            i++;
        }
    }
}

void conn_pool_destroy(ConnPool *cp)
{
    for (int i = 0; i < cp->count; i++)
        close(cp->conns[i].fd);
    cp->count = 0;
}
