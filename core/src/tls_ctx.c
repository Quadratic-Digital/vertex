/*
 * core/src/tls_ctx.c — OpenSSL TLS termination wrapper
 */

#include <stdio.h>
#include <string.h>
#include <openssl/ssl.h>
#include <openssl/err.h>

#include "alb.h"
#include "tls_ctx.h"

int tls_ctx_init(TlsContext *tc, const char *cert_path,
                 const char *key_path, const char *ca_path)
{
    memset(tc, 0, sizeof(*tc));

    if (!cert_path || !cert_path[0] || !key_path || !key_path[0]) {
        tc->enabled = 0;
        return 0;
    }

    SSL_library_init();
    SSL_load_error_strings();
    OpenSSL_add_all_algorithms();

    tc->ctx = SSL_CTX_new(TLS_server_method());
    if (!tc->ctx) {
        LOG_ERROR("TLS: SSL_CTX_new failed");
        return -1;
    }

    /* Minimum TLS 1.2 */
    SSL_CTX_set_min_proto_version(tc->ctx, TLS1_2_VERSION);

    if (SSL_CTX_use_certificate_chain_file(tc->ctx, cert_path) != 1) {
        LOG_ERROR("TLS: failed to load cert %s", cert_path);
        SSL_CTX_free(tc->ctx);
        tc->ctx = NULL;
        return -1;
    }

    if (SSL_CTX_use_PrivateKey_file(tc->ctx, key_path, SSL_FILETYPE_PEM) != 1) {
        LOG_ERROR("TLS: failed to load key %s", key_path);
        SSL_CTX_free(tc->ctx);
        tc->ctx = NULL;
        return -1;
    }

    if (SSL_CTX_check_private_key(tc->ctx) != 1) {
        LOG_ERROR("TLS: cert/key mismatch");
        SSL_CTX_free(tc->ctx);
        tc->ctx = NULL;
        return -1;
    }

    if (ca_path && ca_path[0]) {
        if (SSL_CTX_load_verify_locations(tc->ctx, ca_path, NULL) != 1)
            LOG_WARN("TLS: failed to load CA %s (client auth disabled)", ca_path);
    }

    /* Session caching for performance */
    SSL_CTX_set_session_cache_mode(tc->ctx, SSL_SESS_CACHE_SERVER);
    SSL_CTX_sess_set_cache_size(tc->ctx, 1024);

    tc->enabled = 1;
    LOG_INFO("TLS: initialised (cert=%s)", cert_path);
    return 0;
}

SSL *tls_accept(TlsContext *tc, int fd)
{
    if (!tc->enabled || !tc->ctx) return NULL;

    SSL *ssl = SSL_new(tc->ctx);
    if (!ssl) return NULL;

    SSL_set_fd(ssl, fd);

    int ret = SSL_accept(ssl);
    if (ret != 1) {
        int err = SSL_get_error(ssl, ret);
        if (err != SSL_ERROR_WANT_READ && err != SSL_ERROR_WANT_WRITE)
            LOG_WARN("TLS: handshake failed (err=%d)", err);
        SSL_free(ssl);
        return NULL;
    }

    return ssl;
}

void tls_ctx_destroy(TlsContext *tc)
{
    if (tc->ctx) {
        SSL_CTX_free(tc->ctx);
        tc->ctx = NULL;
    }
    tc->enabled = 0;
}
