/*
 * core/src/http_parse.c — HTTP/1.1 request/response parser
 *
 * Zero-copy header parsing.  Scans for \r\n\r\n boundary, then
 * parses request/status line and headers in-place.
 */

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>

#include "http_parse.h"

/* ------------------------------------------------------------------ */
/* Find end of headers (\r\n\r\n)                                      */
/* ------------------------------------------------------------------ */
static const char *find_header_end(const char *buf, size_t len)
{
    for (size_t i = 0; i + 3 < len; i++) {
        if (buf[i] == '\r' && buf[i+1] == '\n' &&
            buf[i+2] == '\r' && buf[i+3] == '\n')
            return buf + i;
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Case-insensitive header lookup                                      */
/* ------------------------------------------------------------------ */
const char *http_header_get(const HttpHeader *headers, int count,
                            const char *name)
{
    for (int i = 0; i < count; i++)
        if (strcasecmp(headers[i].name, name) == 0)
            return headers[i].value;
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Parse a single header line "Name: value\r\n" into hdr.             */
/* Returns pointer past the \r\n, or NULL on error.                    */
/* ------------------------------------------------------------------ */
static const char *parse_header_line(const char *p, const char *end,
                                     HttpHeader *hdr)
{
    /* Find colon */
    const char *colon = memchr(p, ':', end - p);
    if (!colon) return NULL;

    /* Name */
    size_t nlen = (size_t)(colon - p);
    if (nlen >= HTTP_MAX_HEADER_NAME) nlen = HTTP_MAX_HEADER_NAME - 1;
    memcpy(hdr->name, p, nlen);
    hdr->name[nlen] = '\0';

    /* Skip ": " */
    const char *v = colon + 1;
    while (v < end && (*v == ' ' || *v == '\t')) v++;

    /* Value runs until \r\n */
    const char *eol = memmem(v, end - v, "\r\n", 2);
    if (!eol) return NULL;

    size_t vlen = (size_t)(eol - v);
    if (vlen >= HTTP_MAX_HEADER_VAL) vlen = HTTP_MAX_HEADER_VAL - 1;
    memcpy(hdr->value, v, vlen);
    hdr->value[vlen] = '\0';

    return eol + 2;  /* past \r\n */
}

/* ------------------------------------------------------------------ */
/* Derive keep-alive and content-length from parsed headers            */
/* ------------------------------------------------------------------ */
static void derive_meta(HttpHeader *headers, int count,
                        int ver_major, int ver_minor,
                        size_t *content_length, int *chunked, int *keep_alive)
{
    *content_length = (size_t)-1;
    *chunked = 0;

    /* Default keep-alive: HTTP/1.1 = yes, HTTP/1.0 = no */
    *keep_alive = (ver_major == 1 && ver_minor >= 1) ? 1 : 0;

    const char *cl = http_header_get(headers, count, "Content-Length");
    if (cl) *content_length = (size_t)atoll(cl);

    const char *te = http_header_get(headers, count, "Transfer-Encoding");
    if (te && strcasestr(te, "chunked")) *chunked = 1;

    const char *conn = http_header_get(headers, count, "Connection");
    if (conn) {
        if (strcasecmp(conn, "close") == 0) *keep_alive = 0;
        else if (strcasecmp(conn, "keep-alive") == 0) *keep_alive = 1;
    }
}

/* ------------------------------------------------------------------ */
/* Parse request                                                       */
/* ------------------------------------------------------------------ */
HttpParseResult http_parse_request(const char *buf, size_t len,
                                   HttpRequest *req)
{
    memset(req, 0, sizeof(*req));
    req->content_length = (size_t)-1;

    const char *hdr_end = find_header_end(buf, len);
    if (!hdr_end) return HTTP_PARSE_INCOMPLETE;

    const char *p = buf;
    const char *end = hdr_end + 2;  /* past last header's \r\n */

    /* Request line: METHOD SP PATH SP HTTP/M.m\r\n */
    const char *eol = memmem(p, end - p, "\r\n", 2);
    if (!eol) return HTTP_PARSE_ERROR;

    /* METHOD */
    const char *sp1 = memchr(p, ' ', eol - p);
    if (!sp1) return HTTP_PARSE_ERROR;
    size_t mlen = (size_t)(sp1 - p);
    if (mlen >= HTTP_MAX_METHOD_LEN) return HTTP_PARSE_ERROR;
    memcpy(req->method, p, mlen);
    req->method[mlen] = '\0';

    /* PATH */
    const char *sp2 = memchr(sp1 + 1, ' ', eol - sp1 - 1);
    if (!sp2) return HTTP_PARSE_ERROR;
    size_t plen = (size_t)(sp2 - sp1 - 1);
    if (plen >= HTTP_MAX_PATH_LEN) plen = HTTP_MAX_PATH_LEN - 1;
    memcpy(req->path, sp1 + 1, plen);
    req->path[plen] = '\0';

    /* HTTP/M.m */
    if (sscanf(sp2 + 1, "HTTP/%d.%d",
               &req->version_major, &req->version_minor) != 2)
        return HTTP_PARSE_ERROR;

    /* Headers */
    p = eol + 2;
    req->header_count = 0;
    while (p < end && req->header_count < HTTP_MAX_HEADERS) {
        if (p[0] == '\r' && p[1] == '\n') break;  /* empty line = end */
        p = parse_header_line(p, end, &req->headers[req->header_count]);
        if (!p) return HTTP_PARSE_ERROR;
        req->header_count++;
    }

    derive_meta(req->headers, req->header_count,
                req->version_major, req->version_minor,
                &req->content_length, &req->chunked, &req->keep_alive);

    req->header_bytes = (size_t)(hdr_end - buf) + 4;  /* include \r\n\r\n */
    return HTTP_PARSE_OK;
}

/* ------------------------------------------------------------------ */
/* Parse response                                                      */
/* ------------------------------------------------------------------ */
HttpParseResult http_parse_response(const char *buf, size_t len,
                                    HttpResponse *resp)
{
    memset(resp, 0, sizeof(*resp));
    resp->content_length = (size_t)-1;

    const char *hdr_end = find_header_end(buf, len);
    if (!hdr_end) return HTTP_PARSE_INCOMPLETE;

    const char *p = buf;
    const char *end = hdr_end + 2;  /* past last header's \r\n */

    /* Status line: HTTP/M.m SP STATUS SP REASON\r\n */
    const char *eol = memmem(p, end - p, "\r\n", 2);
    if (!eol) return HTTP_PARSE_ERROR;

    if (sscanf(p, "HTTP/%d.%d %d",
               &resp->version_major, &resp->version_minor,
               &resp->status_code) != 3)
        return HTTP_PARSE_ERROR;

    /* Headers */
    p = eol + 2;
    resp->header_count = 0;
    while (p < end && resp->header_count < HTTP_MAX_HEADERS) {
        if (p[0] == '\r' && p[1] == '\n') break;
        p = parse_header_line(p, end, &resp->headers[resp->header_count]);
        if (!p) return HTTP_PARSE_ERROR;
        resp->header_count++;
    }

    derive_meta(resp->headers, resp->header_count,
                resp->version_major, resp->version_minor,
                &resp->content_length, &resp->chunked, &resp->keep_alive);

    resp->header_bytes = (size_t)(hdr_end - buf) + 4;
    return HTTP_PARSE_OK;
}

/* ------------------------------------------------------------------ */
/* Build forwarded request                                             */
/* ------------------------------------------------------------------ */
int http_build_forwarded_request(const HttpRequest *req,
                                 const char *client_ip,
                                 char *out, size_t cap)
{
    int n = 0;

    /* Request line */
    n += snprintf(out + n, cap - n, "%s %s HTTP/1.1\r\n",
                  req->method, req->path);

    /* Forward original headers, skip hop-by-hop */
    for (int i = 0; i < req->header_count && (size_t)n < cap; i++) {
        /* Skip headers we'll replace */
        if (strcasecmp(req->headers[i].name, "Connection") == 0) continue;
        if (strcasecmp(req->headers[i].name, "X-Forwarded-For") == 0) continue;
        if (strcasecmp(req->headers[i].name, "X-Real-IP") == 0) continue;

        n += snprintf(out + n, cap - n, "%s: %s\r\n",
                      req->headers[i].name, req->headers[i].value);
    }

    /* Inject proxy headers */
    const char *existing_xff = http_header_get(req->headers, req->header_count,
                                               "X-Forwarded-For");
    if (existing_xff && existing_xff[0])
        n += snprintf(out + n, cap - n, "X-Forwarded-For: %s, %s\r\n",
                      existing_xff, client_ip);
    else
        n += snprintf(out + n, cap - n, "X-Forwarded-For: %s\r\n", client_ip);

    n += snprintf(out + n, cap - n, "X-Real-IP: %s\r\n", client_ip);
    n += snprintf(out + n, cap - n, "Connection: keep-alive\r\n");
    n += snprintf(out + n, cap - n, "\r\n");

    return ((size_t)n < cap) ? n : -1;
}

/* ------------------------------------------------------------------ */
/* Build error response                                                */
/* ------------------------------------------------------------------ */
int http_build_error(int status, const char *reason, const char *body,
                     char *out, size_t cap)
{
    int body_len = body ? (int)strlen(body) : 0;
    int n = snprintf(out, cap,
                     "HTTP/1.1 %d %s\r\n"
                     "Content-Type: application/json\r\n"
                     "Content-Length: %d\r\n"
                     "Connection: close\r\n"
                     "\r\n"
                     "%s",
                     status, reason, body_len, body ? body : "");
    return ((size_t)n < cap) ? n : -1;
}
