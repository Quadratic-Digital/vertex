/*
 * core/src/proxy.c — Connection acceptor
 *
 * Accepts TCP connections on the proxy port, optionally performs a TLS
 * handshake, extracts the client IP, and dispatches the connection to
 * the worker thread pool for HTTP-aware proxying.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <openssl/ssl.h>

#include "alb.h"
#include "config.h"
#include "services.h"
#include "worker.h"
#include "prom.h"
#include "rate_limit.h"

static int         g_listen_fd = -1;
static volatile int g_running = 1;
static WorkerPool  g_worker_pool;

extern volatile int *alb_running_flag(void);

/* Globals initialised by main, used by workers */
RateLimiter g_rate_limiter;

int proxy_init(const AlbConfig *cfg)
{
    /* Rate limiter */
    rl_init(&g_rate_limiter, 0, 1000.0, 200.0);  /* disabled by default */

    /* Prometheus metrics */
    prom_init(&g_metrics);

    /* Listen socket */
    g_listen_fd = socket(AF_INET6, SOCK_STREAM, 0);
    if (g_listen_fd < 0) {
        /* Fallback to IPv4 */
        g_listen_fd = socket(AF_INET, SOCK_STREAM, 0);
        if (g_listen_fd < 0) {
            LOG_ERROR("proxy socket: %s", strerror(errno));
            return -1;
        }
        int opt = 1;
        setsockopt(g_listen_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
        setsockopt(g_listen_fd, SOL_SOCKET, SO_REUSEPORT, &opt, sizeof(opt));

        struct sockaddr_in addr = {0};
        addr.sin_family      = AF_INET;
        addr.sin_addr.s_addr = INADDR_ANY;
        addr.sin_port        = htons((uint16_t)cfg->listen_port);

        if (bind(g_listen_fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
            LOG_ERROR("proxy bind(%d): %s", cfg->listen_port, strerror(errno));
            close(g_listen_fd);
            return -1;
        }
    } else {
        int opt = 1;
        setsockopt(g_listen_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
        setsockopt(g_listen_fd, SOL_SOCKET, SO_REUSEPORT, &opt, sizeof(opt));

        int off = 0;
        setsockopt(g_listen_fd, IPPROTO_IPV6, IPV6_V6ONLY, &off, sizeof(off));

        struct sockaddr_in6 addr6 = {0};
        addr6.sin6_family = AF_INET6;
        addr6.sin6_addr   = in6addr_any;
        addr6.sin6_port   = htons((uint16_t)cfg->listen_port);

        if (bind(g_listen_fd, (struct sockaddr *)&addr6, sizeof(addr6)) != 0) {
            LOG_ERROR("proxy bind(%d): %s", cfg->listen_port, strerror(errno));
            close(g_listen_fd);
            return -1;
        }
    }

    if (listen(g_listen_fd, 4096) != 0) {
        LOG_ERROR("proxy listen: %s", strerror(errno));
        close(g_listen_fd);
        return -1;
    }

    /* Worker pool */
    if (worker_pool_init(&g_worker_pool, cfg) != 0) {
        LOG_ERROR("worker pool init failed");
        close(g_listen_fd);
        return -1;
    }

    LOG_INFO("Proxy ready on :%d (%s)", cfg->listen_port,
             g_worker_pool.tls.enabled ? "TLS" : "plaintext");
    return 0;
}

void proxy_destroy(void)
{
    g_running = 0;
    if (g_listen_fd >= 0) { shutdown(g_listen_fd, SHUT_RDWR); close(g_listen_fd); }
    worker_pool_destroy(&g_worker_pool);
    rl_destroy(&g_rate_limiter);
}

int proxy_run(void)
{
    while (g_running && *alb_running_flag()) {
        struct sockaddr_storage client_addr;
        socklen_t clen = sizeof(client_addr);

        int cfd = accept(g_listen_fd, (struct sockaddr *)&client_addr, &clen);
        if (cfd < 0) {
            if (g_running && *alb_running_flag() && errno != EINVAL)
                LOG_WARN("proxy accept: %s", strerror(errno));
            continue;
        }

        /* Extract client IP */
        char client_ip[48] = {0};
        if (client_addr.ss_family == AF_INET) {
            struct sockaddr_in *a4 = (struct sockaddr_in *)&client_addr;
            inet_ntop(AF_INET, &a4->sin_addr, client_ip, sizeof(client_ip));
        } else if (client_addr.ss_family == AF_INET6) {
            struct sockaddr_in6 *a6 = (struct sockaddr_in6 *)&client_addr;
            inet_ntop(AF_INET6, &a6->sin6_addr, client_ip, sizeof(client_ip));
        }

        /* TLS handshake (if enabled) */
        SSL *ssl = NULL;
        if (g_worker_pool.tls.enabled) {
            ssl = tls_accept(&g_worker_pool.tls, cfd);
            if (!ssl) {
                close(cfd);
                continue;
            }
        }

        /* Dispatch to a worker thread */
        worker_pool_dispatch(&g_worker_pool, cfd, ssl, client_ip);
    }
    return 0;
}
