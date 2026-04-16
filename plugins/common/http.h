#pragma once

typedef struct {
    const char *url;
    const char *method;       /* "GET", "POST", "PUT", "PATCH", "DELETE" */
    const char *body;         /* NULL for no body */
    const char *content_type; /* NULL → application/json */
    const char *auth_header;  /* e.g. "Bearer xxx" — set as Authorization header */
    int         timeout_sec;
} HttpRequest;

/*
 * Perform an HTTP request.  Returns the response body as a heap-allocated
 * string (caller must free), or NULL on failure.
 */
char *http_do(const HttpRequest *req);

/*
 * Returns the HTTP status code of the last http_do() call on this thread.
 * (Thread-local storage — safe for concurrent plugin use.)
 */
int http_status(void);
