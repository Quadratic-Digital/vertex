/*
 * core/src/route_table.c — Host + path prefix → service routing
 *
 * Longest path prefix wins.  Host "*" matches any host.
 * Routes are sorted by path length descending on load for fast matching.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "alb.h"
#include "route_table.h"
#include "cJSON.h"

RouteTable g_route_table;

void rt_init(RouteTable *rt)
{
    memset(rt, 0, sizeof(*rt));
    strncpy(rt->default_service, "default", RT_MAX_SVC_LEN - 1);
    pthread_rwlock_init(&rt->lock, NULL);
}

/* Sort comparator: longest path prefix first */
static int route_cmp(const void *a, const void *b)
{
    const Route *ra = a, *rb = b;
    int la = (int)strlen(ra->path_prefix);
    int lb = (int)strlen(rb->path_prefix);
    return lb - la;  /* descending */
}

static int load_routes_locked(RouteTable *rt, cJSON *arr)
{
    rt->count = 0;

    cJSON *item;
    cJSON_ArrayForEach(item, arr) {
        if (rt->count >= RT_MAX_ROUTES) break;
        Route *r = &rt->routes[rt->count];
        memset(r, 0, sizeof(*r));

        cJSON *v;
        v = cJSON_GetObjectItemCaseSensitive(item, "host");
        if (cJSON_IsString(v)) strncpy(r->host, v->valuestring, RT_MAX_HOST_LEN - 1);
        else strncpy(r->host, "*", RT_MAX_HOST_LEN - 1);

        v = cJSON_GetObjectItemCaseSensitive(item, "path_prefix");
        if (cJSON_IsString(v)) strncpy(r->path_prefix, v->valuestring, RT_MAX_PATH_LEN - 1);
        else strncpy(r->path_prefix, "/", RT_MAX_PATH_LEN - 1);

        v = cJSON_GetObjectItemCaseSensitive(item, "service");
        if (cJSON_IsString(v)) strncpy(r->service, v->valuestring, RT_MAX_SVC_LEN - 1);
        else strncpy(r->service, "default", RT_MAX_SVC_LEN - 1);

        v = cJSON_GetObjectItemCaseSensitive(item, "strip_prefix");
        r->strip_prefix = (cJSON_IsTrue(v)) ? 1 : 0;

        v = cJSON_GetObjectItemCaseSensitive(item, "sticky");
        r->sticky = (cJSON_IsTrue(v)) ? 1 : 0;

        v = cJSON_GetObjectItemCaseSensitive(item, "sticky_cookie");
        if (cJSON_IsString(v)) strncpy(r->sticky_cookie, v->valuestring, sizeof(r->sticky_cookie) - 1);
        else strncpy(r->sticky_cookie, "_alb_sticky", sizeof(r->sticky_cookie) - 1);

        v = cJSON_GetObjectItemCaseSensitive(item, "sticky_ttl_sec");
        r->sticky_ttl_sec = cJSON_IsNumber(v) ? (int)v->valuedouble : 3600;

        rt->count++;
    }

    /* Sort by path length descending (longest prefix match first) */
    qsort(rt->routes, (size_t)rt->count, sizeof(Route), route_cmp);

    return 0;
}

int rt_load_json(RouteTable *rt, const char *json_array)
{
    if (!json_array || !json_array[0]) return 0;  /* no routes = use default */

    cJSON *arr = cJSON_Parse(json_array);
    if (!arr || !cJSON_IsArray(arr)) {
        if (arr) cJSON_Delete(arr);
        LOG_WARN("route_table: invalid JSON, using default route");
        return 0;
    }

    pthread_rwlock_wrlock(&rt->lock);
    int rc = load_routes_locked(rt, arr);
    pthread_rwlock_unlock(&rt->lock);

    cJSON_Delete(arr);
    LOG_INFO("route_table: loaded %d routes", rt->count);
    return rc;
}

const Route *rt_match(RouteTable *rt, const char *host, const char *path)
{
    pthread_rwlock_rdlock(&rt->lock);

    for (int i = 0; i < rt->count; i++) {
        const Route *r = &rt->routes[i];

        /* Host match: "*" matches anything, otherwise case-insensitive */
        if (r->host[0] != '*' && strcasecmp(r->host, host) != 0)
            continue;

        /* Path prefix match */
        size_t plen = strlen(r->path_prefix);
        if (strncmp(path, r->path_prefix, plen) == 0) {
            /* Prefix must end at a path boundary */
            if (plen == 1 || path[plen] == '\0' || path[plen] == '/' ||
                r->path_prefix[plen - 1] == '/')
                return r;  /* caller must call rt_release() */
        }
    }

    /* No match — return NULL (caller should use default_service) */
    return NULL;
}

void rt_release(RouteTable *rt)
{
    pthread_rwlock_unlock(&rt->lock);
}

int rt_reload(RouteTable *rt, const char *json_array)
{
    LOG_INFO("route_table: reloading");
    return rt_load_json(rt, json_array);
}

/* ------------------------------------------------------------------ */
/* Find a route by host + path_prefix (must hold write lock)           */
/* ------------------------------------------------------------------ */
static int rt_find_locked(RouteTable *rt, const char *host,
                          const char *path_prefix)
{
    for (int i = 0; i < rt->count; i++) {
        if (strcasecmp(rt->routes[i].host, host) == 0 &&
            strcmp(rt->routes[i].path_prefix, path_prefix) == 0)
            return i;
    }
    return -1;
}

/* Re-sort after mutation */
static void rt_sort(RouteTable *rt)
{
    qsort(rt->routes, (size_t)rt->count, sizeof(Route), route_cmp);
}

int rt_add(RouteTable *rt, const Route *route)
{
    pthread_rwlock_wrlock(&rt->lock);

    if (rt->count >= RT_MAX_ROUTES) {
        pthread_rwlock_unlock(&rt->lock);
        return -1;
    }

    /* Check for duplicate */
    int idx = rt_find_locked(rt, route->host, route->path_prefix);
    if (idx >= 0) {
        pthread_rwlock_unlock(&rt->lock);
        LOG_WARN("route_table: duplicate route %s %s", route->host, route->path_prefix);
        return -1;
    }

    rt->routes[rt->count] = *route;
    rt->count++;
    rt_sort(rt);

    pthread_rwlock_unlock(&rt->lock);
    LOG_INFO("route_table: added %s %s → %s", route->host, route->path_prefix,
             route->service);
    return 0;
}

int rt_remove(RouteTable *rt, const char *host, const char *path_prefix)
{
    pthread_rwlock_wrlock(&rt->lock);

    int idx = rt_find_locked(rt, host, path_prefix);
    if (idx < 0) {
        pthread_rwlock_unlock(&rt->lock);
        return -1;
    }

    char svc[RT_MAX_SVC_LEN];
    strncpy(svc, rt->routes[idx].service, RT_MAX_SVC_LEN - 1);

    if (idx < rt->count - 1)
        memmove(&rt->routes[idx], &rt->routes[idx + 1],
                sizeof(Route) * (rt->count - 1 - idx));
    rt->count--;

    pthread_rwlock_unlock(&rt->lock);
    LOG_INFO("route_table: removed %s %s (was → %s)", host, path_prefix, svc);
    return 0;
}

int rt_update(RouteTable *rt, const Route *route)
{
    pthread_rwlock_wrlock(&rt->lock);

    int idx = rt_find_locked(rt, route->host, route->path_prefix);
    if (idx < 0) {
        pthread_rwlock_unlock(&rt->lock);
        return -1;
    }

    rt->routes[idx] = *route;
    rt_sort(rt);

    pthread_rwlock_unlock(&rt->lock);
    LOG_INFO("route_table: updated %s %s → %s", route->host, route->path_prefix,
             route->service);
    return 0;
}

char *rt_export_json(RouteTable *rt)
{
    pthread_rwlock_rdlock(&rt->lock);

    cJSON *arr = cJSON_CreateArray();
    for (int i = 0; i < rt->count; i++) {
        const Route *r = &rt->routes[i];
        cJSON *obj = cJSON_CreateObject();
        cJSON_AddStringToObject(obj, "host",        r->host);
        cJSON_AddStringToObject(obj, "path_prefix", r->path_prefix);
        cJSON_AddStringToObject(obj, "service",     r->service);
        if (r->strip_prefix) cJSON_AddTrueToObject(obj, "strip_prefix");
        if (r->sticky) {
            cJSON_AddTrueToObject(obj, "sticky");
            cJSON_AddStringToObject(obj, "sticky_cookie", r->sticky_cookie);
            cJSON_AddNumberToObject(obj, "sticky_ttl_sec", r->sticky_ttl_sec);
        }
        cJSON_AddItemToArray(arr, obj);
    }

    pthread_rwlock_unlock(&rt->lock);

    char *out = cJSON_Print(arr);
    cJSON_Delete(arr);
    return out;
}

void rt_destroy(RouteTable *rt)
{
    pthread_rwlock_destroy(&rt->lock);
}
