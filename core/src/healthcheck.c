/*
 * core/src/healthcheck.c — Active health checks
 *
 * Periodically sends GET /healthz to each upstream container.
 * Sets container.health_ok = 1 on 2xx, 0 otherwise.
 * Runs in a background thread alongside the passive push model.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <pthread.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netdb.h>
#include <fcntl.h>
#include <sys/select.h>

#include "alb.h"
#include "config.h"
#include "state.h"
#include "healthcheck.h"

static pthread_t g_thread;
static volatile int g_running = 1;
static int g_interval_sec = 5;
static const char *g_path = "/healthz";

extern volatile int *alb_running_flag(void);

/* ------------------------------------------------------------------ */
/* Quick HTTP GET with timeout — returns status code or -1             */
/* ------------------------------------------------------------------ */
static int http_get_status(const char *host, int port, const char *path,
                           int timeout_sec)
{
    struct addrinfo hints = {0}, *res;
    hints.ai_family   = AF_INET;
    hints.ai_socktype = SOCK_STREAM;

    char port_str[16];
    snprintf(port_str, sizeof(port_str), "%d", port);

    if (getaddrinfo(host, port_str, &hints, &res) != 0) return -1;

    int fd = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (fd < 0) { freeaddrinfo(res); return -1; }

    /* Non-blocking connect */
    int flags = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, flags | O_NONBLOCK);

    int rc = connect(fd, res->ai_addr, res->ai_addrlen);
    freeaddrinfo(res);

    if (rc < 0 && errno != EINPROGRESS) { close(fd); return -1; }
    if (rc < 0) {
        fd_set wfds;
        FD_ZERO(&wfds);
        FD_SET(fd, &wfds);
        struct timeval tv = { .tv_sec = timeout_sec };
        if (select(fd + 1, NULL, &wfds, NULL, &tv) <= 0) { close(fd); return -1; }
        int err = 0;
        socklen_t elen = sizeof(err);
        getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &elen);
        if (err) { close(fd); return -1; }
    }
    fcntl(fd, F_SETFL, flags);

    /* Send GET request */
    char req[512];
    int rlen = snprintf(req, sizeof(req),
                        "GET %s HTTP/1.0\r\n"
                        "Host: %s:%d\r\n"
                        "Connection: close\r\n"
                        "\r\n",
                        path, host, port);
    if (write(fd, req, (size_t)rlen) < 0) { close(fd); return -1; }

    /* Read status line */
    struct timeval tv = { .tv_sec = timeout_sec };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    char buf[256];
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);

    if (n <= 0) return -1;
    buf[n] = '\0';

    int status = 0;
    if (sscanf(buf, "HTTP/%*d.%*d %d", &status) == 1)
        return status;
    return -1;
}

/* ------------------------------------------------------------------ */
/* Health check thread                                                 */
/* ------------------------------------------------------------------ */
static void *healthcheck_thread(void *arg)
{
    (void)arg;
    while (g_running && *alb_running_flag()) {
        sleep((unsigned)g_interval_sec);
        if (!g_running) break;

        const ContainerPool *pool = state_pool_acquire();
        int count = pool->count;

        /* Copy out host/port/id so we can release the lock before HTTP */
        struct { char host[MAX_HOST_LEN]; int port; char id[MAX_ID_LEN]; } targets[MAX_CONTAINERS];
        for (int i = 0; i < count && i < MAX_CONTAINERS; i++) {
            strncpy(targets[i].host, pool->containers[i].host, MAX_HOST_LEN - 1);
            targets[i].port = pool->containers[i].port;
            strncpy(targets[i].id, pool->containers[i].id, MAX_ID_LEN - 1);
        }
        state_pool_release();

        /* Check each container */
        for (int i = 0; i < count; i++) {
            int status = http_get_status(targets[i].host, targets[i].port,
                                         g_path, 3);
            int ok = (status >= 200 && status < 400) ? 1 : 0;

            /* Update health_ok in pool */
            const ContainerPool *p = state_pool_acquire();
            for (int j = 0; j < p->count; j++) {
                if (strcmp(p->containers[j].id, targets[i].id) == 0) {
                    /* Cast away const — health_ok is updated atomically */
                    ((Container *)&p->containers[j])->health_ok = ok;
                    break;
                }
            }
            state_pool_release();

            if (!ok) {
                LOG_WARN("Health check FAIL: %s (%s:%d) → %d",
                         targets[i].id, targets[i].host, targets[i].port, status);
            }
        }
    }
    return NULL;
}

int healthcheck_init(const AlbConfig *cfg)
{
    g_interval_sec = cfg->timing.monitor_interval_sec;  /* reuse interval */
    g_running = 1;
    if (pthread_create(&g_thread, NULL, healthcheck_thread, NULL) != 0) {
        LOG_ERROR("Failed to start health check thread");
        return -1;
    }
    LOG_INFO("Active health checks started (interval=%ds path=%s)",
             g_interval_sec, g_path);
    return 0;
}

void healthcheck_destroy(void)
{
    g_running = 0;
    pthread_join(g_thread, NULL);
}
