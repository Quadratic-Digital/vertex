/*
 * plugins/common/k8s.c — Shared Kubernetes API helpers
 *
 * Used by AKS and GKE plugins after they obtain cluster credentials.
 * All calls go through http_do() from plugins/common/http.h.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "alb.h"
#include "k8s.h"
#include "http.h"
#include "cJSON.h"

static char g_api_server[512];
static char g_auth_header[4096];  /* "Bearer <token>" */
static char g_ca_path[512];

int k8s_init(const char *api_server, const char *bearer_token,
             const char *ca_cert_path)
{
    if (!api_server || !bearer_token) {
        LOG_ERROR("k8s_init: missing api_server or bearer_token");
        return -1;
    }

    strncpy(g_api_server, api_server, sizeof(g_api_server) - 1);

    /* Build auth header */
    if (strncmp(bearer_token, "Bearer ", 7) == 0)
        snprintf(g_auth_header, sizeof(g_auth_header), "%s", bearer_token);
    else
        snprintf(g_auth_header, sizeof(g_auth_header), "Bearer %s", bearer_token);

    if (ca_cert_path)
        strncpy(g_ca_path, ca_cert_path, sizeof(g_ca_path) - 1);
    else
        g_ca_path[0] = '\0';

    LOG_INFO("k8s_init: server=%s ca=%s",
             g_api_server, g_ca_path[0] ? g_ca_path : "(none)");
    return 0;
}

/* ------------------------------------------------------------------ */
/* GET deployment → spec.replicas                                      */
/* ------------------------------------------------------------------ */
int k8s_get_replicas(const char *ns, const char *deployment)
{
    char url[1024];
    snprintf(url, sizeof(url),
             "%s/apis/apps/v1/namespaces/%s/deployments/%s",
             g_api_server, ns, deployment);

    HttpRequest req = {
        .url          = url,
        .method       = "GET",
        .body         = NULL,
        .content_type = NULL,
        .auth_header  = g_auth_header,
        .timeout_sec  = 10
    };

    char *resp = http_do(&req);
    if (!resp) {
        LOG_ERROR("k8s: GET deployment %s/%s failed", ns, deployment);
        return -1;
    }

    int status = http_status();
    if (status < 200 || status >= 300) {
        LOG_ERROR("k8s: GET deployment returned %d", status);
        free(resp);
        return -1;
    }

    cJSON *root = cJSON_Parse(resp);
    free(resp);
    if (!root) return -1;

    int replicas = -1;
    cJSON *spec = cJSON_GetObjectItemCaseSensitive(root, "spec");
    if (spec) {
        cJSON *r = cJSON_GetObjectItemCaseSensitive(spec, "replicas");
        if (cJSON_IsNumber(r))
            replicas = (int)r->valuedouble;
    }

    cJSON_Delete(root);
    return replicas;
}

/* ------------------------------------------------------------------ */
/* PATCH /scale with merge-patch+json                                  */
/* ------------------------------------------------------------------ */
int k8s_set_replicas(const char *ns, const char *deployment, int n)
{
    char url[1024];
    snprintf(url, sizeof(url),
             "%s/apis/apps/v1/namespaces/%s/deployments/%s/scale",
             g_api_server, ns, deployment);

    char body[256];
    snprintf(body, sizeof(body),
             "{\"spec\":{\"replicas\":%d}}", n);

    HttpRequest req = {
        .url          = url,
        .method       = "PATCH",
        .body         = body,
        .content_type = "application/merge-patch+json",
        .auth_header  = g_auth_header,
        .timeout_sec  = 10
    };

    char *resp = http_do(&req);
    int status = http_status();
    if (resp) free(resp);

    if (status < 200 || status >= 300) {
        LOG_ERROR("k8s: PATCH scale %s/%s to %d returned %d",
                  ns, deployment, n, status);
        return -1;
    }

    LOG_INFO("k8s: set %s/%s replicas to %d", ns, deployment, n);
    return 0;
}

/* ------------------------------------------------------------------ */
/* DELETE pod with gracePeriodSeconds:30                                */
/* ------------------------------------------------------------------ */
int k8s_delete_pod(const char *ns, const char *pod_name)
{
    char url[1024];
    snprintf(url, sizeof(url),
             "%s/api/v1/namespaces/%s/pods/%s"
             "?gracePeriodSeconds=30",
             g_api_server, ns, pod_name);

    HttpRequest req = {
        .url          = url,
        .method       = "DELETE",
        .body         = NULL,
        .content_type = NULL,
        .auth_header  = g_auth_header,
        .timeout_sec  = 10
    };

    char *resp = http_do(&req);
    int status = http_status();
    if (resp) free(resp);

    if (status < 200 || status >= 300) {
        LOG_ERROR("k8s: DELETE pod %s/%s returned %d", ns, pod_name, status);
        return -1;
    }

    LOG_INFO("k8s: deleted pod %s/%s", ns, pod_name);
    return 0;
}
