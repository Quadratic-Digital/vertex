/*
 * plugins/gcp/gke.c — GCP Google Kubernetes Engine scaler adapter
 *
 * Auth:      Service account JWT (RS256 via OpenSSL) → access token
 * Delegates: k8s_set_replicas() / k8s_delete_pod() from plugins/common/k8s.h
 *
 * Obtains the cluster endpoint and CA cert via the GKE API, then
 * initialises the shared k8s layer.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/bio.h>
#include <openssl/buffer.h>

#include "alb.h"
#include "plugin.h"
#include "http.h"
#include "k8s.h"
#include "cJSON.h"

/* ------------------------------------------------------------------ */
/* Config                                                              */
/* ------------------------------------------------------------------ */
static struct {
    char project_id[128];
    char zone[64];
    char cluster_name[128];
    char namespace[128];
    char deployment[128];
    char client_email[256];
    char token_uri[256];
    char *private_key;   /* heap-allocated PEM */
} g_gke;

static char   g_token[4096];
static time_t g_token_expires = 0;
static int    g_k8s_ready = 0;

/* Temporary file for cluster CA cert */
static char g_ca_path[256] = {0};

/* ------------------------------------------------------------------ */
/* Base64url encode (URL-safe, no padding)                             */
/* ------------------------------------------------------------------ */
static char *base64url_encode(const unsigned char *data, size_t len)
{
    static const char tbl[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t olen = 4 * ((len + 2) / 3) + 1;
    char *out = malloc(olen);
    if (!out) return NULL;

    size_t j = 0;
    for (size_t i = 0; i < len; ) {
        uint32_t a = (i < len) ? data[i++] : 0;
        uint32_t b = (i < len) ? data[i++] : 0;
        uint32_t c = (i < len) ? data[i++] : 0;
        uint32_t triple = (a << 16) | (b << 8) | c;
        out[j++] = tbl[(triple >> 18) & 0x3F];
        out[j++] = tbl[(triple >> 12) & 0x3F];
        out[j++] = tbl[(triple >>  6) & 0x3F];
        out[j++] = tbl[ triple        & 0x3F];
    }
    size_t pad = (3 - len % 3) % 3;
    j -= pad;
    out[j] = '\0';
    for (size_t i = 0; i < j; i++) {
        if (out[i] == '+') out[i] = '-';
        else if (out[i] == '/') out[i] = '_';
    }
    return out;
}

/* ------------------------------------------------------------------ */
/* RS256 JWT signing                                                   */
/* ------------------------------------------------------------------ */
static char *sign_jwt(const char *header_payload, const char *pem_key)
{
    BIO *bio = BIO_new_mem_buf(pem_key, -1);
    if (!bio) return NULL;

    EVP_PKEY *key = PEM_read_bio_PrivateKey(bio, NULL, NULL, NULL);
    BIO_free(bio);
    if (!key) { LOG_ERROR("GKE: PEM parse failed"); return NULL; }

    EVP_MD_CTX *ctx = EVP_MD_CTX_new();
    unsigned char *sig = NULL;
    size_t sig_len = 0;
    int ok = 0;

    if (ctx &&
        EVP_DigestSignInit(ctx, NULL, EVP_sha256(), NULL, key) == 1 &&
        EVP_DigestSignUpdate(ctx, header_payload, strlen(header_payload)) == 1 &&
        EVP_DigestSignFinal(ctx, NULL, &sig_len) == 1) {
        sig = malloc(sig_len);
        if (sig && EVP_DigestSignFinal(ctx, sig, &sig_len) == 1)
            ok = 1;
    }

    EVP_MD_CTX_free(ctx);
    EVP_PKEY_free(key);

    if (!ok) { free(sig); return NULL; }

    char *encoded = base64url_encode(sig, sig_len);
    free(sig);
    return encoded;
}

/* ------------------------------------------------------------------ */
/* GCP access token via service account JWT                            */
/* ------------------------------------------------------------------ */
static int gcp_get_token(void)
{
    time_t now = time(NULL);
    if (g_token[0] && now < g_token_expires - 60) return 0;

    const char *hdr = "{\"alg\":\"RS256\",\"typ\":\"JWT\"}";
    char *hdr_b64 = base64url_encode((const unsigned char *)hdr, strlen(hdr));
    if (!hdr_b64) return -1;

    char claims[1024];
    snprintf(claims, sizeof(claims),
             "{\"iss\":\"%s\","
             "\"scope\":\"https://www.googleapis.com/auth/cloud-platform\","
             "\"aud\":\"%s\","
             "\"iat\":%ld,\"exp\":%ld}",
             g_gke.client_email, g_gke.token_uri, (long)now, (long)(now + 3600));

    char *claims_b64 = base64url_encode((const unsigned char *)claims, strlen(claims));
    if (!claims_b64) { free(hdr_b64); return -1; }

    size_t hp_len = strlen(hdr_b64) + 1 + strlen(claims_b64) + 1;
    char *hp = malloc(hp_len);
    snprintf(hp, hp_len, "%s.%s", hdr_b64, claims_b64);
    free(hdr_b64);
    free(claims_b64);

    char *signature = sign_jwt(hp, g_gke.private_key);
    if (!signature) { free(hp); return -1; }

    size_t jwt_len = strlen(hp) + 1 + strlen(signature) + 1;
    char *jwt = malloc(jwt_len);
    snprintf(jwt, jwt_len, "%s.%s", hp, signature);
    free(hp);
    free(signature);

    char body[8192];
    snprintf(body, sizeof(body),
             "grant_type=urn%%3Aietf%%3Aparams%%3Aoauth%%3Agrant-type%%3Ajwt-bearer"
             "&assertion=%s", jwt);
    free(jwt);

    HttpRequest req = {
        .url          = g_gke.token_uri,
        .method       = "POST",
        .body         = body,
        .content_type = "application/x-www-form-urlencoded",
        .auth_header  = NULL,
        .timeout_sec  = 10
    };

    char *resp = http_do(&req);
    if (!resp) { LOG_ERROR("GKE: token exchange failed"); return -1; }

    cJSON *root = cJSON_Parse(resp);
    free(resp);
    if (!root) return -1;

    cJSON *tok = cJSON_GetObjectItemCaseSensitive(root, "access_token");
    cJSON *exp = cJSON_GetObjectItemCaseSensitive(root, "expires_in");
    if (!cJSON_IsString(tok)) { cJSON_Delete(root); return -1; }

    snprintf(g_token, sizeof(g_token), "Bearer %s", tok->valuestring);
    g_token_expires = now + (cJSON_IsNumber(exp) ? (int)exp->valuedouble : 3600);
    cJSON_Delete(root);
    return 0;
}

/* ------------------------------------------------------------------ */
/* Load service account JSON                                           */
/* ------------------------------------------------------------------ */
static int load_service_account(const char *path_or_json)
{
    cJSON *root = cJSON_Parse(path_or_json);
    if (!root) {
        FILE *f = fopen(path_or_json, "r");
        if (!f) { LOG_ERROR("GKE: cannot open SA: %s", path_or_json); return -1; }
        fseek(f, 0, SEEK_END); long sz = ftell(f); rewind(f);
        char *buf = malloc(sz + 1);
        if (!buf) { fclose(f); return -1; }
        fread(buf, 1, sz, f); buf[sz] = '\0'; fclose(f);
        root = cJSON_Parse(buf); free(buf);
    }
    if (!root) return -1;

    cJSON *ce = cJSON_GetObjectItemCaseSensitive(root, "client_email");
    cJSON *pk = cJSON_GetObjectItemCaseSensitive(root, "private_key");
    cJSON *tu = cJSON_GetObjectItemCaseSensitive(root, "token_uri");

    if (!cJSON_IsString(ce) || !cJSON_IsString(pk)) {
        cJSON_Delete(root);
        return -1;
    }

    strncpy(g_gke.client_email, ce->valuestring, sizeof(g_gke.client_email) - 1);
    g_gke.private_key = strdup(pk->valuestring);
    if (cJSON_IsString(tu) && tu->valuestring[0])
        strncpy(g_gke.token_uri, tu->valuestring, sizeof(g_gke.token_uri) - 1);
    else
        strncpy(g_gke.token_uri, "https://oauth2.googleapis.com/token",
                sizeof(g_gke.token_uri) - 1);

    cJSON_Delete(root);
    return 0;
}

/* ------------------------------------------------------------------ */
/* Base64 standard decode (for cluster CA cert, using OpenSSL BIO)     */
/* ------------------------------------------------------------------ */
static unsigned char *b64_decode(const char *in, size_t *out_len)
{
    BIO *b64 = BIO_new(BIO_f_base64());
    BIO *bmem = BIO_new_mem_buf(in, -1);
    bmem = BIO_push(b64, bmem);
    BIO_set_flags(bmem, BIO_FLAGS_BASE64_NO_NL);

    size_t ilen = strlen(in);
    unsigned char *buf = malloc(ilen);
    int len = BIO_read(bmem, buf, (int)ilen);
    BIO_free_all(bmem);

    if (len < 0) { free(buf); return NULL; }
    *out_len = (size_t)len;
    return buf;
}

/* ------------------------------------------------------------------ */
/* Fetch GKE cluster endpoint + CA, init k8s layer                     */
/* ------------------------------------------------------------------ */
static int gke_ensure_k8s(void)
{
    if (g_k8s_ready) return 0;
    if (gcp_get_token() != 0) return -1;

    char url[512];
    snprintf(url, sizeof(url),
             "https://container.googleapis.com/v1/projects/%s/zones/%s/clusters/%s",
             g_gke.project_id, g_gke.zone, g_gke.cluster_name);

    HttpRequest req = {
        .url          = url,
        .method       = "GET",
        .body         = NULL,
        .content_type = NULL,
        .auth_header  = g_token,
        .timeout_sec  = 15
    };

    char *resp = http_do(&req);
    if (!resp) { LOG_ERROR("GKE: cluster info request failed"); return -1; }

    cJSON *root = cJSON_Parse(resp);
    free(resp);
    if (!root) { LOG_ERROR("GKE: cluster JSON parse error"); return -1; }

    cJSON *ep = cJSON_GetObjectItemCaseSensitive(root, "endpoint");
    cJSON *ma = cJSON_GetObjectItemCaseSensitive(root, "masterAuth");
    cJSON *ca = ma ? cJSON_GetObjectItemCaseSensitive(ma, "clusterCaCertificate") : NULL;

    if (!cJSON_IsString(ep)) {
        LOG_ERROR("GKE: no endpoint in cluster response");
        cJSON_Delete(root);
        return -1;
    }

    char api_server[512];
    snprintf(api_server, sizeof(api_server), "https://%s", ep->valuestring);

    /* Write CA cert to temp file if available */
    const char *ca_path = NULL;
    if (cJSON_IsString(ca) && ca->valuestring[0]) {
        size_t ca_len = 0;
        unsigned char *ca_der = b64_decode(ca->valuestring, &ca_len);
        if (ca_der) {
            snprintf(g_ca_path, sizeof(g_ca_path), "/tmp/gke-ca-%d.pem", (int)getpid());
            FILE *f = fopen(g_ca_path, "w");
            if (f) {
                fprintf(f, "-----BEGIN CERTIFICATE-----\n");
                BIO *b64 = BIO_new(BIO_f_base64());
                BIO *bmem = BIO_new(BIO_s_mem());
                BIO_push(b64, bmem);
                BIO_write(b64, ca_der, (int)ca_len);
                BIO_flush(b64);
                BUF_MEM *bptr;
                BIO_get_mem_ptr(b64, &bptr);
                fwrite(bptr->data, 1, bptr->length, f);
                BIO_free_all(b64);
                fprintf(f, "-----END CERTIFICATE-----\n");
                fclose(f);
                ca_path = g_ca_path;
            }
            free(ca_der);
        }
    }

    cJSON_Delete(root);

    /* Extract the raw access token (strip "Bearer " prefix) for k8s_init */
    const char *bearer = g_token;
    if (strncmp(bearer, "Bearer ", 7) == 0) bearer += 7;

    if (k8s_init(api_server, bearer, ca_path) != 0) {
        LOG_ERROR("GKE: k8s_init failed");
        return -1;
    }

    g_k8s_ready = 1;
    LOG_INFO("GKE: k8s layer ready (server=%s)", api_server);
    return 0;
}

/* ------------------------------------------------------------------ */
/* Plugin interface                                                    */
/* ------------------------------------------------------------------ */
static int gke_init(const char *config_json)
{
    memset(&g_gke, 0, sizeof(g_gke));
    strncpy(g_gke.namespace, "default", sizeof(g_gke.namespace) - 1);

    if (!config_json || !config_json[0]) {
        LOG_ERROR("GKE: empty plugin config"); return -1;
    }

    cJSON *root = cJSON_Parse(config_json);
    if (!root) { LOG_ERROR("GKE: config parse error"); return -1; }

    cJSON *v;
#define LS(field, key) do {                                              \
        v = cJSON_GetObjectItemCaseSensitive(root, key);                 \
        if (cJSON_IsString(v) && v->valuestring)                         \
            strncpy(g_gke.field, v->valuestring, sizeof(g_gke.field)-1); \
    } while(0)

    LS(project_id,    "project_id");
    LS(zone,          "zone");
    LS(cluster_name,  "cluster_name");
    LS(namespace,     "namespace");
    LS(deployment,    "deployment");
#undef LS

    v = cJSON_GetObjectItemCaseSensitive(root, "service_account_json");
    if (cJSON_IsString(v) && v->valuestring[0]) {
        if (load_service_account(v->valuestring) != 0) {
            cJSON_Delete(root);
            return -1;
        }
    }

    cJSON_Delete(root);

    if (!g_gke.project_id[0] || !g_gke.cluster_name[0] || !g_gke.deployment[0]) {
        LOG_ERROR("GKE: missing required config fields");
        return -1;
    }

    LOG_INFO("GKE plugin init: proj=%s zone=%s cluster=%s deploy=%s",
             g_gke.project_id, g_gke.zone, g_gke.cluster_name, g_gke.deployment);
    return 0;
}

static int gke_scale_out(const char *service_id, int count)
{
    (void)service_id;
    if (gke_ensure_k8s() != 0) return -1;

    int current = k8s_get_replicas(g_gke.namespace, g_gke.deployment);
    if (current < 0) { LOG_ERROR("GKE: get replicas failed"); return -1; }

    int desired = current + count;
    if (k8s_set_replicas(g_gke.namespace, g_gke.deployment, desired) != 0) {
        LOG_ERROR("GKE: set replicas failed"); return -1;
    }

    LOG_INFO("GKE: scaled %s from %d to %d", g_gke.deployment, current, desired);
    return 0;
}

static int gke_scale_in(const char *task_id)
{
    if (gke_ensure_k8s() != 0) return -1;

    if (k8s_delete_pod(g_gke.namespace, task_id) != 0) {
        LOG_ERROR("GKE: delete pod %s failed", task_id);
        return -1;
    }

    LOG_INFO("GKE: deleted pod %s", task_id);
    return 0;
}

static int gke_drain(const char *task_id, int drain_window_sec)
{
    LOG_INFO("GKE: draining %s for %ds", task_id, drain_window_sec);
    sleep((unsigned)drain_window_sec);
    return 0;
}

static void gke_destroy(void)
{
    free(g_gke.private_key);
    g_gke.private_key = NULL;
    memset(g_token, 0, sizeof(g_token));
    g_token_expires = 0;
    g_k8s_ready = 0;
    if (g_ca_path[0]) { unlink(g_ca_path); g_ca_path[0] = '\0'; }
    LOG_INFO("GKE plugin destroyed");
}

/* ------------------------------------------------------------------ */
/* Export                                                               */
/* ------------------------------------------------------------------ */
static ScalerPlugin g_plugin = {
    .name      = "gcp-gke",
    .init      = gke_init,
    .scale_out = gke_scale_out,
    .scale_in  = gke_scale_in,
    .drain     = gke_drain,
    .destroy   = gke_destroy,
};

ScalerPlugin *alb_plugin_init(void) { return &g_plugin; }
