/*
 * agent/agent.c — Container sidecar metrics agent
 *
 * Reads CPU from /proc/self/stat and memory from /proc/self/status,
 * then POSTs a JSON payload to the ALB ingestion endpoint every
 * PUSH_INTERVAL_SEC seconds.
 *
 * Config via environment variables:
 *   ALB_INGESTION_URL  — e.g. http://10.0.0.1:9090/metrics
 *   CONTAINER_ID       — unique container identifier
 *   CONTAINER_HOST     — IP/hostname reachable by the ALB proxy
 *   CONTAINER_PORT     — port the application listens on
 *   PUSH_INTERVAL_SEC  — push interval (default 2)
 *
 * On SIGTERM: sends a final push with status="draining", then exits 0.
 */

#define _POSIX_C_SOURCE 200809L

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <signal.h>
#include <time.h>
#include <sys/sysinfo.h>
#include <errno.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netdb.h>
#include <arpa/inet.h>

#include "cJSON.h"

/* ------------------------------------------------------------------ */
/* Globals                                                             */
/* ------------------------------------------------------------------ */
static volatile int g_running  = 1;
static volatile int g_draining = 0;

static char g_ingestion_url[512];
static char g_container_id[128];
static char g_container_host[128];
static char g_service_name[128];
static int  g_container_port = 8080;
static int  g_push_interval  = 2;

/* Parsed from g_ingestion_url */
static char g_http_host[256];
static int  g_http_port = 9090;
static char g_http_path[256];

/* ------------------------------------------------------------------ */
/* Simple log                                                          */
/* ------------------------------------------------------------------ */
#define LOG(fmt, ...) do {                                  \
    time_t _n = time(NULL);                                 \
    struct tm *_t = gmtime(&_n);                            \
    char _ts[32];                                           \
    strftime(_ts, sizeof(_ts), "%Y-%m-%dT%H:%M:%SZ", _t);  \
    fprintf(stderr, "%s [agent] " fmt "\n", _ts, ##__VA_ARGS__); \
} while(0)

/* ------------------------------------------------------------------ */
/* Signal handler                                                      */
/* ------------------------------------------------------------------ */
static void on_signal(int sig)
{
    if (sig == SIGTERM || sig == SIGINT) {
        g_draining = 1;
        g_running  = 0;
    }
}

/* ------------------------------------------------------------------ */
/* CPU measurement via /proc/self/stat                                 */
/* ------------------------------------------------------------------ */
static long read_proc_cpu_jiffies(void)
{
    FILE *f = fopen("/proc/self/stat", "r");
    if (!f) return -1;

    char buf[1024];
    if (!fgets(buf, sizeof(buf), f)) { fclose(f); return -1; }
    fclose(f);

    /* Skip past the comm field (may contain spaces, enclosed in parens) */
    char *p = strrchr(buf, ')');
    if (!p) return -1;
    p += 2;  /* skip ") " */

    /* Fields after comm: state(3), ppid(4), ... utime(14), stime(15)
     * We need to advance from field 3 to fields 14 and 15. */
    long utime = 0, stime = 0;
    int field = 3;
    char *saveptr;
    char *tok = strtok_r(p, " ", &saveptr);
    while (tok) {
        if (field == 14) utime = atol(tok);
        if (field == 15) { stime = atol(tok); break; }
        field++;
        tok = strtok_r(NULL, " ", &saveptr);
    }

    return utime + stime;
}

static double measure_cpu(int interval_sec)
{
    long j1 = read_proc_cpu_jiffies();
    if (j1 < 0) return 0.0;

    sleep((unsigned)interval_sec);

    long j2 = read_proc_cpu_jiffies();
    if (j2 < 0) return 0.0;

    long delta = j2 - j1;
    long clk = sysconf(_SC_CLK_TCK);
    int ncpu = get_nprocs();
    if (clk <= 0 || ncpu <= 0) return 0.0;

    double cpu_pct = (double)delta / ((double)interval_sec * clk * ncpu) * 100.0;
    if (cpu_pct > 100.0) cpu_pct = 100.0;
    if (cpu_pct < 0.0)   cpu_pct = 0.0;
    return cpu_pct;
}

/* ------------------------------------------------------------------ */
/* Memory measurement via /proc/self/status + /proc/meminfo            */
/* ------------------------------------------------------------------ */
static long read_vmrss_kb(void)
{
    FILE *f = fopen("/proc/self/status", "r");
    if (!f) return -1;

    char line[256];
    long rss_kb = -1;
    while (fgets(line, sizeof(line), f)) {
        if (strncmp(line, "VmRSS:", 6) == 0) {
            rss_kb = atol(line + 6);
            break;
        }
    }
    fclose(f);
    return rss_kb;
}

static long read_memtotal_kb(void)
{
    FILE *f = fopen("/proc/meminfo", "r");
    if (!f) return -1;

    char line[256];
    long total_kb = -1;
    while (fgets(line, sizeof(line), f)) {
        if (strncmp(line, "MemTotal:", 9) == 0) {
            total_kb = atol(line + 9);
            break;
        }
    }
    fclose(f);
    return total_kb;
}

static double measure_mem(void)
{
    long rss   = read_vmrss_kb();
    long total = read_memtotal_kb();
    if (rss < 0 || total <= 0) return 0.0;
    double pct = (double)rss / (double)total * 100.0;
    if (pct > 100.0) pct = 100.0;
    return pct;
}

/* ------------------------------------------------------------------ */
/* Parse ingestion URL into host, port, path                           */
/* ------------------------------------------------------------------ */
static int parse_url(const char *url)
{
    const char *p = url;
    if (strncmp(p, "http://", 7) == 0) p += 7;
    else if (strncmp(p, "https://", 8) == 0) p += 8;

    const char *slash = strchr(p, '/');
    const char *colon = strchr(p, ':');

    if (colon && (!slash || colon < slash)) {
        size_t hlen = (size_t)(colon - p);
        if (hlen >= sizeof(g_http_host)) hlen = sizeof(g_http_host) - 1;
        memcpy(g_http_host, p, hlen);
        g_http_host[hlen] = '\0';
        g_http_port = atoi(colon + 1);
    } else if (slash) {
        size_t hlen = (size_t)(slash - p);
        if (hlen >= sizeof(g_http_host)) hlen = sizeof(g_http_host) - 1;
        memcpy(g_http_host, p, hlen);
        g_http_host[hlen] = '\0';
        g_http_port = 80;
    } else {
        strncpy(g_http_host, p, sizeof(g_http_host) - 1);
        g_http_port = 80;
    }

    if (slash) strncpy(g_http_path, slash, sizeof(g_http_path) - 1);
    else       strncpy(g_http_path, "/metrics", sizeof(g_http_path) - 1);

    return 0;
}

/* ------------------------------------------------------------------ */
/* Raw HTTP POST (no libcurl dependency — keeps agent lightweight)     */
/* ------------------------------------------------------------------ */
static int http_post(const char *body)
{
    struct addrinfo hints = {0}, *res;
    hints.ai_family   = AF_INET;
    hints.ai_socktype = SOCK_STREAM;

    char port_str[16];
    snprintf(port_str, sizeof(port_str), "%d", g_http_port);

    if (getaddrinfo(g_http_host, port_str, &hints, &res) != 0) {
        LOG("DNS resolve failed for %s", g_http_host);
        return -1;
    }

    int fd = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (fd < 0) { freeaddrinfo(res); return -1; }

    if (connect(fd, res->ai_addr, res->ai_addrlen) != 0) {
        LOG("connect to %s:%d failed: %s", g_http_host, g_http_port, strerror(errno));
        close(fd);
        freeaddrinfo(res);
        return -1;
    }
    freeaddrinfo(res);

    size_t body_len = strlen(body);
    char header[1024];
    int hlen = snprintf(header, sizeof(header),
                        "POST %s HTTP/1.0\r\n"
                        "Host: %s:%d\r\n"
                        "Content-Type: application/json\r\n"
                        "Content-Length: %zu\r\n"
                        "Connection: close\r\n"
                        "\r\n",
                        g_http_path, g_http_host, g_http_port, body_len);

    if (write(fd, header, (size_t)hlen) < 0 ||
        write(fd, body, body_len) < 0) {
        LOG("write failed: %s", strerror(errno));
        close(fd);
        return -1;
    }

    /* Read just enough to check for 2xx */
    char resp[256];
    ssize_t n = read(fd, resp, sizeof(resp) - 1);
    close(fd);

    if (n > 0) {
        resp[n] = '\0';
        if (strstr(resp, " 200 ") || strstr(resp, " 201 ") || strstr(resp, " 204 "))
            return 0;
    }

    return -1;
}

/* ------------------------------------------------------------------ */
/* Build and send a metric push                                        */
/* ------------------------------------------------------------------ */
static int push_metrics(double cpu_pct, double mem_pct, const char *status)
{
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "id",     g_container_id);
    cJSON_AddStringToObject(root, "service", g_service_name);
    cJSON_AddStringToObject(root, "host",   g_container_host);
    cJSON_AddNumberToObject(root, "port",   g_container_port);
    cJSON_AddNumberToObject(root, "cpu_pct",    cpu_pct);
    cJSON_AddNumberToObject(root, "mem_pct",    mem_pct);
    cJSON_AddNumberToObject(root, "inflight",   0);
    cJSON_AddNumberToObject(root, "error_rate", 0.0);
    cJSON_AddStringToObject(root, "status", status);

    char *body = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!body) return -1;

    int rc = http_post(body);
    free(body);
    return rc;
}

/* ------------------------------------------------------------------ */
/* Main                                                                */
/* ------------------------------------------------------------------ */
int main(void)
{
    const char *url  = getenv("ALB_INGESTION_URL");
    const char *id   = getenv("CONTAINER_ID");
    const char *host = getenv("CONTAINER_HOST");
    const char *port = getenv("CONTAINER_PORT");
    const char *svc  = getenv("SERVICE_NAME");
    const char *interval = getenv("PUSH_INTERVAL_SEC");

    if (!url || !id || !host) {
        fprintf(stderr, "Required env: ALB_INGESTION_URL, CONTAINER_ID, CONTAINER_HOST\n");
        return 1;
    }

    strncpy(g_ingestion_url, url, sizeof(g_ingestion_url) - 1);
    strncpy(g_container_id,  id,  sizeof(g_container_id)  - 1);
    strncpy(g_container_host, host, sizeof(g_container_host) - 1);
    strncpy(g_service_name, svc ? svc : "default", sizeof(g_service_name) - 1);
    if (port)     g_container_port = atoi(port);
    if (interval) g_push_interval  = atoi(interval);
    if (g_push_interval < 1) g_push_interval = 2;

    if (parse_url(g_ingestion_url) != 0) {
        LOG("Failed to parse ALB_INGESTION_URL");
        return 1;
    }

    struct sigaction sa = {0};
    sa.sa_handler = on_signal;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT,  &sa, NULL);

    LOG("Agent starting: id=%s host=%s port=%d interval=%ds url=%s",
        g_container_id, g_container_host, g_container_port,
        g_push_interval, g_ingestion_url);

    while (g_running) {
        /* measure_cpu() sleeps internally for push_interval */
        double cpu = measure_cpu(g_push_interval);
        double mem = measure_mem();

        if (!g_running && g_draining) break;

        int rc = push_metrics(cpu, mem, "active");
        if (rc != 0)
            LOG("Push failed (will retry)");
    }

    /* SIGTERM received — send final draining push */
    if (g_draining) {
        LOG("Sending drain notification");
        double mem = measure_mem();
        push_metrics(0.0, mem, "draining");
    }

    LOG("Agent exiting");
    return 0;
}
