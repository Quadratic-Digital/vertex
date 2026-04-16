/*
 * tests/test_main.c — Unit tests for smart-alb core modules
 *
 * Minimal test framework (no dependencies).
 * Run: ./smart-alb-tests
 * Exit 0 = all pass, 1 = failures.
 */

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <assert.h>
#include <unistd.h>
#include <time.h>

#include "alb.h"
#include "http_parse.h"
#include "circuit.h"
#include "rate_limit.h"
#include "conn_pool.h"
#include "route_table.h"
#include "prom.h"

/* ── Test framework ──────────────────────────────────────────────── */
static int g_tests_run    = 0;
static int g_tests_passed = 0;
static int g_tests_failed = 0;

#define TEST(name) static void name(void)
#define RUN(name) do { \
    printf("  %-50s", #name); \
    g_tests_run++; \
    name(); \
    g_tests_passed++; \
    printf(" PASS\n"); \
} while(0)

#define ASSERT(cond) do { \
    if (!(cond)) { \
        printf(" FAIL\n    %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        g_tests_failed++; \
        g_tests_passed--; \
        return; \
    } \
} while(0)

#define ASSERT_EQ(a, b)    ASSERT((a) == (b))
#define ASSERT_STR(a, b)   ASSERT(strcmp((a), (b)) == 0)
#define ASSERT_NEQ(a, b)   ASSERT((a) != (b))

/* ── Stub for alb_log (used by modules via LOG_* macros) ──────── */
void alb_log(const char *level, const char *file, int line,
             const char *fmt, ...)
{
    (void)level; (void)file; (void)line; (void)fmt;
    /* silent in tests */
}

/* ================================================================== */
/* HTTP Parser tests                                                   */
/* ================================================================== */

TEST(test_parse_get_request)
{
    const char *raw =
        "GET /api/users?page=2 HTTP/1.1\r\n"
        "Host: example.com\r\n"
        "Accept: application/json\r\n"
        "Connection: keep-alive\r\n"
        "\r\n";

    HttpRequest req;
    HttpParseResult r = http_parse_request(raw, strlen(raw), &req);
    ASSERT_EQ(r, HTTP_PARSE_OK);
    ASSERT_STR(req.method, "GET");
    ASSERT_STR(req.path, "/api/users?page=2");
    ASSERT_EQ(req.version_major, 1);
    ASSERT_EQ(req.version_minor, 1);
    ASSERT_EQ(req.header_count, 3);
    ASSERT_EQ(req.keep_alive, 1);
    ASSERT_EQ(req.content_length, (size_t)-1);

    const char *host = http_header_get(req.headers, req.header_count, "Host");
    ASSERT(host != NULL);
    ASSERT_STR(host, "example.com");
}

TEST(test_parse_post_request)
{
    const char *raw =
        "POST /api/data HTTP/1.1\r\n"
        "Host: example.com\r\n"
        "Content-Type: application/json\r\n"
        "Content-Length: 13\r\n"
        "\r\n"
        "{\"key\":\"val\"}";

    HttpRequest req;
    HttpParseResult r = http_parse_request(raw, strlen(raw), &req);
    ASSERT_EQ(r, HTTP_PARSE_OK);
    ASSERT_STR(req.method, "POST");
    ASSERT_EQ(req.content_length, 13);
    ASSERT_EQ(req.chunked, 0);
}

TEST(test_parse_incomplete)
{
    const char *raw = "GET / HTTP/1.1\r\nHost: x\r\n";  /* no \r\n\r\n */
    HttpRequest req;
    HttpParseResult r = http_parse_request(raw, strlen(raw), &req);
    ASSERT_EQ(r, HTTP_PARSE_INCOMPLETE);
}

TEST(test_parse_response)
{
    const char *raw =
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: text/html\r\n"
        "Content-Length: 5\r\n"
        "Connection: close\r\n"
        "\r\n"
        "hello";

    HttpResponse resp;
    HttpParseResult r = http_parse_response(raw, strlen(raw), &resp);
    ASSERT_EQ(r, HTTP_PARSE_OK);
    ASSERT_EQ(resp.status_code, 200);
    ASSERT_EQ(resp.content_length, 5);
    ASSERT_EQ(resp.keep_alive, 0);  /* Connection: close */
}

TEST(test_parse_chunked_response)
{
    const char *raw =
        "HTTP/1.1 200 OK\r\n"
        "Transfer-Encoding: chunked\r\n"
        "\r\n";

    HttpResponse resp;
    HttpParseResult r = http_parse_response(raw, strlen(raw), &resp);
    ASSERT_EQ(r, HTTP_PARSE_OK);
    ASSERT_EQ(resp.chunked, 1);
    ASSERT_EQ(resp.content_length, (size_t)-1);
}

TEST(test_build_forwarded_request)
{
    const char *raw =
        "GET /test HTTP/1.1\r\n"
        "Host: myapp.com\r\n"
        "\r\n";

    HttpRequest req;
    http_parse_request(raw, strlen(raw), &req);

    char buf[4096];
    int n = http_build_forwarded_request(&req, "10.0.0.1", buf, sizeof(buf));
    ASSERT(n > 0);
    buf[n] = '\0';

    ASSERT(strstr(buf, "X-Forwarded-For: 10.0.0.1") != NULL);
    ASSERT(strstr(buf, "X-Real-IP: 10.0.0.1") != NULL);
    ASSERT(strstr(buf, "Host: myapp.com") != NULL);
}

TEST(test_header_case_insensitive)
{
    const char *raw =
        "GET / HTTP/1.1\r\n"
        "content-type: text/plain\r\n"
        "\r\n";

    HttpRequest req;
    http_parse_request(raw, strlen(raw), &req);

    const char *ct = http_header_get(req.headers, req.header_count, "Content-Type");
    ASSERT(ct != NULL);
    ASSERT_STR(ct, "text/plain");
}

/* ================================================================== */
/* Circuit breaker tests                                               */
/* ================================================================== */

TEST(test_circuit_starts_closed)
{
    CbConfig cfg = { .failure_threshold = 3, .recovery_timeout_sec = 1,
                     .half_open_requests = 2 };
    CbRegistry reg;
    cb_registry_init(&reg, &cfg);

    CircuitBreaker *cb = cb_get(&reg, "test-container");
    ASSERT(cb != NULL);
    ASSERT_EQ(cb_allow(cb, &cfg), 1);  /* closed → allow */
}

TEST(test_circuit_trips_after_threshold)
{
    CbConfig cfg = { .failure_threshold = 3, .recovery_timeout_sec = 60,
                     .half_open_requests = 2 };
    CbRegistry reg;
    cb_registry_init(&reg, &cfg);

    CircuitBreaker *cb = cb_get(&reg, "test-container");
    cb_record_failure(cb, &cfg);
    cb_record_failure(cb, &cfg);
    ASSERT_EQ(cb_allow(cb, &cfg), 1);  /* still closed */
    cb_record_failure(cb, &cfg);       /* hits threshold */
    ASSERT_EQ(cb_allow(cb, &cfg), 0);  /* now open */
}

TEST(test_circuit_recovers_after_timeout)
{
    CbConfig cfg = { .failure_threshold = 2, .recovery_timeout_sec = 1,
                     .half_open_requests = 1 };
    CbRegistry reg;
    cb_registry_init(&reg, &cfg);

    CircuitBreaker *cb = cb_get(&reg, "test-container");
    cb_record_failure(cb, &cfg);
    cb_record_failure(cb, &cfg);
    ASSERT_EQ(cb_allow(cb, &cfg), 0);  /* open */

    sleep(2);  /* wait for recovery timeout */
    ASSERT_EQ(cb_allow(cb, &cfg), 1);  /* half-open now */
    cb_record_success(cb, &cfg);       /* close it */
    ASSERT_EQ(cb_allow(cb, &cfg), 1);  /* closed */
}

TEST(test_circuit_success_resets_failures)
{
    CbConfig cfg = { .failure_threshold = 3, .recovery_timeout_sec = 60,
                     .half_open_requests = 1 };
    CbRegistry reg;
    cb_registry_init(&reg, &cfg);

    CircuitBreaker *cb = cb_get(&reg, "test-container");
    cb_record_failure(cb, &cfg);
    cb_record_failure(cb, &cfg);
    cb_record_success(cb, &cfg);       /* resets */
    cb_record_failure(cb, &cfg);
    ASSERT_EQ(cb_allow(cb, &cfg), 1);  /* still closed (only 1 failure) */
}

/* ================================================================== */
/* Rate limiter tests                                                  */
/* ================================================================== */

TEST(test_rate_limiter_allows_within_burst)
{
    RateLimiter rl;
    rl_init(&rl, 1, 100.0, 10.0);

    for (int i = 0; i < 10; i++)
        ASSERT_EQ(rl_allow(&rl, "10.0.0.1"), 1);

    /* 11th should be blocked */
    ASSERT_EQ(rl_allow(&rl, "10.0.0.1"), 0);

    rl_destroy(&rl);
}

TEST(test_rate_limiter_per_ip)
{
    RateLimiter rl;
    rl_init(&rl, 1, 100.0, 5.0);

    for (int i = 0; i < 5; i++)
        ASSERT_EQ(rl_allow(&rl, "10.0.0.1"), 1);
    ASSERT_EQ(rl_allow(&rl, "10.0.0.1"), 0);

    /* Different IP should still have full burst */
    ASSERT_EQ(rl_allow(&rl, "10.0.0.2"), 1);

    rl_destroy(&rl);
}

TEST(test_rate_limiter_disabled)
{
    RateLimiter rl;
    rl_init(&rl, 0, 1.0, 1.0);

    for (int i = 0; i < 100; i++)
        ASSERT_EQ(rl_allow(&rl, "10.0.0.1"), 1);

    rl_destroy(&rl);
}

/* ================================================================== */
/* Connection pool tests                                               */
/* ================================================================== */

TEST(test_conn_pool_put_get)
{
    ConnPool cp;
    conn_pool_init(&cp, 10, 60);

    /* Simulate fd = 42 */
    ASSERT_EQ(conn_pool_put(&cp, 42, "10.0.1.1", 8080), 0);
    int fd = conn_pool_get(&cp, "10.0.1.1", 8080);
    ASSERT_EQ(fd, 42);

    /* Should be empty now */
    ASSERT_EQ(conn_pool_get(&cp, "10.0.1.1", 8080), -1);

    /* Don't call destroy — it would close fd 42 which isn't a real fd */
}

TEST(test_conn_pool_miss)
{
    ConnPool cp;
    conn_pool_init(&cp, 10, 60);

    ASSERT_EQ(conn_pool_get(&cp, "10.0.1.1", 8080), -1);
}

TEST(test_conn_pool_per_host_limit)
{
    ConnPool cp;
    conn_pool_init(&cp, 2, 60);

    ASSERT_EQ(conn_pool_put(&cp, 10, "host-a", 80), 0);
    ASSERT_EQ(conn_pool_put(&cp, 11, "host-a", 80), 0);
    ASSERT_EQ(conn_pool_put(&cp, 12, "host-a", 80), -1);  /* at limit */

    /* Different host should still work */
    ASSERT_EQ(conn_pool_put(&cp, 13, "host-b", 80), 0);

    /* Clean up without closing fake fds */
    cp.count = 0;
}

/* ================================================================== */
/* Route table tests                                                   */
/* ================================================================== */

TEST(test_route_exact_host_match)
{
    RouteTable rt;
    rt_init(&rt);

    const char *json = "["
        "{\"host\":\"api.example.com\",\"path_prefix\":\"/\",\"service\":\"api\"},"
        "{\"host\":\"web.example.com\",\"path_prefix\":\"/\",\"service\":\"web\"}"
    "]";
    ASSERT_EQ(rt_load_json(&rt, json), 0);

    const Route *r = rt_match(&rt, "api.example.com", "/users");
    ASSERT(r != NULL);
    ASSERT_STR(r->service, "api");
    rt_release(&rt);

    r = rt_match(&rt, "web.example.com", "/index.html");
    ASSERT(r != NULL);
    ASSERT_STR(r->service, "web");
    rt_release(&rt);

    r = rt_match(&rt, "unknown.com", "/");
    ASSERT(r == NULL);

    rt_destroy(&rt);
}

TEST(test_route_path_prefix_longest_match)
{
    RouteTable rt;
    rt_init(&rt);

    const char *json = "["
        "{\"host\":\"*\",\"path_prefix\":\"/api/v2\",\"service\":\"api-v2\"},"
        "{\"host\":\"*\",\"path_prefix\":\"/api\",\"service\":\"api-v1\"},"
        "{\"host\":\"*\",\"path_prefix\":\"/\",\"service\":\"frontend\"}"
    "]";
    ASSERT_EQ(rt_load_json(&rt, json), 0);

    const Route *r = rt_match(&rt, "any.com", "/api/v2/users");
    ASSERT(r != NULL);
    ASSERT_STR(r->service, "api-v2");
    rt_release(&rt);

    r = rt_match(&rt, "any.com", "/api/v1/items");
    ASSERT(r != NULL);
    ASSERT_STR(r->service, "api-v1");
    rt_release(&rt);

    r = rt_match(&rt, "any.com", "/about");
    ASSERT(r != NULL);
    ASSERT_STR(r->service, "frontend");
    rt_release(&rt);

    rt_destroy(&rt);
}

TEST(test_route_wildcard_host)
{
    RouteTable rt;
    rt_init(&rt);

    const char *json = "[{\"host\":\"*\",\"path_prefix\":\"/\",\"service\":\"catch-all\"}]";
    ASSERT_EQ(rt_load_json(&rt, json), 0);

    const Route *r = rt_match(&rt, "anything.com", "/whatever");
    ASSERT(r != NULL);
    ASSERT_STR(r->service, "catch-all");
    rt_release(&rt);

    rt_destroy(&rt);
}

TEST(test_route_sticky_config)
{
    RouteTable rt;
    rt_init(&rt);

    const char *json = "[{\"host\":\"*\",\"path_prefix\":\"/\","
        "\"service\":\"web\",\"sticky\":true,\"sticky_cookie\":\"MY_SID\","
        "\"sticky_ttl_sec\":7200}]";
    ASSERT_EQ(rt_load_json(&rt, json), 0);

    const Route *r = rt_match(&rt, "x.com", "/");
    ASSERT(r != NULL);
    ASSERT_EQ(r->sticky, 1);
    ASSERT_STR(r->sticky_cookie, "MY_SID");
    ASSERT_EQ(r->sticky_ttl_sec, 7200);
    rt_release(&rt);

    rt_destroy(&rt);
}

TEST(test_route_add_remove)
{
    RouteTable rt;
    rt_init(&rt);

    Route r = {0};
    strncpy(r.host, "*", RT_MAX_HOST_LEN - 1);
    strncpy(r.path_prefix, "/api", RT_MAX_PATH_LEN - 1);
    strncpy(r.service, "api-svc", RT_MAX_SVC_LEN - 1);

    ASSERT_EQ(rt_add(&rt, &r), 0);
    ASSERT_EQ(rt.count, 1);

    /* Duplicate should fail */
    ASSERT_EQ(rt_add(&rt, &r), -1);
    ASSERT_EQ(rt.count, 1);

    /* Match it */
    const Route *found = rt_match(&rt, "any.com", "/api/test");
    ASSERT(found != NULL);
    ASSERT_STR(found->service, "api-svc");
    rt_release(&rt);

    /* Remove it */
    ASSERT_EQ(rt_remove(&rt, "*", "/api"), 0);
    ASSERT_EQ(rt.count, 0);

    /* Remove again should fail */
    ASSERT_EQ(rt_remove(&rt, "*", "/api"), -1);

    rt_destroy(&rt);
}

TEST(test_route_update)
{
    RouteTable rt;
    rt_init(&rt);

    Route r = {0};
    strncpy(r.host, "*", RT_MAX_HOST_LEN - 1);
    strncpy(r.path_prefix, "/api", RT_MAX_PATH_LEN - 1);
    strncpy(r.service, "api-v1", RT_MAX_SVC_LEN - 1);
    rt_add(&rt, &r);

    /* Update service */
    strncpy(r.service, "api-v2", RT_MAX_SVC_LEN - 1);
    ASSERT_EQ(rt_update(&rt, &r), 0);

    const Route *found = rt_match(&rt, "x.com", "/api/x");
    ASSERT(found != NULL);
    ASSERT_STR(found->service, "api-v2");
    rt_release(&rt);

    /* Update non-existent should fail */
    strncpy(r.path_prefix, "/nonexistent", RT_MAX_PATH_LEN - 1);
    ASSERT_EQ(rt_update(&rt, &r), -1);

    rt_destroy(&rt);
}

TEST(test_route_export_json)
{
    RouteTable rt;
    rt_init(&rt);

    Route r = {0};
    strncpy(r.host, "api.example.com", RT_MAX_HOST_LEN - 1);
    strncpy(r.path_prefix, "/v1", RT_MAX_PATH_LEN - 1);
    strncpy(r.service, "api", RT_MAX_SVC_LEN - 1);
    rt_add(&rt, &r);

    char *json = rt_export_json(&rt);
    ASSERT(json != NULL);
    ASSERT(strstr(json, "api.example.com") != NULL);
    ASSERT(strstr(json, "/v1") != NULL);
    ASSERT(strstr(json, "api") != NULL);
    free(json);

    rt_destroy(&rt);
}

/* ================================================================== */
/* Prometheus metrics tests                                            */
/* ================================================================== */

TEST(test_prom_counters)
{
    PromMetrics m;
    prom_init(&m);

    prom_record_request(&m, 200, 5000);  /* 5ms */
    prom_record_request(&m, 500, 100000); /* 100ms */
    prom_record_request(&m, 404, 1000);  /* 1ms */

    ASSERT_EQ(atomic_load(&m.requests_total), 3);
    ASSERT_EQ(atomic_load(&m.requests_by_status[0]), 1); /* 2xx */
    ASSERT_EQ(atomic_load(&m.requests_by_status[2]), 1); /* 4xx */
    ASSERT_EQ(atomic_load(&m.requests_by_status[3]), 1); /* 5xx */
}

TEST(test_prom_render)
{
    PromMetrics m;
    prom_init(&m);
    prom_record_request(&m, 200, 1000);

    char buf[8192];
    int n = prom_render(&m, buf, sizeof(buf));
    ASSERT(n > 0);
    ASSERT(strstr(buf, "alb_requests_total 1") != NULL);
    ASSERT(strstr(buf, "alb_request_duration_seconds") != NULL);
}

TEST(test_prom_gauges)
{
    PromMetrics m;
    prom_init(&m);

    prom_conn_open(&m);
    prom_conn_open(&m);
    ASSERT_EQ(atomic_load(&m.active_connections), 2);
    prom_conn_close(&m);
    ASSERT_EQ(atomic_load(&m.active_connections), 1);
}

/* ================================================================== */
/* Main                                                                */
/* ================================================================== */
int main(void)
{
    printf("\n=== smart-alb unit tests ===\n\n");

    printf("HTTP Parser:\n");
    RUN(test_parse_get_request);
    RUN(test_parse_post_request);
    RUN(test_parse_incomplete);
    RUN(test_parse_response);
    RUN(test_parse_chunked_response);
    RUN(test_build_forwarded_request);
    RUN(test_header_case_insensitive);

    printf("\nCircuit Breaker:\n");
    RUN(test_circuit_starts_closed);
    RUN(test_circuit_trips_after_threshold);
    RUN(test_circuit_recovers_after_timeout);
    RUN(test_circuit_success_resets_failures);

    printf("\nRate Limiter:\n");
    RUN(test_rate_limiter_allows_within_burst);
    RUN(test_rate_limiter_per_ip);
    RUN(test_rate_limiter_disabled);

    printf("\nConnection Pool:\n");
    RUN(test_conn_pool_put_get);
    RUN(test_conn_pool_miss);
    RUN(test_conn_pool_per_host_limit);

    printf("\nRoute Table:\n");
    RUN(test_route_exact_host_match);
    RUN(test_route_path_prefix_longest_match);
    RUN(test_route_wildcard_host);
    RUN(test_route_sticky_config);
    RUN(test_route_add_remove);
    RUN(test_route_update);
    RUN(test_route_export_json);

    printf("\nPrometheus Metrics:\n");
    RUN(test_prom_counters);
    RUN(test_prom_render);
    RUN(test_prom_gauges);

    printf("\n─────────────────────────────────────\n");
    printf("  %d tests run, %d passed, %d failed\n\n",
           g_tests_run, g_tests_passed, g_tests_failed);

    return g_tests_failed > 0 ? 1 : 0;
}
