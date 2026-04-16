#pragma once

#include <openssl/ssl.h>

typedef struct {
    SSL_CTX *ctx;
    int      enabled;
} TlsContext;

/* Initialise a TLS context from cert/key/CA paths. Returns 0 on success. */
int  tls_ctx_init(TlsContext *tc, const char *cert_path,
                  const char *key_path, const char *ca_path);

/* Wrap a connected fd in SSL. Returns SSL* on success, NULL on error. */
SSL *tls_accept(TlsContext *tc, int fd);

/* Clean up. */
void tls_ctx_destroy(TlsContext *tc);
