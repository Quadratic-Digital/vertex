/*
 * core/src/worker.c — HTTP proxy worker thread pool
 *
 * Fixed pool of N worker threads. Each handles one connection at a time
 * using synchronous I/O with timeouts. Connections are distributed to
 * workers via a shared queue.
 *
 * Per-request flow:
 *   1. Read + parse HTTP request from client
 *   2. Rate-limit check
 *   3. Select upstream (router), check circuit breaker
 *   4. Forward request (with X-Forwarded-For injection)
 *   5. Read + forward response
 *   6. Retry on 502/503/504 (up to retry_count times)
 *   7. Record metrics + access log
 *   8. Pool upstream connection if keep-alive
 *   9. Loop for next request if client keep-alive
 */

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <time.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <netdb.h>
#include <openssl/ssl.h>

#include "alb.h"
#include "config.h"
#include "worker.h"
#include "router.h"
#include "prom.h"
#include "access_log.h"
#include "rate_limit.h"
#include "route_table.h"

/* ------------------------------------------------------------------ */
/* Global subsystems (initialised elsewhere, used by workers)          */
/* ------------------------------------------------------------------ */
extern RateLimiter g_rate_limiter;

/* ------------------------------------------------------------------ */
/* Timeouts via setsockopt                                             */
/* ------------------------------------------------------------------ */
static void set_timeout(int fd, int sec)
{
    struct timeval tv = { .tv_sec = sec, .tv_usec = 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
}

/* ------------------------------------------------------------------ */
/* Read/write helpers (handle SSL transparently)                       */
/* ------------------------------------------------------------------ */
static ssize_t client_read(ProxyConn *c, char *buf, size_t len)
{
    if (c->client_ssl)
        return SSL_read(c->client_ssl, buf, (int)len);
    return read(c->client_fd, buf, len);
}

static ssize_t client_write(ProxyConn *c, const char *buf, size_t len)
{
    if (c->client_ssl)
        return SSL_write(c->client_ssl, buf, (int)len);
    return write(c->client_fd, buf, len);
}

static ssize_t client_write_all(ProxyConn *c, const char *buf, size_t len)
{
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = client_write(c, buf + sent, len - sent);
        if (n <= 0) return -1;
        sent += (size_t)n;
    }
    return (ssize_t)sent;
}

static ssize_t fd_write_all(int fd, const char *buf, size_t len)
{
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = write(fd, buf + sent, len - sent);
        if (n <= 0) return -1;
        sent += (size_t)n;
    }
    return (ssize_t)sent;
}

/* ------------------------------------------------------------------ */
/* Connect to upstream (with timeout)                                  */
/* ------------------------------------------------------------------ */
static int connect_upstream(const char *host, int port, int timeout_sec)
{
    struct addrinfo hints = {0}, *res;
    hints.ai_family   = AF_INET;
    hints.ai_socktype = SOCK_STREAM;

    char port_str[16];
    snprintf(port_str, sizeof(port_str), "%d", port);

    if (getaddrinfo(host, port_str, &hints, &res) != 0) return -1;

    int fd = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (fd < 0) { freeaddrinfo(res); return -1; }

    /* Non-blocking connect with timeout */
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
        rc = select(fd + 1, NULL, &wfds, NULL, &tv);
        if (rc <= 0) { close(fd); return -1; }

        int err = 0;
        socklen_t elen = sizeof(err);
        getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &elen);
        if (err) { close(fd); return -1; }
    }

    fcntl(fd, F_SETFL, flags);  /* restore blocking */

    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    return fd;
}

/* ------------------------------------------------------------------ */
/* Send an HTTP error to the client and close                          */
/* ------------------------------------------------------------------ */
static void send_error(ProxyConn *c, int status, const char *reason)
{
    char buf[512], body[128];
    snprintf(body, sizeof(body), "{\"error\":\"%d %s\"}", status, reason);
    int n = http_build_error(status, reason, body, buf, sizeof(buf));
    if (n > 0) client_write_all(c, buf, (size_t)n);
}

/* ------------------------------------------------------------------ */
/* Get current time in microseconds                                    */
/* ------------------------------------------------------------------ */
static long now_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000000L + ts.tv_nsec / 1000;
}

/* ------------------------------------------------------------------ */
/* Forward body bytes (Content-Length or chunked or until close)        */
/* ------------------------------------------------------------------ */
static int forward_body(int src_fd, ProxyConn *c, int to_client,
                        size_t content_length, int chunked,
                        size_t *bytes_transferred)
{
    char buf[PROXY_BUF_SIZE];
    size_t total = 0;

    if (content_length != (size_t)-1 && !chunked) {
        /* Fixed-length body */
        while (total < content_length) {
            size_t want = content_length - total;
            if (want > sizeof(buf)) want = sizeof(buf);

            ssize_t n;
            if (to_client)
                n = read(src_fd, buf, want);
            else
                n = client_read(c, buf, want);
            if (n <= 0) break;

            ssize_t w;
            if (to_client)
                w = client_write_all(c, buf, (size_t)n);
            else
                w = fd_write_all(src_fd, buf, (size_t)n);
            if (w < 0) return -1;

            total += (size_t)n;
        }
    } else if (chunked) {
        /* Chunked transfer — forward raw until 0\r\n\r\n */
        for (;;) {
            ssize_t n;
            if (to_client)
                n = read(src_fd, buf, sizeof(buf));
            else
                n = client_read(c, buf, sizeof(buf));
            if (n <= 0) break;

            ssize_t w;
            if (to_client)
                w = client_write_all(c, buf, (size_t)n);
            else
                w = fd_write_all(src_fd, buf, (size_t)n);
            if (w < 0) return -1;

            total += (size_t)n;

            /* Check for final chunk marker */
            if (n >= 5 && memmem(buf + n - 7, 7, "0\r\n\r\n", 5))
                break;
        }
    }
    /* If neither content_length nor chunked, no body to forward */

    *bytes_transferred = total;
    return 0;
}

/* ------------------------------------------------------------------ */
/* WebSocket bidirectional splice                                      */
/* ------------------------------------------------------------------ */
static void websocket_splice(ProxyConn *c)
{
    /* After upgrade, just forward raw bytes in both directions */
    char buf[PROXY_BUF_SIZE];
    int client_fd = c->client_fd;
    int upstream_fd = c->upstream_fd;

    fd_set rfds;
    int maxfd = (client_fd > upstream_fd ? client_fd : upstream_fd) + 1;

    for (;;) {
        FD_ZERO(&rfds);
        FD_SET(client_fd, &rfds);
        FD_SET(upstream_fd, &rfds);
        struct timeval tv = { .tv_sec = 300 };

        int rc = select(maxfd, &rfds, NULL, NULL, &tv);
        if (rc <= 0) break;

        if (FD_ISSET(client_fd, &rfds)) {
            ssize_t n = (c->client_ssl)
                ? SSL_read(c->client_ssl, buf, sizeof(buf))
                : read(client_fd, buf, sizeof(buf));
            if (n <= 0) break;
            if (fd_write_all(upstream_fd, buf, (size_t)n) < 0) break;
        }
        if (FD_ISSET(upstream_fd, &rfds)) {
            ssize_t n = read(upstream_fd, buf, sizeof(buf));
            if (n <= 0) break;
            if (client_write_all(c, buf, (size_t)n) < 0) break;
        }
    }
}

/* ------------------------------------------------------------------ */
/* Extract cookie value from Cookie header                             */
/* ------------------------------------------------------------------ */
static const char *extract_cookie(const HttpRequest *req,
                                  const char *cookie_name,
                                  char *out, size_t out_cap)
{
    const char *cookies = http_header_get(req->headers, req->header_count, "Cookie");
    if (!cookies) return NULL;

    size_t nlen = strlen(cookie_name);
    const char *p = cookies;
    while ((p = strstr(p, cookie_name)) != NULL) {
        /* Check it's at start or preceded by "; " */
        if (p != cookies && *(p - 1) != ' ' && *(p - 2) != ';') { p++; continue; }
        if (p[nlen] != '=') { p++; continue; }
        p += nlen + 1;
        size_t i = 0;
        while (*p && *p != ';' && *p != ' ' && i < out_cap - 1)
            out[i++] = *p++;
        out[i] = '\0';
        return out;
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Handle a single HTTP request/response cycle                         */
/*   Returns: 1 = keep connection alive, 0 = close                    */
/* ------------------------------------------------------------------ */
static int handle_request(Worker *w, ProxyConn *c, const AlbConfig *cfg,
                          CbRegistry *circuit)
{
    long req_start = now_us();
    int final_status = 0;
    size_t bytes_in = 0, bytes_out = 0;

    /* ── Read client request headers ─────────────────────────── */
    c->req_len = 0;
    for (;;) {
        if (c->req_len >= PROXY_BUF_SIZE - 1) {
            send_error(c, 431, "Request Header Fields Too Large");
            return 0;
        }
        ssize_t n = client_read(c, c->req_buf + c->req_len,
                                PROXY_BUF_SIZE - 1 - c->req_len);
        if (n <= 0) return 0;
        c->req_len += (size_t)n;
        c->req_buf[c->req_len] = '\0';

        HttpParseResult pr = http_parse_request(c->req_buf, c->req_len,
                                                &c->request);
        if (pr == HTTP_PARSE_OK) break;
        if (pr == HTTP_PARSE_ERROR) {
            send_error(c, 400, "Bad Request");
            return 0;
        }
    }

    bytes_in = c->req_len;

    /* ── Rate limit ──────────────────────────────────────────── */
    if (!rl_allow(&g_rate_limiter, c->client_ip)) {
        send_error(c, 429, "Too Many Requests");
        prom_record_rate_limit(&g_metrics);
        prom_record_request(&g_metrics, 429, now_us() - req_start);
        return 0;
    }

    /* ── Route table lookup ──────────────────────────────────── */
    const char *host_hdr = http_header_get(c->request.headers,
                                           c->request.header_count, "Host");
    const char *service = g_route_table.default_service;
    int sticky = 0;
    char sticky_cookie_name[64] = {0};
    int sticky_ttl = 3600;

    const Route *route = rt_match(&g_route_table,
                                  host_hdr ? host_hdr : "*",
                                  c->request.path);
    if (route) {
        service = route->service;
        sticky = route->sticky;
        strncpy(sticky_cookie_name, route->sticky_cookie,
                sizeof(sticky_cookie_name) - 1);
        sticky_ttl = route->sticky_ttl_sec;
        rt_release(&g_route_table);
    } else if (g_route_table.count > 0) {
        rt_release(&g_route_table);
    }

    /* ── Sticky session — extract cookie ─────────────────────── */
    char sticky_id[MAX_ID_LEN] = {0};
    if (sticky && sticky_cookie_name[0]) {
        extract_cookie(&c->request, sticky_cookie_name,
                       sticky_id, sizeof(sticky_id));
    }

    /* ── Detect WebSocket upgrade ────────────────────────────── */
    const char *upgrade_hdr = http_header_get(c->request.headers,
                                              c->request.header_count, "Upgrade");
    int is_websocket = (upgrade_hdr && strcasecmp(upgrade_hdr, "websocket") == 0);

    /* ── Build forwarded request ─────────────────────────────── */
    int fwd_n = http_build_forwarded_request(&c->request, c->client_ip,
                                             c->fwd_buf, sizeof(c->fwd_buf));
    if (fwd_n < 0) {
        send_error(c, 502, "Bad Gateway");
        return 0;
    }
    c->fwd_len = (size_t)fwd_n;

    /* Calculate request body size (bytes after headers in req_buf) */
    size_t body_in_buf = c->req_len - c->request.header_bytes;

    /* ── Retry loop ──────────────────────────────────────────── */
    int max_retries = is_websocket ? 0 : 2;
    int retries = 0;
    int success = 0;
    char selected_container_id[MAX_ID_LEN] = {0};

    for (int attempt = 0; attempt <= max_retries; attempt++) {
        if (attempt > 0) {
            prom_record_retry(&g_metrics);
            retries++;
        }

        /* Select upstream */
        if (router_select(service,
                          (attempt == 0) ? sticky_id : NULL,
                          c->upstream_host, &c->upstream_port,
                          selected_container_id) != 0) {
            send_error(c, 503, "Service Unavailable");
            final_status = 503;
            goto done;
        }

        /* Build container ID for circuit breaker lookup */
        snprintf(c->upstream_id, MAX_ID_LEN, "%s:%d",
                 c->upstream_host, c->upstream_port);

        /* Circuit breaker check */
        CircuitBreaker *cb = cb_get(circuit, c->upstream_id);
        if (cb && !cb_allow(cb, &circuit->cfg)) {
            prom_record_circuit_break(&g_metrics);
            continue;  /* try another upstream */
        }

        /* Get pooled connection or connect new */
        c->upstream_fd = conn_pool_get(&w->upstream_pool,
                                       c->upstream_host, c->upstream_port);
        if (c->upstream_fd < 0) {
            c->upstream_fd = connect_upstream(c->upstream_host,
                                             c->upstream_port, 5);
            if (c->upstream_fd >= 0)
                prom_upstream_open(&g_metrics);
        }
        if (c->upstream_fd < 0) {
            if (cb) cb_record_failure(cb, &circuit->cfg);
            continue;  /* retry with different upstream */
        }

        set_timeout(c->upstream_fd, 30);

        /* ── Send request to upstream ────────────────────────── */
        if (fd_write_all(c->upstream_fd, c->fwd_buf, c->fwd_len) < 0) {
            close(c->upstream_fd);
            prom_upstream_close(&g_metrics);
            if (cb) cb_record_failure(cb, &circuit->cfg);
            continue;
        }

        /* Forward request body if present */
        if (body_in_buf > 0)
            fd_write_all(c->upstream_fd,
                         c->req_buf + c->request.header_bytes, body_in_buf);

        /* Forward remaining body from client */
        if (c->request.content_length != (size_t)-1 || c->request.chunked) {
            size_t already = body_in_buf;
            size_t need = c->request.content_length;
            if (need != (size_t)-1 && already < need) {
                size_t dummy;
                forward_body(c->upstream_fd, c, 0, need - already, 0, &dummy);
                bytes_in += dummy;
            } else if (c->request.chunked) {
                size_t dummy;
                forward_body(c->upstream_fd, c, 0, (size_t)-1, 1, &dummy);
                bytes_in += dummy;
            }
        }

        /* ── Read response headers ───────────────────────────── */
        c->resp_len = 0;
        c->resp_headers_done = 0;
        for (;;) {
            if (c->resp_len >= PROXY_BUF_SIZE - 1) break;
            ssize_t n = read(c->upstream_fd,
                             c->resp_buf + c->resp_len,
                             PROXY_BUF_SIZE - 1 - c->resp_len);
            if (n <= 0) break;
            c->resp_len += (size_t)n;
            c->resp_buf[c->resp_len] = '\0';

            HttpParseResult pr = http_parse_response(c->resp_buf, c->resp_len,
                                                     &c->response);
            if (pr == HTTP_PARSE_OK) { c->resp_headers_done = 1; break; }
            if (pr == HTTP_PARSE_ERROR) break;
        }

        if (!c->resp_headers_done) {
            close(c->upstream_fd);
            prom_upstream_close(&g_metrics);
            if (cb) cb_record_failure(cb, &circuit->cfg);
            continue;  /* retry */
        }

        final_status = c->response.status_code;

        /* Retry on 502/503/504 */
        if ((final_status == 502 || final_status == 503 || final_status == 504)
            && attempt < max_retries) {
            close(c->upstream_fd);
            prom_upstream_close(&g_metrics);
            if (cb) cb_record_failure(cb, &circuit->cfg);
            continue;
        }

        /* ── Success path — record + forward response ────────── */
        if (cb) cb_record_success(cb, &circuit->cfg);

        /* Inject sticky session cookie if needed */
        if (sticky && sticky_cookie_name[0] && selected_container_id[0] &&
            strcmp(sticky_id, selected_container_id) != 0) {
            /* Insert Set-Cookie header before end of headers in resp_buf */
            char cookie_hdr[256];
            int clen = snprintf(cookie_hdr, sizeof(cookie_hdr),
                                "Set-Cookie: %s=%s; Path=/; Max-Age=%d; HttpOnly\r\n",
                                sticky_cookie_name, selected_container_id,
                                sticky_ttl);
            /* Find the \r\n\r\n in response and inject before it */
            char *hdr_end_p = strstr(c->resp_buf, "\r\n\r\n");
            if (hdr_end_p && c->resp_len + (size_t)clen < PROXY_BUF_SIZE) {
                size_t offset = (size_t)(hdr_end_p - c->resp_buf);
                memmove(hdr_end_p + clen, hdr_end_p, c->resp_len - offset);
                memcpy(hdr_end_p, cookie_hdr, (size_t)clen);
                c->resp_len += (size_t)clen;
                c->response.header_bytes += (size_t)clen;
            }
        }

        /* Forward response headers to client */
        if (client_write_all(c, c->resp_buf, c->resp_len) < 0) {
            close(c->upstream_fd);
            prom_upstream_close(&g_metrics);
            final_status = 0;
            goto done;
        }
        bytes_out += c->resp_len;

        /* ── WebSocket upgrade: switch to raw bidirectional splice ── */
        if (is_websocket && c->response.status_code == 101) {
            final_status = 101;
            websocket_splice(c);
            /* After splice completes, close everything */
            close(c->upstream_fd);
            prom_upstream_close(&g_metrics);
            c->upstream_fd = -1;
            success = 1;
            break;
        }

        /* Forward response body */
        size_t body_already = c->resp_len - c->response.header_bytes;
        size_t body_remaining = 0;

        if (c->response.content_length != (size_t)-1) {
            if (c->response.content_length > body_already)
                body_remaining = c->response.content_length - body_already;
        }

        if (body_remaining > 0 || c->response.chunked) {
            size_t fwd = 0;
            forward_body(c->upstream_fd, c, 1,
                         body_remaining, c->response.chunked, &fwd);
            bytes_out += fwd;
        }

        /* Return upstream connection to pool if keep-alive */
        if (c->response.keep_alive) {
            if (conn_pool_put(&w->upstream_pool, c->upstream_fd,
                              c->upstream_host, c->upstream_port) != 0) {
                close(c->upstream_fd);
                prom_upstream_close(&g_metrics);
            }
        } else {
            close(c->upstream_fd);
            prom_upstream_close(&g_metrics);
        }
        c->upstream_fd = -1;
        success = 1;
        break;
    }

    if (!success && final_status == 0) {
        send_error(c, 503, "Service Unavailable");
        final_status = 503;
    }

done:
    /* ── Metrics + access log ────────────────────────────────── */
    {
        long duration = now_us() - req_start;
        prom_record_request(&g_metrics, final_status, duration);
        prom_record_bytes(&g_metrics, (long)bytes_in, (long)bytes_out);

        AccessLogEntry entry = {
            .client_ip     = c->client_ip,
            .method        = c->request.method,
            .path          = c->request.path,
            .host          = host_hdr ? host_hdr : "-",
            .status        = final_status,
            .bytes_sent    = bytes_out,
            .bytes_received = bytes_in,
            .duration_us   = duration,
            .upstream_host = c->upstream_host,
            .upstream_port = c->upstream_port,
            .retries       = retries,
            .keep_alive    = c->request.keep_alive,
        };
        access_log_write(&entry);
    }

    return (success && c->request.keep_alive) ? 1 : 0;
}

/* ------------------------------------------------------------------ */
/* Worker thread main function                                         */
/* ------------------------------------------------------------------ */
static void *worker_thread(void *arg)
{
    Worker *w = arg;
    WorkerPool *wp = w->pool;
    const AlbConfig *cfg = wp->cfg;
    CbRegistry *circuit = &wp->circuit;

    conn_pool_init(&w->upstream_pool, 32, 60);

    while (w->running) {
        int client_fd = -1;
        SSL *client_ssl = NULL;
        char client_ip[48] = {0};

        /* Wait for a connection from the dispatch queue */
        pthread_mutex_lock(&w->pending_lock);
        while (w->pending_count == 0 && w->running) {
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_sec += 5;
            pthread_cond_timedwait(&w->pending_cond, &w->pending_lock, &ts);
        }
        if (!w->running) {
            pthread_mutex_unlock(&w->pending_lock);
            break;
        }
        if (w->pending_count > 0) {
            w->pending_count--;
            client_fd  = w->pending_fds[w->pending_count];
            client_ssl = w->pending_ssl[w->pending_count];
            strncpy(client_ip, w->pending_ips[w->pending_count], 47);
        }
        pthread_mutex_unlock(&w->pending_lock);

        if (client_fd < 0) {
            conn_pool_reap(&w->upstream_pool);
            continue;
        }

        /* Handle connection */
        prom_conn_open(&g_metrics);
        set_timeout(client_fd, 30);

        int one = 1;
        setsockopt(client_fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

        ProxyConn conn = {0};
        conn.client_fd  = client_fd;
        conn.client_ssl = client_ssl;
        conn.upstream_fd = -1;
        strncpy(conn.client_ip, client_ip, sizeof(conn.client_ip) - 1);

        /* Keep-alive loop: handle multiple requests on same connection */
        while (w->running) {
            int keep = handle_request(w, &conn, cfg, circuit);
            if (!keep) break;
        }

        /* Cleanup */
        if (conn.client_ssl) { SSL_shutdown(conn.client_ssl); SSL_free(conn.client_ssl); }
        close(client_fd);
        if (conn.upstream_fd >= 0) {
            close(conn.upstream_fd);
            prom_upstream_close(&g_metrics);
        }
        prom_conn_close(&g_metrics);

        /* Periodically reap idle upstream connections */
        conn_pool_reap(&w->upstream_pool);
    }

    conn_pool_destroy(&w->upstream_pool);
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Worker pool management                                              */
/* ------------------------------------------------------------------ */
int worker_pool_init(WorkerPool *wp, const AlbConfig *cfg)
{
    int n = 4;  /* default worker count */
#ifdef _SC_NPROCESSORS_ONLN
    int cpus = (int)sysconf(_SC_NPROCESSORS_ONLN);
    if (cpus > 0) n = cpus;
#endif
    if (n > 32) n = 32;

    wp->cfg = cfg;
    wp->worker_count = n;
    wp->workers = calloc((size_t)n, sizeof(Worker));
    if (!wp->workers) return -1;

    /* Circuit breaker */
    CbConfig cb_cfg = { .failure_threshold = 5, .recovery_timeout_sec = 30,
                        .half_open_requests = 3 };
    cb_registry_init(&wp->circuit, &cb_cfg);

    /* TLS */
    if (cfg->tls.enabled) {
        if (tls_ctx_init(&wp->tls, cfg->tls.cert_path,
                         cfg->tls.key_path, cfg->tls.ca_path) != 0)
            LOG_WARN("TLS init failed — running without TLS");
    }

    /* Start workers */
    for (int i = 0; i < n; i++) {
        Worker *w = &wp->workers[i];
        w->id = i;
        w->running = 1;
        w->pending_count = 0;
        w->pool = wp;
        pthread_mutex_init(&w->pending_lock, NULL);
        pthread_cond_init(&w->pending_cond, NULL);

        pthread_create(&w->thread, NULL, worker_thread, w);
    }

    LOG_INFO("Worker pool: %d threads started", n);
    return 0;
}

static int g_dispatch_rr = 0;

void worker_pool_dispatch(WorkerPool *wp, int client_fd,
                          SSL *client_ssl, const char *client_ip)
{
    int idx = __atomic_fetch_add(&g_dispatch_rr, 1, __ATOMIC_RELAXED)
              % wp->worker_count;
    Worker *w = &wp->workers[idx];

    pthread_mutex_lock(&w->pending_lock);
    if (w->pending_count < 256) {
        int i = w->pending_count++;
        w->pending_fds[i] = client_fd;
        w->pending_ssl[i] = client_ssl;
        strncpy(w->pending_ips[i], client_ip ? client_ip : "0.0.0.0", 47);
        pthread_cond_signal(&w->pending_cond);
    } else {
        /* Queue full — reject */
        close(client_fd);
        if (client_ssl) SSL_free(client_ssl);
    }
    pthread_mutex_unlock(&w->pending_lock);
}

void worker_pool_destroy(WorkerPool *wp)
{
    for (int i = 0; i < wp->worker_count; i++) {
        wp->workers[i].running = 0;
        pthread_cond_signal(&wp->workers[i].pending_cond);
    }
    for (int i = 0; i < wp->worker_count; i++) {
        pthread_join(wp->workers[i].thread, NULL);
        pthread_mutex_destroy(&wp->workers[i].pending_lock);
        pthread_cond_destroy(&wp->workers[i].pending_cond);
    }
    free(wp->workers);
    tls_ctx_destroy(&wp->tls);
    LOG_INFO("Worker pool destroyed");
}
