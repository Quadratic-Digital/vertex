/*
 * plugins/azure/aci.c — Azure Container Instances scaler adapter
 *
 * Auth:      OAuth2 client_credentials → Bearer token
 * scale_out: PUT a new container group
 * scale_in:  DELETE the container group
 * drain:     sleep(drain_window_sec)
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "alb.h"
#include "plugin.h"
#include "http.h"
#include "cJSON.h"

/* ------------------------------------------------------------------ */
/* Config parsed from plugin_config JSON                               */
/* ------------------------------------------------------------------ */
static struct {
    char subscription_id[128];
    char resource_group[128];
    char location[64];
    char tenant_id[128];
    char client_id[128];
    char client_secret[256];
    char container_image[512];
    double cpu;
    double memory_gb;
} g_aci;

/* Cached OAuth2 bearer token + expiry */
static char   g_token[4096];
static time_t g_token_expires = 0;

/* ------------------------------------------------------------------ */
/* Azure AD OAuth2 token                                               */
/* ------------------------------------------------------------------ */
static int azure_get_token(void)
{
    time_t now = time(NULL);
    if (g_token[0] && now < g_token_expires - 60)
        return 0;  /* still valid */

    char url[512];
    snprintf(url, sizeof(url),
             "https://login.microsoftonline.com/%s/oauth2/v2.0/token",
             g_aci.tenant_id);

    char body[1024];
    snprintf(body, sizeof(body),
             "grant_type=client_credentials"
             "&client_id=%s"
             "&client_secret=%s"
             "&scope=https%%3A%%2F%%2Fmanagement.azure.com%%2F.default",
             g_aci.client_id, g_aci.client_secret);

    HttpRequest req = {
        .url          = url,
        .method       = "POST",
        .body         = body,
        .content_type = "application/x-www-form-urlencoded",
        .auth_header  = NULL,
        .timeout_sec  = 10
    };

    char *resp = http_do(&req);
    if (!resp) {
        LOG_ERROR("ACI: token request failed");
        return -1;
    }

    cJSON *root = cJSON_Parse(resp);
    free(resp);
    if (!root) { LOG_ERROR("ACI: token JSON parse error"); return -1; }

    cJSON *tok = cJSON_GetObjectItemCaseSensitive(root, "access_token");
    cJSON *exp = cJSON_GetObjectItemCaseSensitive(root, "expires_in");
    if (!cJSON_IsString(tok) || !tok->valuestring[0]) {
        LOG_ERROR("ACI: no access_token in response");
        cJSON_Delete(root);
        return -1;
    }

    snprintf(g_token, sizeof(g_token), "Bearer %s", tok->valuestring);
    g_token_expires = now + (cJSON_IsNumber(exp) ? (int)exp->valuedouble : 3600);
    cJSON_Delete(root);
    LOG_INFO("ACI: acquired token (expires in %lds)", (long)(g_token_expires - now));
    return 0;
}

/* ------------------------------------------------------------------ */
/* Plugin interface                                                    */
/* ------------------------------------------------------------------ */
static int aci_init(const char *config_json)
{
    memset(&g_aci, 0, sizeof(g_aci));
    g_aci.cpu       = 1.0;
    g_aci.memory_gb = 1.5;

    if (!config_json || !config_json[0]) {
        LOG_ERROR("ACI: empty plugin config");
        return -1;
    }

    cJSON *root = cJSON_Parse(config_json);
    if (!root) { LOG_ERROR("ACI: config parse error"); return -1; }

    cJSON *v;
#define LOAD_STR(field, key) do {                                        \
        v = cJSON_GetObjectItemCaseSensitive(root, key);                 \
        if (cJSON_IsString(v) && v->valuestring)                         \
            strncpy(g_aci.field, v->valuestring, sizeof(g_aci.field)-1); \
    } while(0)

    LOAD_STR(subscription_id, "subscription_id");
    LOAD_STR(resource_group,  "resource_group");
    LOAD_STR(location,        "location");
    LOAD_STR(tenant_id,       "tenant_id");
    LOAD_STR(client_id,       "client_id");
    LOAD_STR(client_secret,   "client_secret");
    LOAD_STR(container_image, "container_image");
#undef LOAD_STR

    v = cJSON_GetObjectItemCaseSensitive(root, "cpu");
    if (cJSON_IsNumber(v)) g_aci.cpu = v->valuedouble;
    v = cJSON_GetObjectItemCaseSensitive(root, "memory_gb");
    if (cJSON_IsNumber(v)) g_aci.memory_gb = v->valuedouble;

    cJSON_Delete(root);

    if (!g_aci.subscription_id[0] || !g_aci.resource_group[0] ||
        !g_aci.tenant_id[0]       || !g_aci.client_id[0]) {
        LOG_ERROR("ACI: missing required config fields");
        return -1;
    }

    LOG_INFO("ACI plugin init: sub=%s rg=%s location=%s",
             g_aci.subscription_id, g_aci.resource_group, g_aci.location);
    return 0;
}

static int aci_scale_out(const char *service_id, int count)
{
    if (azure_get_token() != 0) return -1;

    for (int i = 0; i < count; i++) {
        char name[256];
        snprintf(name, sizeof(name), "alb-%s-%ld-%d",
                 service_id, (long)time(NULL), i);

        /* Build container group JSON */
        cJSON *root = cJSON_CreateObject();
        cJSON_AddStringToObject(root, "location", g_aci.location);

        cJSON *props = cJSON_AddObjectToObject(root, "properties");
        cJSON *containers = cJSON_AddArrayToObject(props, "containers");

        cJSON *c = cJSON_CreateObject();
        cJSON_AddStringToObject(c, "name", name);
        cJSON *cprops = cJSON_AddObjectToObject(c, "properties");
        cJSON_AddStringToObject(cprops, "image", g_aci.container_image);

        cJSON *resources = cJSON_AddObjectToObject(cprops, "resources");
        cJSON *requests  = cJSON_AddObjectToObject(resources, "requests");
        cJSON_AddNumberToObject(requests, "cpu",        g_aci.cpu);
        cJSON_AddNumberToObject(requests, "memoryInGB", g_aci.memory_gb);

        cJSON *ports = cJSON_AddArrayToObject(cprops, "ports");
        cJSON *port  = cJSON_CreateObject();
        cJSON_AddNumberToObject(port, "port", 8080);
        cJSON_AddItemToArray(ports, port);

        cJSON_AddItemToArray(containers, c);
        cJSON_AddStringToObject(props, "osType", "Linux");
        cJSON_AddStringToObject(props, "restartPolicy", "Always");

        char *body = cJSON_PrintUnformatted(root);
        cJSON_Delete(root);
        if (!body) { LOG_ERROR("ACI: JSON alloc failed"); return -1; }

        char url[1024];
        snprintf(url, sizeof(url),
                 "https://management.azure.com/subscriptions/%s"
                 "/resourceGroups/%s/providers/Microsoft.ContainerInstance"
                 "/containerGroups/%s?api-version=2023-05-01",
                 g_aci.subscription_id, g_aci.resource_group, name);

        HttpRequest req = {
            .url          = url,
            .method       = "PUT",
            .body         = body,
            .content_type = "application/json",
            .auth_header  = g_token,
            .timeout_sec  = 30
        };

        char *resp = http_do(&req);
        free(body);
        int status = http_status();
        if (resp) free(resp);

        if (status < 200 || status >= 300) {
            LOG_ERROR("ACI: scale_out PUT returned %d for %s", status, name);
            return -1;
        }
        LOG_INFO("ACI: created container group %s", name);
    }
    return 0;
}

static int aci_scale_in(const char *task_id)
{
    if (azure_get_token() != 0) return -1;

    char url[1024];
    snprintf(url, sizeof(url),
             "https://management.azure.com/subscriptions/%s"
             "/resourceGroups/%s/providers/Microsoft.ContainerInstance"
             "/containerGroups/%s?api-version=2023-05-01",
             g_aci.subscription_id, g_aci.resource_group, task_id);

    HttpRequest req = {
        .url          = url,
        .method       = "DELETE",
        .body         = NULL,
        .content_type = NULL,
        .auth_header  = g_token,
        .timeout_sec  = 30
    };

    char *resp = http_do(&req);
    int status = http_status();
    if (resp) free(resp);

    if (status >= 200 && status < 300) {
        LOG_INFO("ACI: deleted container group %s", task_id);
        return 0;
    }
    LOG_ERROR("ACI: scale_in DELETE returned %d for %s", status, task_id);
    return -1;
}

static int aci_drain(const char *task_id, int drain_window_sec)
{
    LOG_INFO("ACI: draining %s for %ds", task_id, drain_window_sec);
    sleep((unsigned)drain_window_sec);
    return 0;
}

static void aci_destroy(void)
{
    memset(g_token, 0, sizeof(g_token));
    g_token_expires = 0;
    LOG_INFO("ACI plugin destroyed");
}

/* ------------------------------------------------------------------ */
/* Export                                                               */
/* ------------------------------------------------------------------ */
static ScalerPlugin g_plugin = {
    .name      = "azure-aci",
    .init      = aci_init,
    .scale_out = aci_scale_out,
    .scale_in  = aci_scale_in,
    .drain     = aci_drain,
    .destroy   = aci_destroy,
};

ScalerPlugin *alb_plugin_init(void) { return &g_plugin; }
