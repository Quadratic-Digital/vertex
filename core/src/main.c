#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <pthread.h>
#include <unistd.h>
#include <stdarg.h>
#include <time.h>

#include "alb.h"
#include "config.h"
#include "state.h"
#include "router.h"
#include "services.h"
#include "plugin.h"
#include "route_table.h"
#include "healthcheck.h"
#include "admin.h"
#include "cJSON.h"

static volatile int g_running = 1;
static volatile int g_reload  = 0;
static AlbConfig    g_cfg;
static ScalerPlugin *g_plugin = NULL;
static const char  *g_config_path = "config/alb.json";

/* Live-editable config values (updated by admin API) */
double      g_live_scale_threshold    = 0.75;
double      g_live_scale_in_threshold = 0.30;
const char *g_live_service_id         = "";

ScalerPlugin *alb_active_plugin(void) { return g_plugin; }

void alb_log(const char *level, const char *file, int line,
             const char *fmt, ...) {
    time_t now = time(NULL);
    struct tm *t = gmtime(&now);
    char ts[32];
    strftime(ts, sizeof(ts), "%Y-%m-%dT%H:%M:%SZ", t);
    const char *f = strrchr(file, '/');
    f = f ? f + 1 : file;
    fprintf(stderr, "%s [%s] %s:%d  ", ts, level, f, line);
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
}

static void on_signal(int sig) {
    if (sig == SIGTERM || sig == SIGINT) {
        LOG_INFO("Caught signal %d — initiating graceful shutdown", sig);
        g_running = 0;
    } else if (sig == SIGHUP) {
        LOG_INFO("Caught SIGHUP — scheduling config reload");
        g_reload = 1;
    }
}

/* Exposed to other modules */
volatile int *alb_running_flag(void) { return &g_running; }

static void *proxy_thread(void *arg)     { (void)arg; proxy_run();     return NULL; }
static void *ingestion_thread(void *arg) { (void)arg; ingestion_run(); return NULL; }
static void *monitor_thread(void *arg)   { (void)arg; monitor_run();   return NULL; }

/* ------------------------------------------------------------------ */
/* Load routes from config file                                        */
/* ------------------------------------------------------------------ */
static void load_routes_from_config(const char *path)
{
    FILE *f = fopen(path, "r");
    if (!f) return;
    fseek(f, 0, SEEK_END); long sz = ftell(f); rewind(f);
    char *buf = malloc(sz + 1);
    if (!buf) { fclose(f); return; }
    size_t nr = fread(buf, 1, sz, f);
    buf[nr] = '\0';
    fclose(f);

    cJSON *root = cJSON_Parse(buf);
    free(buf);
    if (!root) return;

    cJSON *routes = cJSON_GetObjectItem(root, "routes");
    if (routes) {
        char *routes_str = cJSON_PrintUnformatted(routes);
        if (routes_str) {
            rt_load_json(&g_route_table, routes_str);
            free(routes_str);
        }
    }

    cJSON *def = cJSON_GetObjectItemCaseSensitive(root, "default_service");
    if (cJSON_IsString(def))
        strncpy(g_route_table.default_service, def->valuestring,
                RT_MAX_SVC_LEN - 1);

    cJSON_Delete(root);
}

/* ------------------------------------------------------------------ */
/* SIGHUP reload handler                                               */
/* ------------------------------------------------------------------ */
static void do_reload(void)
{
    LOG_INFO("Reloading config from %s", g_config_path);

    AlbConfig new_cfg;
    if (config_load(g_config_path, &new_cfg) != 0) {
        LOG_ERROR("Reload failed — keeping current config");
        return;
    }

    /* Update live thresholds */
    g_live_scale_threshold    = new_cfg.routing.scale_threshold;
    g_live_scale_in_threshold = new_cfg.routing.scale_in_threshold;

    /* Reload routes */
    load_routes_from_config(g_config_path);

    LOG_INFO("Config reloaded successfully");
}

/* ------------------------------------------------------------------ */
/* Main                                                                */
/* ------------------------------------------------------------------ */
int main(int argc, char *argv[]) {
    if (argc >= 2) g_config_path = argv[1];

    LOG_INFO("smart-alb %s starting", ALB_VERSION);

    if (config_load(g_config_path, &g_cfg) != 0) {
        LOG_ERROR("Failed to load config from %s", g_config_path); return 1;
    }
    config_print(&g_cfg);

    /* Set live config values */
    g_live_scale_threshold    = g_cfg.routing.scale_threshold;
    g_live_scale_in_threshold = g_cfg.routing.scale_in_threshold;
    g_live_service_id         = g_cfg.scaler.service_id;

    /* Admin auth */
    admin_set_token(g_cfg.admin.token);

    struct sigaction sa = {0};
    sa.sa_handler = on_signal;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT,  &sa, NULL);
    sigaction(SIGHUP,  &sa, NULL);
    signal(SIGPIPE, SIG_IGN);

    /* Route table */
    rt_init(&g_route_table);
    load_routes_from_config(g_config_path);

    if (state_init(&g_cfg)     != 0) { LOG_ERROR("state_init failed");     return 1; }
    if (router_init(&g_cfg)    != 0) { LOG_ERROR("router_init failed");    return 1; }
    if (ingestion_init(&g_cfg) != 0) { LOG_ERROR("ingestion_init failed"); return 1; }
    if (proxy_init(&g_cfg)     != 0) { LOG_ERROR("proxy_init failed");     return 1; }

    if (g_cfg.scaler.plugin_path[0] != '\0') {
        g_plugin = alb_plugin_load(g_cfg.scaler.plugin_path);
        if (g_plugin && g_plugin->init(g_cfg.scaler.plugin_config) != 0) {
            alb_plugin_unload(g_plugin); g_plugin = NULL;
        }
        if (g_plugin) LOG_INFO("Loaded scaler plugin: %s", g_plugin->name);
    }

    if (monitor_init(&g_cfg) != 0) { LOG_ERROR("monitor_init failed"); return 1; }

    /* Active health checks */
    if (healthcheck_init(&g_cfg) != 0)
        LOG_WARN("Health check init failed — running without active checks");

    pthread_t t_proxy, t_ingestion, t_monitor;
    pthread_create(&t_proxy,     NULL, proxy_thread,     NULL);
    pthread_create(&t_ingestion, NULL, ingestion_thread, NULL);
    pthread_create(&t_monitor,   NULL, monitor_thread,   NULL);

    LOG_INFO("ALB listening on port %d (proxy), %d (metrics/admin)",
             g_cfg.listen_port, g_cfg.metrics_port);

    while (g_running) {
        sleep(1);
        if (g_reload) {
            g_reload = 0;
            do_reload();
        }
    }

    LOG_INFO("Shutting down");
    healthcheck_destroy();
    monitor_destroy(); proxy_destroy(); ingestion_destroy();
    router_destroy(); state_destroy(); rt_destroy(&g_route_table);
    if (g_plugin) { g_plugin->destroy(); alb_plugin_unload(g_plugin); }
    pthread_join(t_monitor, NULL);
    pthread_join(t_ingestion, NULL);
    pthread_join(t_proxy, NULL);
    LOG_INFO("Shutdown complete");
    return 0;
}
