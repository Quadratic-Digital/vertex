/*
 * core/src/ingestion.c — Minimal HTTP/1.x server for metric pushes
 *
 * Listens on cfg->metrics_port.
 * Endpoints:
 *   POST /metrics  →  parse JSON, call state_upsert(), return {"ok":true}
 *   GET  /pool     →  return full pool JSON (debug)
 *
 * One detached thread per connection (short-lived metric pushes only).
 */

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <pthread.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>

#include "alb.h"
#include "config.h"
#include "state.h"
#include "services.h"
#include "prom.h"
#include "admin.h"
#include "cJSON.h"

static int g_listen_fd = -1;
static volatile int g_running = 1;

/* Extern from main.c */
extern volatile int *alb_running_flag(void);

/* ------------------------------------------------------------------ */
/* Tiny HTTP helpers                                                   */
/* ------------------------------------------------------------------ */
static int read_request(int fd, char *buf, size_t bufsz)
{
    /* Read headers first */
    size_t total = 0;
    char *header_end = NULL;

    while (total < bufsz - 1) {
        ssize_t n = read(fd, buf + total, bufsz - 1 - total);
        if (n <= 0) break;
        total += (size_t)n;
        buf[total] = '\0';
        header_end = strstr(buf, "\r\n\r\n");
        if (header_end) break;
    }

    if (!header_end) return (int)total;

    /* Check for Content-Length and read body */
    const char *cl = strcasestr(buf, "Content-Length:");
    if (cl) {
        int content_len = atoi(cl + 15);
        size_t header_sz = (size_t)(header_end - buf) + 4;
        size_t body_have = total - header_sz;
        while ((int)body_have < content_len && total < bufsz - 1) {
            ssize_t n = read(fd, buf + total, bufsz - 1 - total);
            if (n <= 0) break;
            total += (size_t)n;
            body_have += (size_t)n;
        }
        buf[total] = '\0';
    }
    return (int)total;
}

static void send_response(int fd, int status, const char *status_text,
                           const char *body)
{
    char header[256];
    int body_len = body ? (int)strlen(body) : 0;
    int hlen = snprintf(header, sizeof(header),
                        "HTTP/1.0 %d %s\r\n"
                        "Content-Type: application/json\r\n"
                        "Content-Length: %d\r\n"
                        "Connection: close\r\n"
                        "\r\n",
                        status, status_text, body_len);
    write(fd, header, (size_t)hlen);
    if (body && body_len > 0)
        write(fd, body, (size_t)body_len);
}

/* ------------------------------------------------------------------ */
/* Parse container status string                                       */
/* ------------------------------------------------------------------ */
static ContainerStatus parse_status(const char *s)
{
    if (!s) return CONTAINER_ACTIVE;
    if (strcmp(s, "pending")  == 0) return CONTAINER_PENDING;
    if (strcmp(s, "ramping")  == 0) return CONTAINER_RAMPING;
    if (strcmp(s, "draining") == 0) return CONTAINER_DRAINING;
    return CONTAINER_ACTIVE;
}

/* ------------------------------------------------------------------ */
/* Handle POST /metrics                                                */
/* ------------------------------------------------------------------ */
static void handle_metrics(int fd, const char *body)
{
    cJSON *root = cJSON_Parse(body);
    if (!root) {
        send_response(fd, 400, "Bad Request", "{\"error\":\"invalid json\"}");
        return;
    }

    Container c = {0};
    cJSON *v;

    v = cJSON_GetObjectItemCaseSensitive(root, "id");
    if (cJSON_IsString(v)) strncpy(c.id, v->valuestring, MAX_ID_LEN - 1);

    v = cJSON_GetObjectItemCaseSensitive(root, "service");
    if (cJSON_IsString(v)) strncpy(c.service, v->valuestring, MAX_SVC_LEN - 1);
    else strncpy(c.service, "default", MAX_SVC_LEN - 1);

    v = cJSON_GetObjectItemCaseSensitive(root, "host");
    if (cJSON_IsString(v)) strncpy(c.host, v->valuestring, MAX_HOST_LEN - 1);

    v = cJSON_GetObjectItemCaseSensitive(root, "port");
    if (cJSON_IsNumber(v)) c.port = (int)v->valuedouble;

    v = cJSON_GetObjectItemCaseSensitive(root, "cpu_pct");
    if (cJSON_IsNumber(v)) c.cpu_pct = v->valuedouble;

    v = cJSON_GetObjectItemCaseSensitive(root, "mem_pct");
    if (cJSON_IsNumber(v)) c.mem_pct = v->valuedouble;

    v = cJSON_GetObjectItemCaseSensitive(root, "inflight");
    if (cJSON_IsNumber(v)) c.inflight = (int)v->valuedouble;

    v = cJSON_GetObjectItemCaseSensitive(root, "error_rate");
    if (cJSON_IsNumber(v)) c.error_rate = v->valuedouble;

    v = cJSON_GetObjectItemCaseSensitive(root, "status");
    if (cJSON_IsString(v)) c.status = parse_status(v->valuestring);

    cJSON_Delete(root);

    if (!c.id[0] || !c.host[0] || c.port == 0) {
        send_response(fd, 400, "Bad Request", "{\"error\":\"missing id/host/port\"}");
        return;
    }

    if (state_upsert(&c) != 0) {
        send_response(fd, 500, "Internal Server Error", "{\"error\":\"upsert failed\"}");
        return;
    }

    send_response(fd, 200, "OK", "{\"ok\":true}");
}

/* ------------------------------------------------------------------ */
/* Handle GET /pool                                                    */
/* ------------------------------------------------------------------ */
static const char *status_str(ContainerStatus s) {
    switch (s) {
        case CONTAINER_PENDING:  return "pending";
        case CONTAINER_RAMPING:  return "ramping";
        case CONTAINER_ACTIVE:   return "active";
        case CONTAINER_DRAINING: return "draining";
    }
    return "unknown";
}

static void handle_pool(int fd)
{
    const ContainerPool *pool = state_pool_acquire();

    cJSON *arr = cJSON_CreateArray();
    for (int i = 0; i < pool->count; i++) {
        const Container *c = &pool->containers[i];
        cJSON *obj = cJSON_CreateObject();
        cJSON_AddStringToObject(obj, "id",     c->id);
        cJSON_AddStringToObject(obj, "service", c->service);
        cJSON_AddStringToObject(obj, "host",   c->host);
        cJSON_AddNumberToObject(obj, "port",   c->port);
        cJSON_AddNumberToObject(obj, "cpu_pct",    c->cpu_pct);
        cJSON_AddNumberToObject(obj, "mem_pct",    c->mem_pct);
        cJSON_AddNumberToObject(obj, "inflight",   c->inflight);
        cJSON_AddNumberToObject(obj, "error_rate", c->error_rate);
        cJSON_AddStringToObject(obj, "status", status_str(c->status));
        cJSON_AddItemToArray(arr, obj);
    }

    state_pool_release();

    char *body = cJSON_Print(arr);
    cJSON_Delete(arr);
    send_response(fd, 200, "OK", body ? body : "[]");
    free(body);
}

/* ------------------------------------------------------------------ */
/* Handle GET /health and GET /ready                                   */
/* ------------------------------------------------------------------ */
static void handle_health(int fd)
{
    const ContainerPool *pool = state_pool_acquire();
    int active = 0;
    for (int i = 0; i < pool->count; i++) {
        if (pool->containers[i].status == CONTAINER_ACTIVE ||
            pool->containers[i].status == CONTAINER_RAMPING)
            active++;
    }
    int total = pool->count;
    state_pool_release();

    cJSON *obj = cJSON_CreateObject();
    cJSON_AddStringToObject(obj, "status", "ok");
    cJSON_AddStringToObject(obj, "version", ALB_VERSION);
    cJSON_AddNumberToObject(obj, "active_containers", active);
    cJSON_AddNumberToObject(obj, "total_containers",  total);
    cJSON_AddBoolToObject(obj,   "is_leader", state_is_leader());

    char *body = cJSON_PrintUnformatted(obj);
    cJSON_Delete(obj);
    send_response(fd, 200, "OK", body ? body : "{\"status\":\"ok\"}");
    free(body);
}

/* ------------------------------------------------------------------ */
/* Handle GET /prometheus                                              */
/* ------------------------------------------------------------------ */
static void handle_prometheus(int fd)
{
    char buf[16384];
    int n = prom_render(&g_metrics, buf, sizeof(buf));
    /* Prometheus expects text/plain content type */
    char header[256];
    int hlen = snprintf(header, sizeof(header),
                        "HTTP/1.0 200 OK\r\n"
                        "Content-Type: text/plain; version=0.0.4; charset=utf-8\r\n"
                        "Content-Length: %d\r\n"
                        "Connection: close\r\n"
                        "\r\n", n);
    write(fd, header, (size_t)hlen);
    write(fd, buf, (size_t)n);
}

/* ------------------------------------------------------------------ */
/* Handle GET /ui — serve dashboard HTML                               */
/* ------------------------------------------------------------------ */
static char *g_dashboard_html = NULL;
static size_t g_dashboard_len = 0;
static unsigned char *g_logo_png = NULL;
static size_t g_logo_len = 0;

static void load_dashboard(void)
{
    /* Load HTML */
    const char *html_paths[] = {
        "ui/dashboard.html",
        "/opt/smart-alb/ui/dashboard.html",
        NULL
    };
    for (int i = 0; html_paths[i]; i++) {
        FILE *f = fopen(html_paths[i], "r");
        if (!f) continue;
        fseek(f, 0, SEEK_END);
        long sz = ftell(f);
        rewind(f);
        g_dashboard_html = malloc(sz + 1);
        if (g_dashboard_html) {
            g_dashboard_len = fread(g_dashboard_html, 1, sz, f);
            g_dashboard_html[g_dashboard_len] = '\0';
        }
        fclose(f);
        LOG_INFO("Dashboard loaded from %s (%zu bytes)", html_paths[i], g_dashboard_len);
        break;
    }

    /* Load logo PNG */
    const char *logo_paths[] = {
        "ui/vertex-logo.png",
        "/opt/smart-alb/ui/vertex-logo.png",
        NULL
    };
    for (int i = 0; logo_paths[i]; i++) {
        FILE *f = fopen(logo_paths[i], "rb");
        if (!f) continue;
        fseek(f, 0, SEEK_END);
        long sz = ftell(f);
        rewind(f);
        g_logo_png = malloc(sz);
        if (g_logo_png) {
            g_logo_len = fread(g_logo_png, 1, sz, f);
        }
        fclose(f);
        LOG_INFO("Logo loaded from %s (%zu bytes)", logo_paths[i], g_logo_len);
        break;
    }
}

static void handle_dashboard(int fd)
{
    if (!g_dashboard_html) {
        send_response(fd, 404, "Not Found",
                      "{\"error\":\"dashboard not found\"}");
        return;
    }
    char header[256];
    int hlen = snprintf(header, sizeof(header),
                        "HTTP/1.0 200 OK\r\n"
                        "Content-Type: text/html; charset=utf-8\r\n"
                        "Content-Length: %zu\r\n"
                        "Cache-Control: no-cache\r\n"
                        "Connection: close\r\n"
                        "\r\n", g_dashboard_len);
    write(fd, header, (size_t)hlen);
    write(fd, g_dashboard_html, g_dashboard_len);
}

static void handle_logo(int fd)
{
    if (!g_logo_png) {
        send_response(fd, 404, "Not Found", "{\"error\":\"logo not found\"}");
        return;
    }
    char header[256];
    int hlen = snprintf(header, sizeof(header),
                        "HTTP/1.0 200 OK\r\n"
                        "Content-Type: image/png\r\n"
                        "Content-Length: %zu\r\n"
                        "Cache-Control: public, max-age=86400\r\n"
                        "Connection: close\r\n"
                        "\r\n", g_logo_len);
    write(fd, header, (size_t)hlen);
    write(fd, g_logo_png, g_logo_len);
}

/* ------------------------------------------------------------------ */
/* Per-connection handler                                              */
/* ------------------------------------------------------------------ */
static void *conn_handler(void *arg)
{
    int fd = (int)(intptr_t)arg;
    char buf[8192];
    int n = read_request(fd, buf, sizeof(buf));
    if (n <= 0) { close(fd); return NULL; }

    /* Parse request line */
    char method[16] = {0}, path[256] = {0};
    sscanf(buf, "%15s %255s", method, path);

    /* Find body (after \r\n\r\n) */
    const char *body = strstr(buf, "\r\n\r\n");
    if (body) body += 4;

    /* Extract Authorization header for admin API auth */
    char auth_header[512] = {0};
    const char *auth_line = strcasestr(buf, "\r\nAuthorization:");
    if (auth_line) {
        auth_line += 16;  /* skip "\r\nAuthorization:" */
        while (*auth_line == ' ') auth_line++;
        int i = 0;
        while (*auth_line && *auth_line != '\r' && *auth_line != '\n' &&
               i < (int)sizeof(auth_header) - 1)
            auth_header[i++] = *auth_line++;
        auth_header[i] = '\0';
    }

    if (strcmp(method, "POST") == 0 && strcmp(path, "/metrics") == 0) {
        handle_metrics(fd, body);
    } else if (strcmp(method, "GET") == 0 && strcmp(path, "/pool") == 0) {
        handle_pool(fd);
    } else if (strcmp(method, "GET") == 0 &&
               (strcmp(path, "/health") == 0 || strcmp(path, "/ready") == 0)) {
        handle_health(fd);
    } else if (strcmp(method, "GET") == 0 &&
               (strcmp(path, "/prometheus") == 0 ||
                strcmp(path, "/metrics/prometheus") == 0)) {
        handle_prometheus(fd);
    } else if (strcmp(method, "GET") == 0 &&
               (strcmp(path, "/ui") == 0 || strcmp(path, "/") == 0 ||
                strcmp(path, "/dashboard") == 0)) {
        handle_dashboard(fd);
    } else if (strcmp(method, "GET") == 0 &&
               strcmp(path, "/ui/vertex-logo.png") == 0) {
        handle_logo(fd);
    } else if (admin_handle(fd, method, path, body, auth_header)) {
        /* handled by admin API */
    } else {
        send_response(fd, 404, "Not Found", "{\"error\":\"not found\"}");
    }

    close(fd);
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Public API                                                          */
/* ------------------------------------------------------------------ */
int ingestion_init(const AlbConfig *cfg)
{
    g_listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (g_listen_fd < 0) { LOG_ERROR("ingestion socket: %s", strerror(errno)); return -1; }

    int opt = 1;
    setsockopt(g_listen_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct sockaddr_in addr = {0};
    addr.sin_family      = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port        = htons((uint16_t)cfg->metrics_port);

    if (bind(g_listen_fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        LOG_ERROR("ingestion bind(%d): %s", cfg->metrics_port, strerror(errno));
        close(g_listen_fd);
        return -1;
    }

    if (listen(g_listen_fd, 64) != 0) {
        LOG_ERROR("ingestion listen: %s", strerror(errno));
        close(g_listen_fd);
        return -1;
    }

    LOG_INFO("Ingestion server ready on port %d", cfg->metrics_port);

    /* Load dashboard HTML */
    load_dashboard();

    return 0;
}

void ingestion_destroy(void)
{
    g_running = 0;
    if (g_listen_fd >= 0) { shutdown(g_listen_fd, SHUT_RDWR); close(g_listen_fd); }
}

int ingestion_run(void)
{
    while (g_running && *alb_running_flag()) {
        struct sockaddr_in client;
        socklen_t clen = sizeof(client);
        int cfd = accept(g_listen_fd, (struct sockaddr *)&client, &clen);
        if (cfd < 0) {
            if (g_running && *alb_running_flag())
                LOG_WARN("ingestion accept: %s", strerror(errno));
            continue;
        }

        pthread_t th;
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        pthread_create(&th, &attr, conn_handler, (void *)(intptr_t)cfd);
        pthread_attr_destroy(&attr);
    }
    return 0;
}
