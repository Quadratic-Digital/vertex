/*
 * core/src/access_log.c — JSON-structured access logging to stderr
 *
 * Thread-safe: each call writes a complete line atomically via fprintf.
 */

#include <stdio.h>
#include <time.h>
#include <pthread.h>

#include "access_log.h"

static pthread_mutex_t g_log_lock = PTHREAD_MUTEX_INITIALIZER;

void access_log_write(const AccessLogEntry *e)
{
    char ts[32];
    time_t now = time(NULL);
    struct tm *t = gmtime(&now);
    strftime(ts, sizeof(ts), "%Y-%m-%dT%H:%M:%SZ", t);

    pthread_mutex_lock(&g_log_lock);
    fprintf(stderr,
            "{\"ts\":\"%s\","
            "\"client\":\"%s\","
            "\"method\":\"%s\","
            "\"path\":\"%s\","
            "\"host\":\"%s\","
            "\"status\":%d,"
            "\"bytes_sent\":%zu,"
            "\"bytes_recv\":%zu,"
            "\"duration_ms\":%.3f,"
            "\"upstream\":\"%s:%d\","
            "\"retries\":%d,"
            "\"keep_alive\":%d"
            "}\n",
            ts,
            e->client_ip  ? e->client_ip  : "-",
            e->method     ? e->method     : "-",
            e->path       ? e->path       : "-",
            e->host       ? e->host       : "-",
            e->status,
            e->bytes_sent,
            e->bytes_received,
            e->duration_us / 1000.0,
            e->upstream_host ? e->upstream_host : "-",
            e->upstream_port,
            e->retries,
            e->keep_alive);
    pthread_mutex_unlock(&g_log_lock);
}
