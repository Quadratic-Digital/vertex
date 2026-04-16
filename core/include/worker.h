#pragma once

#include <pthread.h>
#include <openssl/ssl.h>
#include "alb.h"
#include "config.h"
#include "http_parse.h"
#include "conn_pool.h"
#include "circuit.h"
#include "tls_ctx.h"

#define WORKER_MAX_EVENTS     256
#define PROXY_BUF_SIZE      65536

typedef enum {
    CS_READING_REQUEST,
    CS_CONNECTING_UPSTREAM,
    CS_SENDING_REQUEST,
    CS_READING_RESPONSE,
    CS_SENDING_RESPONSE,
    CS_DONE,
} ConnState;

typedef struct ProxyConn {
    int              client_fd;
    int              upstream_fd;
    SSL             *client_ssl;
    ConnState        state;

    /* Client address */
    char             client_ip[48];

    /* Parsed request */
    HttpRequest      request;

    /* Request buffer (client → upstream) */
    char             req_buf[PROXY_BUF_SIZE];
    size_t           req_len;         /* total bytes in req_buf */
    size_t           req_sent;        /* bytes forwarded to upstream */

    /* Response buffer (upstream → client) */
    char             resp_buf[PROXY_BUF_SIZE];
    size_t           resp_len;
    size_t           resp_sent;

    /* Forwarded request (rebuilt with X-Forwarded-For etc.) */
    char             fwd_buf[PROXY_BUF_SIZE];
    size_t           fwd_len;
    size_t           fwd_sent;

    /* Response parsing */
    HttpResponse     response;
    int              resp_headers_done;
    size_t           resp_body_received;

    /* Upstream target */
    char             upstream_host[MAX_HOST_LEN];
    int              upstream_port;
    char             upstream_id[MAX_ID_LEN];

    /* Timing */
    struct timespec  start_time;

    /* Retries */
    int              retry_count;

    /* Keep-alive state */
    int              reused;           /* 1 if this is a keep-alive continuation */

    /* Linked list for free pool */
    struct ProxyConn *next_free;
} ProxyConn;

#define WORKER_MAX_CONNS 2048

typedef struct {
    int              id;
    pthread_t        thread;
    volatile int     running;

    /* Parent pool reference */
    struct WorkerPool_s *pool;

    /* Per-worker upstream connection pool */
    ConnPool         upstream_pool;

    /* New connections queue (fed by acceptor, consumed by worker) */
    int              pending_fds[256];
    SSL             *pending_ssl[256];
    char             pending_ips[256][48];
    volatile int     pending_count;
    pthread_mutex_t  pending_lock;
    pthread_cond_t   pending_cond;
} Worker;

typedef struct WorkerPool_s {
    Worker          *workers;
    int              worker_count;
    TlsContext       tls;
    CbRegistry       circuit;
    const AlbConfig *cfg;
} WorkerPool;

/* Initialise the worker pool. Returns 0 on success. */
int  worker_pool_init(WorkerPool *wp, const AlbConfig *cfg);

/* Hand a new accepted connection to a worker (round-robin). */
void worker_pool_dispatch(WorkerPool *wp, int client_fd,
                          SSL *client_ssl, const char *client_ip);

/* Shut down all workers and clean up. */
void worker_pool_destroy(WorkerPool *wp);
