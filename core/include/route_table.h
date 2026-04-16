#pragma once

#include <pthread.h>

#define RT_MAX_ROUTES     128
#define RT_MAX_HOST_LEN   256
#define RT_MAX_PATH_LEN   256
#define RT_MAX_SVC_LEN    128

typedef struct {
    char host[RT_MAX_HOST_LEN];      /* e.g. "api.example.com" or "*" */
    char path_prefix[RT_MAX_PATH_LEN]; /* e.g. "/api/v2" or "/" */
    char service[RT_MAX_SVC_LEN];    /* service name → pool filter */
    int  strip_prefix;               /* 1 = strip path_prefix before forwarding */
    int  sticky;                     /* 1 = enable session affinity */
    char sticky_cookie[64];          /* cookie name for affinity (default: _alb_sticky) */
    int  sticky_ttl_sec;             /* cookie TTL (default: 3600) */
} Route;

typedef struct {
    Route            routes[RT_MAX_ROUTES];
    int              count;
    char             default_service[RT_MAX_SVC_LEN]; /* fallback if no route matches */
    pthread_rwlock_t lock;
} RouteTable;

/* Initialise the route table. */
void rt_init(RouteTable *rt);

/* Load routes from a cJSON array. Returns 0 on success. */
int  rt_load_json(RouteTable *rt, const char *json_array);

/* Match a request Host + path to a route.
 * Returns pointer to matching Route, or NULL if no match.
 * Caller must call rt_release() after use. */
const Route *rt_match(RouteTable *rt, const char *host, const char *path);
void         rt_release(RouteTable *rt);

/* Reload routes (for SIGHUP). Thread-safe. */
int  rt_reload(RouteTable *rt, const char *json_array);

/* Add a route. Returns 0 on success, -1 if table full. Thread-safe. */
int  rt_add(RouteTable *rt, const Route *route);

/* Remove a route by host + path_prefix. Returns 0 if found, -1 if not. */
int  rt_remove(RouteTable *rt, const char *host, const char *path_prefix);

/* Update a route (matched by host + path_prefix). Returns 0 if found. */
int  rt_update(RouteTable *rt, const Route *route);

/* Export current routes as a cJSON array string (caller frees). */
char *rt_export_json(RouteTable *rt);

void rt_destroy(RouteTable *rt);

/* Global route table instance */
extern RouteTable g_route_table;
