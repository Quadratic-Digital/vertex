#pragma once

#include <time.h>
#include <pthread.h>
#include <stdint.h>

#define ALB_VERSION        "0.3.0"
#define MAX_CONTAINERS     1024
#define MAX_HOST_LEN       128
#define MAX_ID_LEN         64
#define MAX_SVC_LEN        128
#define RAMP_DURATION_SEC  90
#define LEASE_TTL_SEC      6
#define PUSH_INTERVAL_SEC  2

typedef enum {
    CONTAINER_PENDING  = 0,
    CONTAINER_RAMPING,
    CONTAINER_ACTIVE,
    CONTAINER_DRAINING,
} ContainerStatus;

typedef struct {
    char            id[MAX_ID_LEN];
    char            service[MAX_SVC_LEN];
    char            host[MAX_HOST_LEN];
    int             port;
    double          cpu_pct;
    double          mem_pct;
    int             inflight;
    double          error_rate;
    ContainerStatus status;
    time_t          registered_at;
    time_t          last_seen;
    int64_t         etcd_lease_id;
    int             health_ok;        /* 1 = active health check passing */
} Container;

typedef struct {
    Container        containers[MAX_CONTAINERS];
    int              count;
    pthread_rwlock_t lock;
} ContainerPool;

#define LOG_INFO(fmt, ...)  alb_log("INFO",  __FILE__, __LINE__, fmt, ##__VA_ARGS__)
#define LOG_WARN(fmt, ...)  alb_log("WARN",  __FILE__, __LINE__, fmt, ##__VA_ARGS__)
#define LOG_ERROR(fmt, ...) alb_log("ERROR", __FILE__, __LINE__, fmt, ##__VA_ARGS__)

void alb_log(const char *level, const char *file, int line, const char *fmt, ...);
