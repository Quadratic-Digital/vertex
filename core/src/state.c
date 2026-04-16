/*
 * core/src/state.c — etcd-backed container pool + leader election
 *
 * Talks to etcd v3 REST gateway (JSON over HTTP).
 * Keys and values are base64-encoded per the etcd v3 REST spec.
 * Each container gets an etcd lease (TTL = lease_ttl_sec); if the
 * agent stops pushing, the lease expires and the key is auto-deleted.
 * A background sync thread refreshes leases and runs leader election.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <unistd.h>
#include <time.h>
#include <curl/curl.h>

#include "alb.h"
#include "config.h"
#include "state.h"
#include "cJSON.h"

/* ------------------------------------------------------------------ */
/* Module state                                                        */
/* ------------------------------------------------------------------ */
static ContainerPool g_pool;
static const AlbConfig *g_cfg;
static char g_etcd_url[MAX_ENDPOINT_LEN];  /* first endpoint */

static pthread_t g_sync_thread;
static volatile int g_running = 1;
static volatile int g_is_leader = 0;
static int64_t g_leader_lease_id = 0;

/* ------------------------------------------------------------------ */
/* Base64 encode (etcd v3 REST requires base64 keys/values)            */
/* ------------------------------------------------------------------ */
static const char b64_tbl[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

static char *base64_encode(const char *data, size_t len)
{
    size_t olen = 4 * ((len + 2) / 3) + 1;
    char *out = malloc(olen);
    if (!out) return NULL;
    size_t j = 0;
    for (size_t i = 0; i < len; ) {
        uint32_t a = (i < len) ? (unsigned char)data[i++] : 0;
        uint32_t b = (i < len) ? (unsigned char)data[i++] : 0;
        uint32_t c = (i < len) ? (unsigned char)data[i++] : 0;
        uint32_t triple = (a << 16) | (b << 8) | c;
        out[j++] = b64_tbl[(triple >> 18) & 0x3F];
        out[j++] = b64_tbl[(triple >> 12) & 0x3F];
        out[j++] = b64_tbl[(triple >>  6) & 0x3F];
        out[j++] = b64_tbl[ triple        & 0x3F];
    }
    size_t pad = (3 - len % 3) % 3;
    for (size_t i = 0; i < pad; i++) out[j - 1 - i] = '=';
    out[j] = '\0';
    return out;
}

/* ------------------------------------------------------------------ */
/* libcurl helper — POST JSON to etcd                                  */
/* ------------------------------------------------------------------ */
typedef struct {
    char  *data;
    size_t len;
} CurlBuf;

static size_t curl_write_cb(void *ptr, size_t size, size_t nmemb, void *ud)
{
    CurlBuf *buf = ud;
    size_t total = size * nmemb;
    char *tmp = realloc(buf->data, buf->len + total + 1);
    if (!tmp) return 0;
    buf->data = tmp;
    memcpy(buf->data + buf->len, ptr, total);
    buf->len += total;
    buf->data[buf->len] = '\0';
    return total;
}

static char *etcd_post(const char *path, const char *body)
{
    char url[1024];
    snprintf(url, sizeof(url), "%s%s", g_etcd_url, path);

    CURL *ch = curl_easy_init();
    if (!ch) return NULL;

    CurlBuf resp = {0};
    struct curl_slist *hdrs = NULL;
    hdrs = curl_slist_append(hdrs, "Content-Type: application/json");

    curl_easy_setopt(ch, CURLOPT_URL, url);
    curl_easy_setopt(ch, CURLOPT_POSTFIELDS, body);
    curl_easy_setopt(ch, CURLOPT_HTTPHEADER, hdrs);
    curl_easy_setopt(ch, CURLOPT_WRITEFUNCTION, curl_write_cb);
    curl_easy_setopt(ch, CURLOPT_WRITEDATA, &resp);
    curl_easy_setopt(ch, CURLOPT_TIMEOUT, 5L);
    curl_easy_setopt(ch, CURLOPT_NOSIGNAL, 1L);

    CURLcode rc = curl_easy_perform(ch);
    curl_slist_free_all(hdrs);
    curl_easy_cleanup(ch);

    if (rc != CURLE_OK) {
        free(resp.data);
        return NULL;
    }
    return resp.data;
}

/* ------------------------------------------------------------------ */
/* etcd operations                                                     */
/* ------------------------------------------------------------------ */
static int64_t etcd_lease_grant(int ttl_sec)
{
    char body[128];
    snprintf(body, sizeof(body), "{\"TTL\":%d}", ttl_sec);

    char *resp = etcd_post("/v3/lease/grant", body);
    if (!resp) return -1;

    cJSON *root = cJSON_Parse(resp);
    free(resp);
    if (!root) return -1;

    cJSON *id = cJSON_GetObjectItemCaseSensitive(root, "ID");
    int64_t lease_id = -1;
    if (cJSON_IsString(id))
        lease_id = strtoll(id->valuestring, NULL, 10);
    else if (cJSON_IsNumber(id))
        lease_id = (int64_t)id->valuedouble;

    cJSON_Delete(root);
    return lease_id;
}

static int etcd_lease_keepalive(int64_t lease_id)
{
    char body[128];
    snprintf(body, sizeof(body), "{\"ID\":\"%lld\"}", (long long)lease_id);

    char *resp = etcd_post("/v3/lease/keepalive", body);
    if (!resp) return -1;
    free(resp);
    return 0;
}

static int etcd_put(const char *key, const char *value, int64_t lease_id)
{
    char *key_b64 = base64_encode(key, strlen(key));
    char *val_b64 = base64_encode(value, strlen(value));
    if (!key_b64 || !val_b64) { free(key_b64); free(val_b64); return -1; }

    char *body;
    if (lease_id > 0) {
        size_t blen = strlen(key_b64) + strlen(val_b64) + 128;
        body = malloc(blen);
        snprintf(body, blen,
                 "{\"key\":\"%s\",\"value\":\"%s\",\"lease\":\"%lld\"}",
                 key_b64, val_b64, (long long)lease_id);
    } else {
        size_t blen = strlen(key_b64) + strlen(val_b64) + 64;
        body = malloc(blen);
        snprintf(body, blen,
                 "{\"key\":\"%s\",\"value\":\"%s\"}",
                 key_b64, val_b64);
    }
    free(key_b64);
    free(val_b64);

    char *resp = etcd_post("/v3/kv/put", body);
    free(body);
    if (!resp) return -1;
    free(resp);
    return 0;
}

static int etcd_delete(const char *key)
{
    char *key_b64 = base64_encode(key, strlen(key));
    if (!key_b64) return -1;

    char body[512];
    snprintf(body, sizeof(body), "{\"key\":\"%s\"}", key_b64);
    free(key_b64);

    char *resp = etcd_post("/v3/kv/deleterange", body);
    if (!resp) return -1;
    free(resp);
    return 0;
}

/* ------------------------------------------------------------------ */
/* Leader election                                                     */
/*   Grants a 15s lease, attempts PUT with prevExist=false semantics.  */
/*   In etcd v3 REST this is done via a transaction (compare + put).   */
/* ------------------------------------------------------------------ */
static void try_acquire_leader(void)
{
    char leader_key[128];
    snprintf(leader_key, sizeof(leader_key), "%s/scale/leader", g_cfg->etcd.prefix);

    if (g_is_leader && g_leader_lease_id > 0) {
        /* Already leader — just refresh */
        if (etcd_lease_keepalive(g_leader_lease_id) == 0)
            return;
        /* Lost lease */
        g_is_leader = 0;
        g_leader_lease_id = 0;
        LOG_WARN("Lost leader lease — will re-attempt");
    }

    /* Grant a 15s lease */
    int64_t lease = etcd_lease_grant(15);
    if (lease <= 0) return;

    /* Try to create the key (only succeeds if key doesn't exist).
     * etcd v3 REST transaction: compare create_revision == 0 → put */
    char *key_b64 = base64_encode(leader_key, strlen(leader_key));
    const char *val = "leader";
    char *val_b64 = base64_encode(val, strlen(val));
    if (!key_b64 || !val_b64) { free(key_b64); free(val_b64); return; }

    char body[1024];
    snprintf(body, sizeof(body),
             "{"
             "\"compare\":[{\"key\":\"%s\",\"target\":\"CREATE\",\"create_revision\":\"0\"}],"
             "\"success\":[{\"request_put\":{\"key\":\"%s\",\"value\":\"%s\",\"lease\":\"%lld\"}}],"
             "\"failure\":[]"
             "}",
             key_b64, key_b64, val_b64, (long long)lease);
    free(key_b64);
    free(val_b64);

    char *resp = etcd_post("/v3/kv/txn", body);
    if (!resp) return;

    cJSON *root = cJSON_Parse(resp);
    free(resp);
    if (!root) return;

    cJSON *succeeded = cJSON_GetObjectItemCaseSensitive(root, "succeeded");
    if (cJSON_IsTrue(succeeded)) {
        g_is_leader = 1;
        g_leader_lease_id = lease;
        LOG_INFO("Elected as scale leader (lease=%lld)", (long long)lease);
    }
    cJSON_Delete(root);
}

/* ------------------------------------------------------------------ */
/* Pool helpers (in-memory, protected by rwlock)                       */
/* ------------------------------------------------------------------ */
static int pool_find(const char *id)
{
    for (int i = 0; i < g_pool.count; i++)
        if (strcmp(g_pool.containers[i].id, id) == 0) return i;
    return -1;
}

/* ------------------------------------------------------------------ */
/* Background sync thread                                              */
/*   - Refreshes leases for all containers                             */
/*   - Runs leader election every 5s                                   */
/* ------------------------------------------------------------------ */
static void *sync_thread_fn(void *arg)
{
    (void)arg;
    int tick = 0;
    while (g_running) {
        sleep(1);
        tick++;

        /* Refresh container leases every lease_ttl/2 */
        if (tick % (g_cfg->timing.lease_ttl_sec / 2 + 1) == 0) {
            pthread_rwlock_rdlock(&g_pool.lock);
            for (int i = 0; i < g_pool.count; i++) {
                if (g_pool.containers[i].etcd_lease_id > 0)
                    etcd_lease_keepalive(g_pool.containers[i].etcd_lease_id);
            }
            pthread_rwlock_unlock(&g_pool.lock);
        }

        /* Reap stale containers every lease_ttl seconds.
         * If a container hasn't pushed metrics in 2× the lease TTL,
         * its agent is dead — remove it from the pool so the router
         * stops sending traffic to a black hole. */
        if (tick % g_cfg->timing.lease_ttl_sec == 0) {
            time_t now = time(NULL);
            int stale_ttl = g_cfg->timing.lease_ttl_sec * 2;

            pthread_rwlock_wrlock(&g_pool.lock);
            for (int i = 0; i < g_pool.count; ) {
                double age = difftime(now, g_pool.containers[i].last_seen);
                if (g_pool.containers[i].last_seen > 0 && age > stale_ttl) {
                    LOG_INFO("Reaper: evicting stale container %s (last_seen %ds ago)",
                             g_pool.containers[i].id, (int)age);
                    if (i < g_pool.count - 1)
                        memmove(&g_pool.containers[i], &g_pool.containers[i + 1],
                                sizeof(Container) * (g_pool.count - 1 - i));
                    g_pool.count--;
                    /* don't increment i — shifted element now at this index */
                } else {
                    i++;
                }
            }
            pthread_rwlock_unlock(&g_pool.lock);
        }

        /* Leader election every 5s */
        if (tick % 5 == 0)
            try_acquire_leader();
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Public API                                                          */
/* ------------------------------------------------------------------ */
int state_init(const AlbConfig *cfg)
{
    g_cfg = cfg;
    memset(&g_pool, 0, sizeof(g_pool));
    pthread_rwlock_init(&g_pool.lock, NULL);

    /* Use first etcd endpoint */
    strncpy(g_etcd_url, cfg->etcd.endpoints[0], MAX_ENDPOINT_LEN - 1);
    /* Strip trailing slash */
    size_t len = strlen(g_etcd_url);
    if (len > 0 && g_etcd_url[len-1] == '/') g_etcd_url[len-1] = '\0';

    curl_global_init(CURL_GLOBAL_ALL);

    g_running = 1;
    if (pthread_create(&g_sync_thread, NULL, sync_thread_fn, NULL) != 0) {
        LOG_ERROR("Failed to create sync thread");
        return -1;
    }

    LOG_INFO("State initialised (etcd=%s)", g_etcd_url);
    return 0;
}

void state_destroy(void)
{
    g_running = 0;
    pthread_join(g_sync_thread, NULL);
    pthread_rwlock_destroy(&g_pool.lock);
    curl_global_cleanup();
    LOG_INFO("State destroyed");
}

int state_upsert(const Container *c)
{
    pthread_rwlock_wrlock(&g_pool.lock);

    int idx = pool_find(c->id);
    if (idx < 0) {
        /* New container */
        if (g_pool.count >= MAX_CONTAINERS) {
            pthread_rwlock_unlock(&g_pool.lock);
            LOG_WARN("Pool full, rejecting %s", c->id);
            return -1;
        }
        idx = g_pool.count++;
        memset(&g_pool.containers[idx], 0, sizeof(Container));
        strncpy(g_pool.containers[idx].id, c->id, MAX_ID_LEN - 1);
        strncpy(g_pool.containers[idx].service, c->service, MAX_SVC_LEN - 1);
        g_pool.containers[idx].registered_at = time(NULL);
        g_pool.containers[idx].status = CONTAINER_RAMPING;
        g_pool.containers[idx].health_ok = 1;  /* healthy until proven otherwise */

        /* Grant an etcd lease for this container */
        int64_t lease = etcd_lease_grant(g_cfg->timing.lease_ttl_sec);
        g_pool.containers[idx].etcd_lease_id = lease;

        LOG_INFO("Registered new container %s (lease=%lld)", c->id, (long long)lease);
    }

    /* Update metrics */
    Container *dst = &g_pool.containers[idx];
    strncpy(dst->host, c->host, MAX_HOST_LEN - 1);
    dst->port       = c->port;
    dst->cpu_pct    = c->cpu_pct;
    dst->mem_pct    = c->mem_pct;
    dst->inflight   = c->inflight;
    dst->error_rate = c->error_rate;
    dst->last_seen  = time(NULL);

    /* Handle status transitions */
    if (c->status == CONTAINER_DRAINING) {
        dst->status = CONTAINER_DRAINING;
    } else if (dst->status == CONTAINER_RAMPING) {
        time_t age = time(NULL) - dst->registered_at;
        if (age >= g_cfg->routing.ramp_duration_sec)
            dst->status = CONTAINER_ACTIVE;
    }

    int64_t lease_id = dst->etcd_lease_id;
    char id_copy[MAX_ID_LEN];
    strncpy(id_copy, dst->id, MAX_ID_LEN - 1);
    id_copy[MAX_ID_LEN - 1] = '\0';

    pthread_rwlock_unlock(&g_pool.lock);

    /* Persist to etcd (outside lock — etcd call may be slow) */
    cJSON *json = cJSON_CreateObject();
    cJSON_AddStringToObject(json, "id",   c->id);
    cJSON_AddStringToObject(json, "host", c->host);
    cJSON_AddNumberToObject(json, "port", c->port);
    cJSON_AddNumberToObject(json, "cpu_pct",  c->cpu_pct);
    cJSON_AddNumberToObject(json, "mem_pct",  c->mem_pct);
    char *val = cJSON_PrintUnformatted(json);
    cJSON_Delete(json);

    if (val) {
        char key[256];
        snprintf(key, sizeof(key), "%s/containers/%s", g_cfg->etcd.prefix, id_copy);
        etcd_put(key, val, lease_id);
        free(val);
    }

    /* Refresh the lease */
    if (lease_id > 0)
        etcd_lease_keepalive(lease_id);

    return 0;
}

int state_set_draining(const char *container_id)
{
    pthread_rwlock_wrlock(&g_pool.lock);
    int idx = pool_find(container_id);
    if (idx >= 0)
        g_pool.containers[idx].status = CONTAINER_DRAINING;
    pthread_rwlock_unlock(&g_pool.lock);

    if (idx < 0) return -1;

    /* Update etcd key */
    char key[256];
    snprintf(key, sizeof(key), "%s/containers/%s", g_cfg->etcd.prefix, container_id);
    etcd_put(key, "{\"status\":\"draining\"}", 0);
    return 0;
}

int state_remove(const char *container_id)
{
    pthread_rwlock_wrlock(&g_pool.lock);
    int idx = pool_find(container_id);
    if (idx >= 0) {
        /* Shift array */
        if (idx < g_pool.count - 1)
            memmove(&g_pool.containers[idx], &g_pool.containers[idx + 1],
                    sizeof(Container) * (g_pool.count - 1 - idx));
        g_pool.count--;
    }
    pthread_rwlock_unlock(&g_pool.lock);

    if (idx < 0) return -1;

    char key[256];
    snprintf(key, sizeof(key), "%s/containers/%s", g_cfg->etcd.prefix, container_id);
    etcd_delete(key);
    LOG_INFO("Removed container %s", container_id);
    return 0;
}

const ContainerPool *state_pool_acquire(void)
{
    pthread_rwlock_rdlock(&g_pool.lock);
    return &g_pool;
}

void state_pool_release(void)
{
    pthread_rwlock_unlock(&g_pool.lock);
}

int state_is_leader(void)
{
    return g_is_leader;
}

int state_log_scale_event(const char *direction, const char *service_id, int delta)
{
    char key[256];
    snprintf(key, sizeof(key), "%s/events/scale/%ld",
             g_cfg->etcd.prefix, (long)time(NULL));

    cJSON *json = cJSON_CreateObject();
    cJSON_AddStringToObject(json, "direction",  direction);
    cJSON_AddStringToObject(json, "service_id", service_id);
    cJSON_AddNumberToObject(json, "delta",      delta);
    cJSON_AddNumberToObject(json, "timestamp",  (double)time(NULL));
    char *val = cJSON_PrintUnformatted(json);
    cJSON_Delete(json);

    int rc = -1;
    if (val) {
        rc = etcd_put(key, val, 0);
        free(val);
    }
    return rc;
}
