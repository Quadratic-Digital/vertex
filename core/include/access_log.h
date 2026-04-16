#pragma once

#include <time.h>

typedef struct {
    const char *client_ip;
    const char *method;
    const char *path;
    const char *host;
    int         status;
    size_t      bytes_sent;
    size_t      bytes_received;
    long        duration_us;
    const char *upstream_host;
    int         upstream_port;
    int         retries;
    int         keep_alive;
} AccessLogEntry;

/* Write a JSON-formatted access log line to stderr. Thread-safe. */
void access_log_write(const AccessLogEntry *entry);
