/*
 * plugins/common/http.c — Thin libcurl wrapper for plugin HTTP calls
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <curl/curl.h>

#include "http.h"
#include "alb.h"

/* Thread-local last HTTP status */
static __thread int tls_http_status = 0;

typedef struct {
    char  *data;
    size_t len;
} RespBuf;

static size_t write_cb(void *ptr, size_t size, size_t nmemb, void *ud)
{
    RespBuf *buf = ud;
    size_t total = size * nmemb;
    char *tmp = realloc(buf->data, buf->len + total + 1);
    if (!tmp) return 0;
    buf->data = tmp;
    memcpy(buf->data + buf->len, ptr, total);
    buf->len += total;
    buf->data[buf->len] = '\0';
    return total;
}

char *http_do(const HttpRequest *req)
{
    tls_http_status = 0;

    CURL *ch = curl_easy_init();
    if (!ch) return NULL;

    RespBuf resp = {0};
    struct curl_slist *headers = NULL;

    /* Content-Type */
    if (req->content_type) {
        char ct[256];
        snprintf(ct, sizeof(ct), "Content-Type: %s", req->content_type);
        headers = curl_slist_append(headers, ct);
    } else if (req->body) {
        headers = curl_slist_append(headers, "Content-Type: application/json");
    }

    /* Authorization */
    if (req->auth_header) {
        char auth[4096];
        if (strncasecmp(req->auth_header, "Bearer ", 7) == 0 ||
            strncasecmp(req->auth_header, "Basic ", 6) == 0)
            snprintf(auth, sizeof(auth), "Authorization: %s", req->auth_header);
        else
            snprintf(auth, sizeof(auth), "Authorization: Bearer %s", req->auth_header);
        headers = curl_slist_append(headers, auth);
    }

    curl_easy_setopt(ch, CURLOPT_URL, req->url);
    curl_easy_setopt(ch, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(ch, CURLOPT_WRITEFUNCTION, write_cb);
    curl_easy_setopt(ch, CURLOPT_WRITEDATA, &resp);
    curl_easy_setopt(ch, CURLOPT_TIMEOUT, (long)(req->timeout_sec > 0 ? req->timeout_sec : 30));
    curl_easy_setopt(ch, CURLOPT_NOSIGNAL, 1L);

    /* Method */
    if (req->method) {
        if (strcmp(req->method, "POST") == 0) {
            curl_easy_setopt(ch, CURLOPT_POST, 1L);
            curl_easy_setopt(ch, CURLOPT_POSTFIELDS, req->body ? req->body : "");
        } else if (strcmp(req->method, "PUT") == 0) {
            curl_easy_setopt(ch, CURLOPT_CUSTOMREQUEST, "PUT");
            if (req->body) curl_easy_setopt(ch, CURLOPT_POSTFIELDS, req->body);
        } else if (strcmp(req->method, "PATCH") == 0) {
            curl_easy_setopt(ch, CURLOPT_CUSTOMREQUEST, "PATCH");
            if (req->body) curl_easy_setopt(ch, CURLOPT_POSTFIELDS, req->body);
        } else if (strcmp(req->method, "DELETE") == 0) {
            curl_easy_setopt(ch, CURLOPT_CUSTOMREQUEST, "DELETE");
        }
        /* GET is the default */
    }

    CURLcode rc = curl_easy_perform(ch);

    if (rc == CURLE_OK) {
        long code = 0;
        curl_easy_getinfo(ch, CURLINFO_RESPONSE_CODE, &code);
        tls_http_status = (int)code;
    } else {
        LOG_WARN("http_do: curl error: %s (url=%s)", curl_easy_strerror(rc), req->url);
        free(resp.data);
        resp.data = NULL;
    }

    curl_slist_free_all(headers);
    curl_easy_cleanup(ch);
    return resp.data;
}

int http_status(void)
{
    return tls_http_status;
}
