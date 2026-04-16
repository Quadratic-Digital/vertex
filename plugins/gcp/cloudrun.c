/*
 * plugins/gcp/cloudrun.c — GCP Cloud Run scaler adapter
 *
 * Auth:      Service account JWT (RS256 via OpenSSL) → access token
 * scale_out: PATCH service with increased maxInstanceCount
 * scale_in:  PATCH service with decreased maxInstanceCount
 * drain:     sleep(drain_window_sec)
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/err.h>

#include "alb.h"
#include "plugin.h"
#include "http.h"
#include "cJSON.h"

/* ------------------------------------------------------------------ */
/* Config                                                              */
/* ------------------------------------------------------------------ */
static struct {
    char project_id[128];
    char region[64];
    char service_name[256];
    char client_email[256];
    char token_uri[256];
    char *private_key;          /* heap-allocated PEM string */
} g_cr;

/* Cached access token */
static char   g_token[4096];
static time_t g_token_expires = 0;

/* ------------------------------------------------------------------ */
/* Base64url encode (no padding, URL-safe alphabet)                    */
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
    /* Remove padding, convert to URL-safe */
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
/* RS256 JWT signing (OpenSSL EVP)                                     */
/* ------------------------------------------------------------------ */
static char *sign_jwt(const char *header_payload, const char *pem_key)
{
    BIO *bio = BIO_new_mem_buf(pem_key, -1);
    if (!bio) { LOG_ERROR("CloudRun: BIO_new_mem_buf failed"); return NULL; }

    EVP_PKEY *key = PEM_read_bio_PrivateKey(bio, NULL, NULL, NULL);
    BIO_free(bio);
    if (!key) {
        LOG_ERROR("CloudRun: PEM_read_bio_PrivateKey failed");
        return NULL;
    }

    EVP_MD_CTX *ctx = EVP_MD_CTX_new();
    if (!ctx) { EVP_PKEY_free(key); return NULL; }

    unsigned char *sig = NULL;
    size_t sig_len = 0;
    int ok = 0;

    if (EVP_DigestSignInit(ctx, NULL, EVP_sha256(), NULL, key) == 1 &&
        EVP_DigestSignUpdate(ctx, header_payload, strlen(header_payload)) == 1 &&
        EVP_DigestSignFinal(ctx, NULL, &sig_len) == 1) {

        sig = malloc(sig_len);
        if (sig && EVP_DigestSignFinal(ctx, sig, &sig_len) == 1)
            ok = 1;
    }

    EVP_MD_CTX_free(ctx);
    EVP_PKEY_free(key);

    if (!ok) {
        free(sig);
        LOG_ERROR("CloudRun: RS256 sign failed");
        return NULL;
    }

    char *encoded = base64url_encode(sig, sig_len);
    free(sig);
    return encoded;
}

/* ------------------------------------------------------------------ */
/* Build a signed JWT and exchange for an access token                  */
/* ------------------------------------------------------------------ */
static int gcp_get_token(void)
{
    time_t now = time(NULL);
    if (g_token[0] && now < g_token_expires - 60) return 0;

    const char *hdr_json = "{\"alg\":\"RS256\",\"typ\":\"JWT\"}";
    char *hdr_b64 = base64url_encode((const unsigned char *)hdr_json,
                                     strlen(hdr_json));
    if (!hdr_b64) return -1;

    char claims[1024];
    snprintf(claims, sizeof(claims),
             "{\"iss\":\"%s\","
             "\"scope\":\"https://www.googleapis.com/auth/cloud-platform\","
             "\"aud\":\"%s\","
             "\"iat\":%ld,"
             "\"exp\":%ld}",
             g_cr.client_email, g_cr.token_uri,
             (long)now, (long)(now + 3600));

    char *claims_b64 = base64url_encode((const unsigned char *)claims,
                                        strlen(claims));
    if (!claims_b64) { free(hdr_b64); return -1; }

    size_t hp_len = strlen(hdr_b64) + 1 + strlen(claims_b64) + 1;
    char *header_payload = malloc(hp_len);
    snprintf(header_payload, hp_len, "%s.%s", hdr_b64, claims_b64);
    free(hdr_b64);
    free(claims_b64);

    char *signature = sign_jwt(header_payload, g_cr.private_key);
    if (!signature) { free(header_payload); return -1; }

    size_t jwt_len = strlen(header_payload) + 1 + strlen(signature) + 1;
    char *jwt = malloc(jwt_len);
    snprintf(jwt, jwt_len, "%s.%s", header_payload, signature);
    free(header_payload);
    free(signature);

    char body[8192];
    snprintf(body, sizeof(body),
             "grant_type=urn%%3Aietf%%3Aparams%%3Aoauth%%3Agrant-type%%3Ajwt-bearer"
             "&assertion=%s", jwt);
    free(jwt);

    HttpRequest req = {
        .url          = g_cr.token_uri,
        .method       = "POST",
        .body         = body,
        .content_type = "application/x-www-form-urlencoded",
        .auth_header  = NULL,
        .timeout_sec  = 10
    };

    char *resp = http_do(&req);
    if (!resp) { LOG_ERROR("CloudRun: token exchange failed"); return -1; }

    cJSON *root = cJSON_Parse(resp);
    free(resp);
    if (!root) { LOG_ERROR("CloudRun: token JSON parse error"); return -1; }

    cJSON *tok = cJSON_GetObjectItemCaseSensitive(root, "access_token");
    cJSON *exp = cJSON_GetObjectItemCaseSensitive(root, "expires_in");
    if (!cJSON_IsString(tok) || !tok->valuestring[0]) {
        LOG_ERROR("CloudRun: no access_token in response");
        cJSON_Delete(root);
        return -1;
    }

    snprintf(g_token, sizeof(g_token), "Bearer %s", tok->valuestring);
    g_token_expires = now + (cJSON_IsNumber(exp) ? (int)exp->valuedouble : 3600);
    cJSON_Delete(root);
    LOG_INFO("CloudRun: acquired token (expires in %lds)", (long)(g_token_expires - now));
    return 0;
}

/* ------------------------------------------------------------------ */
/* Load GCP service account JSON                                       */
/* ------------------------------------------------------------------ */
static int load_service_account(const char *path_or_json)
{
    cJSON *root = cJSON_Parse(path_or_json);
    if (!root) {
        FILE *f = fopen(path_or_json, "r");
        if (!f) {
            LOG_ERROR("CloudRun: cannot open service account: %s", path_or_json);
            return -1;
        }
        fseek(f, 0, SEEK_END);
        long sz = ftell(f);
        rewind(f);
        char *buf = malloc(sz + 1);
        if (!buf) { fclose(f); return -1; }
        fread(buf, 1, sz, f);
        buf[sz] = '\0';
        fclose(f);
        root = cJSON_Parse(buf);
        free(buf);
    }
    if (!root) {
        LOG_ERROR("CloudRun: service account JSON parse error");
        return -1;
    }

    cJSON *ce = cJSON_GetObjectItemCaseSensitive(root, "client_email");
    cJSON *pk = cJSON_GetObjectItemCaseSensitive(root, "private_key");
    cJSON *tu = cJSON_GetObjectItemCaseSensitive(root, "token_uri");

    if (!cJSON_IsString(ce) || !cJSON_IsString(pk)) {
        LOG_ERROR("CloudRun: service account missing client_email/private_key");
        cJSON_Delete(root);
        return -1;
    }

    strncpy(g_cr.client_email, ce->valuestring, sizeof(g_cr.client_email) - 1);
    g_cr.private_key = strdup(pk->valuestring);

    if (cJSON_IsString(tu) && tu->valuestring[0])
        strncpy(g_cr.token_uri, tu->valuestring, sizeof(g_cr.token_uri) - 1);
    else
        strncpy(g_cr.token_uri, "https://oauth2.googleapis.com/token",
                sizeof(g_cr.token_uri) - 1);

    cJSON_Delete(root);
    return 0;
}

/* ------------------------------------------------------------------ */
/* Get current maxInstanceCount                                        */
/* ------------------------------------------------------------------ */
static int get_max_instances(void)
{
    if (gcp_get_token() != 0) return -1;

    char url[512];
    snprintf(url, sizeof(url),
             "https://run.googleapis.com/v2/projects/%s/locations/%s/services/%s",
             g_cr.project_id, g_cr.region, g_cr.service_name);

    HttpRequest req = {
        .url          = url,
        .method       = "GET",
        .body         = NULL,
        .content_type = NULL,
        .auth_header  = g_token,
        .timeout_sec  = 15
    };

    char *resp = http_do(&req);
    if (!resp) return -1;

    cJSON *root = cJSON_Parse(resp);
    free(resp);
    if (!root) return -1;

    int max = -1;
    cJSON *scaling = cJSON_GetObjectItemCaseSensitive(root, "scaling");
    if (scaling) {
        cJSON *mic = cJSON_GetObjectItemCaseSensitive(scaling, "maxInstanceCount");
        if (cJSON_IsNumber(mic)) max = (int)mic->valuedouble;
    }
    cJSON_Delete(root);
    return max;
}

/* ------------------------------------------------------------------ */
/* Plugin interface                                                    */
/* ------------------------------------------------------------------ */
static int cr_init(const char *config_json)
{
    memset(&g_cr, 0, sizeof(g_cr));

    if (!config_json || !config_json[0]) {
        LOG_ERROR("CloudRun: empty plugin config");
        return -1;
    }

    cJSON *root = cJSON_Parse(config_json);
    if (!root) { LOG_ERROR("CloudRun: config parse error"); return -1; }

    cJSON *v;
    v = cJSON_GetObjectItemCaseSensitive(root, "project_id");
    if (cJSON_IsString(v)) strncpy(g_cr.project_id, v->valuestring, sizeof(g_cr.project_id)-1);
    v = cJSON_GetObjectItemCaseSensitive(root, "region");
    if (cJSON_IsString(v)) strncpy(g_cr.region, v->valuestring, sizeof(g_cr.region)-1);
    v = cJSON_GetObjectItemCaseSensitive(root, "service_name");
    if (cJSON_IsString(v)) strncpy(g_cr.service_name, v->valuestring, sizeof(g_cr.service_name)-1);

    v = cJSON_GetObjectItemCaseSensitive(root, "service_account_json");
    if (cJSON_IsString(v) && v->valuestring[0]) {
        if (load_service_account(v->valuestring) != 0) {
            cJSON_Delete(root);
            return -1;
        }
    }

    cJSON_Delete(root);

    if (!g_cr.project_id[0] || !g_cr.region[0] || !g_cr.service_name[0]) {
        LOG_ERROR("CloudRun: missing project_id/region/service_name");
        return -1;
    }

    LOG_INFO("CloudRun plugin init: proj=%s region=%s svc=%s",
             g_cr.project_id, g_cr.region, g_cr.service_name);
    return 0;
}

static int cr_scale_out(const char *service_id, int count)
{
    (void)service_id;
    int current = get_max_instances();
    if (current < 0) {
        LOG_ERROR("CloudRun: failed to get current maxInstanceCount");
        return -1;
    }

    int desired = current + count;

    char url[512];
    snprintf(url, sizeof(url),
             "https://run.googleapis.com/v2/projects/%s/locations/%s/services/%s",
             g_cr.project_id, g_cr.region, g_cr.service_name);

    cJSON *body_json = cJSON_CreateObject();
    cJSON *scaling = cJSON_AddObjectToObject(body_json, "scaling");
    cJSON_AddNumberToObject(scaling, "maxInstanceCount", desired);

    char *body = cJSON_PrintUnformatted(body_json);
    cJSON_Delete(body_json);
    if (!body) return -1;

    HttpRequest req = {
        .url          = url,
        .method       = "PATCH",
        .body         = body,
        .content_type = "application/json",
        .auth_header  = g_token,
        .timeout_sec  = 20
    };

    char *resp = http_do(&req);
    free(body);
    int status = http_status();
    if (resp) free(resp);

    if (status < 200 || status >= 300) {
        LOG_ERROR("CloudRun: PATCH returned %d", status);
        return -1;
    }

    LOG_INFO("CloudRun: scaled maxInstanceCount from %d to %d", current, desired);
    return 0;
}

static int cr_scale_in(const char *task_id)
{
    (void)task_id;
    int current = get_max_instances();
    if (current <= 0) return -1;

    int desired = current - 1;
    if (desired < 1) desired = 1;

    char url[512];
    snprintf(url, sizeof(url),
             "https://run.googleapis.com/v2/projects/%s/locations/%s/services/%s",
             g_cr.project_id, g_cr.region, g_cr.service_name);

    cJSON *body_json = cJSON_CreateObject();
    cJSON *scaling = cJSON_AddObjectToObject(body_json, "scaling");
    cJSON_AddNumberToObject(scaling, "maxInstanceCount", desired);

    char *body = cJSON_PrintUnformatted(body_json);
    cJSON_Delete(body_json);
    if (!body) return -1;

    HttpRequest req = {
        .url          = url,
        .method       = "PATCH",
        .body         = body,
        .content_type = "application/json",
        .auth_header  = g_token,
        .timeout_sec  = 20
    };

    char *resp = http_do(&req);
    free(body);
    int status = http_status();
    if (resp) free(resp);

    if (status < 200 || status >= 300) {
        LOG_ERROR("CloudRun: scale_in PATCH returned %d", status);
        return -1;
    }

    LOG_INFO("CloudRun: reduced maxInstanceCount from %d to %d", current, desired);
    return 0;
}

static int cr_drain(const char *task_id, int drain_window_sec)
{
    LOG_INFO("CloudRun: draining %s for %ds", task_id, drain_window_sec);
    sleep((unsigned)drain_window_sec);
    return 0;
}

static void cr_destroy(void)
{
    free(g_cr.private_key);
    g_cr.private_key = NULL;
    memset(g_token, 0, sizeof(g_token));
    g_token_expires = 0;
    LOG_INFO("CloudRun plugin destroyed");
}

/* ------------------------------------------------------------------ */
/* Export                                                               */
/* ------------------------------------------------------------------ */
static ScalerPlugin g_plugin = {
    .name      = "gcp-cloudrun",
    .init      = cr_init,
    .scale_out = cr_scale_out,
    .scale_in  = cr_scale_in,
    .drain     = cr_drain,
    .destroy   = cr_destroy,
};

ScalerPlugin *alb_plugin_init(void) { return &g_plugin; }
