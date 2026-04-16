/*
 * core/src/admin.c — Runtime admin REST API
 *
 * Mounted on the metrics port under /admin/*.
 * Allows live drain, force-scale, threshold changes, and route reload.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#include "alb.h"
#include "admin.h"
#include "state.h"
#include "plugin.h"
#include "route_table.h"
#include "cJSON.h"

extern ScalerPlugin *alb_active_plugin(void);

/* Forward decl — in config.c, exposed for live updates */
extern double g_live_scale_threshold;
extern double g_live_scale_in_threshold;
extern const char *g_live_service_id;

/* Admin auth token — set from config by main.c */
static char g_admin_token[256] = {0};

/* Forward declaration */
static void send_json(int fd, int status, const char *status_text,
                      const char *body);

void admin_set_token(const char *token)
{
    if (token)
        strncpy(g_admin_token, token, sizeof(g_admin_token) - 1);
}

static int check_auth(int fd, const char *auth_header)
{
    /* No token configured = auth disabled (dev mode) */
    if (!g_admin_token[0]) return 1;

    if (!auth_header || !auth_header[0]) {
        send_json(fd, 401, "Unauthorized",
                  "{\"error\":\"missing Authorization header\"}");
        return 0;
    }

    /* Expect "Bearer <token>" */
    const char *tok = auth_header;
    if (strncasecmp(tok, "Bearer ", 7) == 0) tok += 7;
    while (*tok == ' ') tok++;

    if (strcmp(tok, g_admin_token) != 0) {
        send_json(fd, 403, "Forbidden",
                  "{\"error\":\"invalid token\"}");
        return 0;
    }

    return 1;
}

static void send_json(int fd, int status, const char *status_text,
                      const char *body)
{
    int body_len = body ? (int)strlen(body) : 0;
    char header[256];
    int hlen = snprintf(header, sizeof(header),
                        "HTTP/1.0 %d %s\r\n"
                        "Content-Type: application/json\r\n"
                        "Content-Length: %d\r\n"
                        "Connection: close\r\n"
                        "\r\n",
                        status, status_text, body_len);
    write(fd, header, (size_t)hlen);
    if (body) write(fd, body, (size_t)body_len);
}

/* ------------------------------------------------------------------ */
/* POST /admin/drain/{container_id}                                    */
/* ------------------------------------------------------------------ */
static void handle_drain(int fd, const char *path)
{
    const char *id = path + strlen("/admin/drain/");
    if (!id[0]) {
        send_json(fd, 400, "Bad Request", "{\"error\":\"missing container_id\"}");
        return;
    }

    if (state_set_draining(id) == 0) {
        LOG_INFO("Admin: drained container %s", id);
        char body[256];
        snprintf(body, sizeof(body), "{\"ok\":true,\"drained\":\"%s\"}", id);
        send_json(fd, 200, "OK", body);
    } else {
        send_json(fd, 404, "Not Found", "{\"error\":\"container not found\"}");
    }
}

/* ------------------------------------------------------------------ */
/* POST /admin/scale/out                                               */
/* ------------------------------------------------------------------ */
static void handle_scale_out(int fd)
{
    ScalerPlugin *plugin = alb_active_plugin();
    if (!plugin) {
        send_json(fd, 503, "Service Unavailable",
                  "{\"error\":\"no scaler plugin loaded\"}");
        return;
    }

    if (plugin->scale_out(g_live_service_id, 1) == 0) {
        state_log_scale_event("out", g_live_service_id, 1);
        LOG_INFO("Admin: forced scale-out");
        send_json(fd, 200, "OK", "{\"ok\":true,\"action\":\"scale_out\"}");
    } else {
        send_json(fd, 500, "Internal Server Error",
                  "{\"error\":\"scale_out failed\"}");
    }
}

/* ------------------------------------------------------------------ */
/* POST /admin/scale/in                                                */
/* ------------------------------------------------------------------ */
static void handle_scale_in(int fd)
{
    ScalerPlugin *plugin = alb_active_plugin();
    if (!plugin) {
        send_json(fd, 503, "Service Unavailable",
                  "{\"error\":\"no scaler plugin loaded\"}");
        return;
    }

    if (plugin->scale_in(g_live_service_id) == 0) {
        state_log_scale_event("in", g_live_service_id, -1);
        LOG_INFO("Admin: forced scale-in");
        send_json(fd, 200, "OK", "{\"ok\":true,\"action\":\"scale_in\"}");
    } else {
        send_json(fd, 500, "Internal Server Error",
                  "{\"error\":\"scale_in failed\"}");
    }
}

/* ------------------------------------------------------------------ */
/* PUT /admin/config/threshold  body: {"scale_threshold":0.8}          */
/* ------------------------------------------------------------------ */
static void handle_config_threshold(int fd, const char *body)
{
    if (!body || !body[0]) {
        send_json(fd, 400, "Bad Request", "{\"error\":\"missing body\"}");
        return;
    }

    cJSON *root = cJSON_Parse(body);
    if (!root) {
        send_json(fd, 400, "Bad Request", "{\"error\":\"invalid json\"}");
        return;
    }

    cJSON *v;
    v = cJSON_GetObjectItemCaseSensitive(root, "scale_threshold");
    if (cJSON_IsNumber(v)) {
        g_live_scale_threshold = v->valuedouble;
        LOG_INFO("Admin: scale_threshold updated to %.2f", g_live_scale_threshold);
    }

    v = cJSON_GetObjectItemCaseSensitive(root, "scale_in_threshold");
    if (cJSON_IsNumber(v)) {
        g_live_scale_in_threshold = v->valuedouble;
        LOG_INFO("Admin: scale_in_threshold updated to %.2f", g_live_scale_in_threshold);
    }

    cJSON_Delete(root);

    char resp[256];
    snprintf(resp, sizeof(resp),
             "{\"ok\":true,\"scale_threshold\":%.2f,\"scale_in_threshold\":%.2f}",
             g_live_scale_threshold, g_live_scale_in_threshold);
    send_json(fd, 200, "OK", resp);
}

/* ------------------------------------------------------------------ */
/* GET /admin/routes                                                   */
/* ------------------------------------------------------------------ */
static void handle_list_routes(int fd)
{
    char *body = rt_export_json(&g_route_table);
    send_json(fd, 200, "OK", body ? body : "[]");
    free(body);
}

/* ------------------------------------------------------------------ */
/* POST /admin/routes — add a route                                    */
/*   Body: { "host":"*", "path_prefix":"/api", "service":"api", ...}   */
/* ------------------------------------------------------------------ */
static void handle_add_route(int fd, const char *body)
{
    if (!body || !body[0]) {
        send_json(fd, 400, "Bad Request", "{\"error\":\"missing body\"}");
        return;
    }
    cJSON *root = cJSON_Parse(body);
    if (!root) {
        send_json(fd, 400, "Bad Request", "{\"error\":\"invalid json\"}");
        return;
    }

    Route r;
    memset(&r, 0, sizeof(r));

    cJSON *v;
    v = cJSON_GetObjectItemCaseSensitive(root, "host");
    strncpy(r.host, cJSON_IsString(v) ? v->valuestring : "*", RT_MAX_HOST_LEN - 1);

    v = cJSON_GetObjectItemCaseSensitive(root, "path_prefix");
    strncpy(r.path_prefix, cJSON_IsString(v) ? v->valuestring : "/", RT_MAX_PATH_LEN - 1);

    v = cJSON_GetObjectItemCaseSensitive(root, "service");
    if (!cJSON_IsString(v) || !v->valuestring[0]) {
        cJSON_Delete(root);
        send_json(fd, 400, "Bad Request", "{\"error\":\"missing service\"}");
        return;
    }
    strncpy(r.service, v->valuestring, RT_MAX_SVC_LEN - 1);

    v = cJSON_GetObjectItemCaseSensitive(root, "strip_prefix");
    r.strip_prefix = cJSON_IsTrue(v) ? 1 : 0;

    v = cJSON_GetObjectItemCaseSensitive(root, "sticky");
    r.sticky = cJSON_IsTrue(v) ? 1 : 0;

    v = cJSON_GetObjectItemCaseSensitive(root, "sticky_cookie");
    strncpy(r.sticky_cookie,
            cJSON_IsString(v) ? v->valuestring : "_alb_sticky",
            sizeof(r.sticky_cookie) - 1);

    v = cJSON_GetObjectItemCaseSensitive(root, "sticky_ttl_sec");
    r.sticky_ttl_sec = cJSON_IsNumber(v) ? (int)v->valuedouble : 3600;

    cJSON_Delete(root);

    if (rt_add(&g_route_table, &r) == 0) {
        char resp[256];
        snprintf(resp, sizeof(resp),
                 "{\"ok\":true,\"route\":\"%s %s → %s\"}",
                 r.host, r.path_prefix, r.service);
        send_json(fd, 201, "Created", resp);
    } else {
        send_json(fd, 409, "Conflict",
                  "{\"error\":\"route already exists or table full\"}");
    }
}

/* ------------------------------------------------------------------ */
/* DELETE /admin/routes — remove a route                               */
/*   Body: { "host":"*", "path_prefix":"/api" }                        */
/* ------------------------------------------------------------------ */
static void handle_remove_route(int fd, const char *body)
{
    if (!body || !body[0]) {
        send_json(fd, 400, "Bad Request", "{\"error\":\"missing body\"}");
        return;
    }
    cJSON *root = cJSON_Parse(body);
    if (!root) {
        send_json(fd, 400, "Bad Request", "{\"error\":\"invalid json\"}");
        return;
    }

    cJSON *h = cJSON_GetObjectItemCaseSensitive(root, "host");
    cJSON *p = cJSON_GetObjectItemCaseSensitive(root, "path_prefix");
    const char *host = cJSON_IsString(h) ? h->valuestring : "*";
    const char *prefix = cJSON_IsString(p) ? p->valuestring : "/";

    cJSON_Delete(root);

    if (rt_remove(&g_route_table, host, prefix) == 0) {
        send_json(fd, 200, "OK", "{\"ok\":true}");
    } else {
        send_json(fd, 404, "Not Found", "{\"error\":\"route not found\"}");
    }
}

/* ------------------------------------------------------------------ */
/* PUT /admin/routes — update a route                                  */
/*   Body: full route JSON (matched by host + path_prefix)             */
/* ------------------------------------------------------------------ */
static void handle_update_route(int fd, const char *body)
{
    if (!body || !body[0]) {
        send_json(fd, 400, "Bad Request", "{\"error\":\"missing body\"}");
        return;
    }
    cJSON *root = cJSON_Parse(body);
    if (!root) {
        send_json(fd, 400, "Bad Request", "{\"error\":\"invalid json\"}");
        return;
    }

    Route r;
    memset(&r, 0, sizeof(r));

    cJSON *v;
    v = cJSON_GetObjectItemCaseSensitive(root, "host");
    strncpy(r.host, cJSON_IsString(v) ? v->valuestring : "*", RT_MAX_HOST_LEN - 1);

    v = cJSON_GetObjectItemCaseSensitive(root, "path_prefix");
    strncpy(r.path_prefix, cJSON_IsString(v) ? v->valuestring : "/", RT_MAX_PATH_LEN - 1);

    v = cJSON_GetObjectItemCaseSensitive(root, "service");
    strncpy(r.service, cJSON_IsString(v) ? v->valuestring : "default", RT_MAX_SVC_LEN - 1);

    v = cJSON_GetObjectItemCaseSensitive(root, "strip_prefix");
    r.strip_prefix = cJSON_IsTrue(v) ? 1 : 0;

    v = cJSON_GetObjectItemCaseSensitive(root, "sticky");
    r.sticky = cJSON_IsTrue(v) ? 1 : 0;

    v = cJSON_GetObjectItemCaseSensitive(root, "sticky_cookie");
    strncpy(r.sticky_cookie,
            cJSON_IsString(v) ? v->valuestring : "_alb_sticky",
            sizeof(r.sticky_cookie) - 1);

    v = cJSON_GetObjectItemCaseSensitive(root, "sticky_ttl_sec");
    r.sticky_ttl_sec = cJSON_IsNumber(v) ? (int)v->valuedouble : 3600;

    cJSON_Delete(root);

    if (rt_update(&g_route_table, &r) == 0) {
        send_json(fd, 200, "OK", "{\"ok\":true}");
    } else {
        send_json(fd, 404, "Not Found", "{\"error\":\"route not found\"}");
    }
}

/* ------------------------------------------------------------------ */
/* Router                                                              */
/* ------------------------------------------------------------------ */
int admin_handle(int fd, const char *method, const char *path,
                 const char *body, const char *auth_header)
{
    if (strncmp(path, "/admin/", 7) != 0)
        return 0;  /* not an admin path */

    /* Auth gate — all admin endpoints require valid token */
    if (!check_auth(fd, auth_header))
        return 1;  /* handled (sent 401/403) */

    if (strcmp(method, "POST") == 0 && strncmp(path, "/admin/drain/", 13) == 0) {
        handle_drain(fd, path);
    } else if (strcmp(method, "POST") == 0 && strcmp(path, "/admin/scale/out") == 0) {
        handle_scale_out(fd);
    } else if (strcmp(method, "POST") == 0 && strcmp(path, "/admin/scale/in") == 0) {
        handle_scale_in(fd);
    } else if (strcmp(method, "PUT") == 0 && strcmp(path, "/admin/config/threshold") == 0) {
        handle_config_threshold(fd, body);
    } else if (strcmp(method, "GET") == 0 && strcmp(path, "/admin/routes") == 0) {
        handle_list_routes(fd);
    } else if (strcmp(method, "POST") == 0 && strcmp(path, "/admin/routes") == 0) {
        handle_add_route(fd, body);
    } else if (strcmp(method, "DELETE") == 0 && strcmp(path, "/admin/routes") == 0) {
        handle_remove_route(fd, body);
    } else if (strcmp(method, "PUT") == 0 && strcmp(path, "/admin/routes") == 0) {
        handle_update_route(fd, body);
    } else {
        send_json(fd, 404, "Not Found", "{\"error\":\"unknown admin endpoint\"}");
    }

    return 1;  /* handled */
}
