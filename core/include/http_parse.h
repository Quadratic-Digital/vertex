#pragma once

#include <stddef.h>

#define HTTP_MAX_HEADERS     64
#define HTTP_MAX_METHOD_LEN  16
#define HTTP_MAX_PATH_LEN    4096
#define HTTP_MAX_HEADER_NAME 128
#define HTTP_MAX_HEADER_VAL  4096

typedef struct {
    char name[HTTP_MAX_HEADER_NAME];
    char value[HTTP_MAX_HEADER_VAL];
} HttpHeader;

typedef struct {
    char       method[HTTP_MAX_METHOD_LEN];
    char       path[HTTP_MAX_PATH_LEN];
    int        version_major;
    int        version_minor;
    HttpHeader headers[HTTP_MAX_HEADERS];
    int        header_count;
    size_t     content_length;      /* -1 if not present */
    int        chunked;
    int        keep_alive;          /* 1 if connection should stay open */
    size_t     header_bytes;        /* total bytes consumed by headers */
} HttpRequest;

typedef struct {
    int        status_code;
    int        version_major;
    int        version_minor;
    HttpHeader headers[HTTP_MAX_HEADERS];
    int        header_count;
    size_t     content_length;      /* (size_t)-1 if not present */
    int        chunked;
    int        keep_alive;
    size_t     header_bytes;
} HttpResponse;

/* Parse result codes */
typedef enum {
    HTTP_PARSE_OK       =  0,   /* Headers fully parsed */
    HTTP_PARSE_INCOMPLETE = 1,  /* Need more data */
    HTTP_PARSE_ERROR    = -1,   /* Malformed */
} HttpParseResult;

/* Parse request headers from buffer. Sets req->header_bytes on success. */
HttpParseResult http_parse_request(const char *buf, size_t len, HttpRequest *req);

/* Parse response headers from buffer. Sets resp->header_bytes on success. */
HttpParseResult http_parse_response(const char *buf, size_t len, HttpResponse *resp);

/* Header lookup (case-insensitive). Returns value or NULL. */
const char *http_header_get(const HttpHeader *headers, int count, const char *name);

/* Build the request line + headers to forward upstream.
 * Injects/replaces X-Forwarded-For, X-Real-IP, Connection: keep-alive.
 * Returns bytes written to out_buf, or -1 on overflow. */
int http_build_forwarded_request(const HttpRequest *req,
                                 const char *client_ip,
                                 char *out_buf, size_t out_cap);

/* Build an HTTP error response. Returns bytes written. */
int http_build_error(int status, const char *reason, const char *body,
                     char *out_buf, size_t out_cap);
