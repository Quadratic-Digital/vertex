/*
 * plugins/azure/aks.c — Azure Kubernetes Service scaler adapter
 *
 * Auth:      OAuth2 client_credentials → Bearer token (same flow as ACI)
 * Delegates: k8s_set_replicas() / k8s_delete_pod() from plugins/common/k8s.h
 *
 * Obtains cluster credentials via the AKS management API, parses the
 * kubeconfig to extract the API server URL and auth token, then hands
 * off to the shared k8s helpers.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "alb.h"
#include "plugin.h"
#include "http.h"
#include "k8s.h"
#include "cJSON.h"

/* ------------------------------------------------------------------ */
/* Config                                                              */
/* ------------------------------------------------------------------ */
static struct {
    char subscription_id[128];
    char resource_group[128];
    char cluster_name[128];
    char namespace[128];
    char deployment[128];
    char tenant_id[128];
    char client_id[128];
    char client_secret[256];
} g_aks;

/* Cached Azure AD bearer token */
static char   g_token[4096];
static time_t g_token_expires = 0;

/* Track whether k8s layer was initialised */
static int g_k8s_ready = 0;

/* ------------------------------------------------------------------ */
/* Azure AD OAuth2 token                                               */
/* ------------------------------------------------------------------ */
static int azure_get_token(void)
{
    time_t now = time(NULL);
    if (g_token[0] && now < g_token_expires - 60) return 0;

    char url[512];
    snprintf(url, sizeof(url),
             "https://login.microsoftonline.com/%s/oauth2/v2.0/token",
             g_aks.tenant_id);

    char body[1024];
    snprintf(body, sizeof(body),
             "grant_type=client_credentials"
             "&client_id=%s"
             "&client_secret=%s"
             "&scope=https%%3A%%2F%%2Fmanagement.azure.com%%2F.default",
             g_aks.client_id, g_aks.client_secret);

    HttpRequest req = {
        .url          = url,
        .method       = "POST",
        .body         = body,
        .content_type = "application/x-www-form-urlencoded",
        .auth_header  = NULL,
        .timeout_sec  = 10
    };

    char *resp = http_do(&req);
    if (!resp) { LOG_ERROR("AKS: token request failed"); return -1; }

    cJSON *root = cJSON_Parse(resp);
    free(resp);
    if (!root) { LOG_ERROR("AKS: token JSON parse error"); return -1; }

    cJSON *tok = cJSON_GetObjectItemCaseSensitive(root, "access_token");
    cJSON *exp = cJSON_GetObjectItemCaseSensitive(root, "expires_in");
    if (!cJSON_IsString(tok) || !tok->valuestring[0]) {
        LOG_ERROR("AKS: no access_token");
        cJSON_Delete(root);
        return -1;
    }

    snprintf(g_token, sizeof(g_token), "Bearer %s", tok->valuestring);
    g_token_expires = now + (cJSON_IsNumber(exp) ? (int)exp->valuedouble : 3600);
    cJSON_Delete(root);
    return 0;
}

/* ------------------------------------------------------------------ */
/* Base64 decode (for kubeconfig extraction)                           */
/* ------------------------------------------------------------------ */
static const unsigned char b64_table[256] = {
    ['A']=0,['B']=1,['C']=2,['D']=3,['E']=4,['F']=5,['G']=6,['H']=7,
    ['I']=8,['J']=9,['K']=10,['L']=11,['M']=12,['N']=13,['O']=14,['P']=15,
    ['Q']=16,['R']=17,['S']=18,['T']=19,['U']=20,['V']=21,['W']=22,['X']=23,
    ['Y']=24,['Z']=25,
    ['a']=26,['b']=27,['c']=28,['d']=29,['e']=30,['f']=31,['g']=32,['h']=33,
    ['i']=34,['j']=35,['k']=36,['l']=37,['m']=38,['n']=39,['o']=40,['p']=41,
    ['q']=42,['r']=43,['s']=44,['t']=45,['u']=46,['v']=47,['w']=48,['x']=49,
    ['y']=50,['z']=51,
    ['0']=52,['1']=53,['2']=54,['3']=55,['4']=56,['5']=57,['6']=58,['7']=59,
    ['8']=60,['9']=61,['+']=62,['/']=63
};

static char *base64_decode(const char *in, size_t *out_len)
{
    size_t ilen = strlen(in);
    size_t olen = ilen / 4 * 3;
    char *out = malloc(olen + 1);
    if (!out) return NULL;

    size_t j = 0;
    for (size_t i = 0; i < ilen; ) {
        uint32_t a = (i < ilen) ? b64_table[(unsigned char)in[i++]] : 0;
        uint32_t b = (i < ilen) ? b64_table[(unsigned char)in[i++]] : 0;
        uint32_t c = (i < ilen) ? b64_table[(unsigned char)in[i++]] : 0;
        uint32_t d = (i < ilen) ? b64_table[(unsigned char)in[i++]] : 0;
        uint32_t triple = (a << 18) | (b << 12) | (c << 6) | d;
        if (j < olen) out[j++] = (triple >> 16) & 0xFF;
        if (j < olen) out[j++] = (triple >>  8) & 0xFF;
        if (j < olen) out[j++] =  triple        & 0xFF;
    }
    if (ilen >= 1 && in[ilen-1] == '=') j--;
    if (ilen >= 2 && in[ilen-2] == '=') j--;
    out[j] = '\0';
    if (out_len) *out_len = j;
    return out;
}

/* ------------------------------------------------------------------ */
/* Fetch AKS credentials and init k8s layer                            */
/* ------------------------------------------------------------------ */
static int aks_ensure_k8s(void)
{
    if (g_k8s_ready) return 0;
    if (azure_get_token() != 0) return -1;

    char url[1024];
    snprintf(url, sizeof(url),
             "https://management.azure.com/subscriptions/%s"
             "/resourceGroups/%s/providers/Microsoft.ContainerService"
             "/managedClusters/%s/listClusterAdminCredential"
             "?api-version=2023-01-01",
             g_aks.subscription_id, g_aks.resource_group, g_aks.cluster_name);

    HttpRequest req = {
        .url          = url,
        .method       = "POST",
        .body         = "",
        .content_type = "application/json",
        .auth_header  = g_token,
        .timeout_sec  = 15
    };

    char *resp = http_do(&req);
    if (!resp) { LOG_ERROR("AKS: credential request failed"); return -1; }

    cJSON *root = cJSON_Parse(resp);
    free(resp);
    if (!root) { LOG_ERROR("AKS: credential JSON parse error"); return -1; }

    cJSON *kubeconfigs = cJSON_GetObjectItemCaseSensitive(root, "kubeconfigs");
    if (!cJSON_IsArray(kubeconfigs) || cJSON_GetArraySize(kubeconfigs) == 0) {
        LOG_ERROR("AKS: empty kubeconfigs array");
        cJSON_Delete(root);
        return -1;
    }
    cJSON *first = cJSON_GetArrayItem(kubeconfigs, 0);
    cJSON *val   = cJSON_GetObjectItemCaseSensitive(first, "value");
    if (!cJSON_IsString(val)) {
        LOG_ERROR("AKS: kubeconfig value not a string");
        cJSON_Delete(root);
        return -1;
    }

    size_t kc_len = 0;
    char *kubeconfig = base64_decode(val->valuestring, &kc_len);
    cJSON_Delete(root);
    if (!kubeconfig) { LOG_ERROR("AKS: base64 decode failed"); return -1; }

    /*
     * Minimal kubeconfig parsing: extract "server:" and "token:" lines.
     * AKS admin kubeconfig uses a predictable format.
     */
    char server[512] = {0};
    char token[4096] = {0};

    const char *s = strstr(kubeconfig, "server:");
    if (s) {
        s += 7;
        while (*s == ' ') s++;
        int i = 0;
        while (*s && *s != '\n' && *s != '\r' && i < (int)sizeof(server)-1)
            server[i++] = *s++;
        server[i] = '\0';
    }

    const char *t = strstr(kubeconfig, "token:");
    if (t) {
        t += 6;
        while (*t == ' ') t++;
        int i = 0;
        while (*t && *t != '\n' && *t != '\r' && i < (int)sizeof(token)-1)
            token[i++] = *t++;
        token[i] = '\0';
    }

    free(kubeconfig);

    if (!server[0] || !token[0]) {
        LOG_ERROR("AKS: could not extract server/token from kubeconfig");
        return -1;
    }

    if (k8s_init(server, token, NULL) != 0) {
        LOG_ERROR("AKS: k8s_init failed");
        return -1;
    }

    g_k8s_ready = 1;
    LOG_INFO("AKS: k8s layer ready (server=%s)", server);
    return 0;
}

/* ------------------------------------------------------------------ */
/* Plugin interface                                                    */
/* ------------------------------------------------------------------ */
static int aks_init(const char *config_json)
{
    memset(&g_aks, 0, sizeof(g_aks));
    strncpy(g_aks.namespace, "default", sizeof(g_aks.namespace) - 1);

    if (!config_json || !config_json[0]) {
        LOG_ERROR("AKS: empty plugin config");
        return -1;
    }

    cJSON *root = cJSON_Parse(config_json);
    if (!root) { LOG_ERROR("AKS: config parse error"); return -1; }

    cJSON *v;
#define LOAD_STR(field, key) do {                                        \
        v = cJSON_GetObjectItemCaseSensitive(root, key);                 \
        if (cJSON_IsString(v) && v->valuestring)                         \
            strncpy(g_aks.field, v->valuestring, sizeof(g_aks.field)-1); \
    } while(0)

    LOAD_STR(subscription_id, "subscription_id");
    LOAD_STR(resource_group,  "resource_group");
    LOAD_STR(cluster_name,    "cluster_name");
    LOAD_STR(namespace,       "namespace");
    LOAD_STR(deployment,      "deployment");
    LOAD_STR(tenant_id,       "tenant_id");
    LOAD_STR(client_id,       "client_id");
    LOAD_STR(client_secret,   "client_secret");
#undef LOAD_STR

    cJSON_Delete(root);

    if (!g_aks.subscription_id[0] || !g_aks.cluster_name[0] ||
        !g_aks.tenant_id[0]       || !g_aks.deployment[0]) {
        LOG_ERROR("AKS: missing required config fields");
        return -1;
    }

    LOG_INFO("AKS plugin init: cluster=%s ns=%s deploy=%s",
             g_aks.cluster_name, g_aks.namespace, g_aks.deployment);
    return 0;
}

static int aks_scale_out(const char *service_id, int count)
{
    (void)service_id;
    if (aks_ensure_k8s() != 0) return -1;

    int current = k8s_get_replicas(g_aks.namespace, g_aks.deployment);
    if (current < 0) {
        LOG_ERROR("AKS: failed to get current replica count");
        return -1;
    }

    int desired = current + count;
    if (k8s_set_replicas(g_aks.namespace, g_aks.deployment, desired) != 0) {
        LOG_ERROR("AKS: failed to scale %s to %d", g_aks.deployment, desired);
        return -1;
    }

    LOG_INFO("AKS: scaled %s from %d to %d", g_aks.deployment, current, desired);
    return 0;
}

static int aks_scale_in(const char *task_id)
{
    if (aks_ensure_k8s() != 0) return -1;

    if (k8s_delete_pod(g_aks.namespace, task_id) != 0) {
        LOG_ERROR("AKS: failed to delete pod %s", task_id);
        return -1;
    }

    LOG_INFO("AKS: deleted pod %s", task_id);
    return 0;
}

static int aks_drain(const char *task_id, int drain_window_sec)
{
    LOG_INFO("AKS: draining %s for %ds", task_id, drain_window_sec);
    sleep((unsigned)drain_window_sec);
    return 0;
}

static void aks_destroy(void)
{
    memset(g_token, 0, sizeof(g_token));
    g_token_expires = 0;
    g_k8s_ready = 0;
    LOG_INFO("AKS plugin destroyed");
}

/* ------------------------------------------------------------------ */
/* Export                                                               */
/* ------------------------------------------------------------------ */
static ScalerPlugin g_plugin = {
    .name      = "azure-aks",
    .init      = aks_init,
    .scale_out = aks_scale_out,
    .scale_in  = aks_scale_in,
    .drain     = aks_drain,
    .destroy   = aks_destroy,
};

ScalerPlugin *alb_plugin_init(void) { return &g_plugin; }
