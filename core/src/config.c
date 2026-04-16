#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "config.h"
#include "alb.h"
#include "cJSON.h"

void config_set_defaults(AlbConfig *cfg) {
    memset(cfg, 0, sizeof(*cfg));
    cfg->listen_port  = 8080;
    cfg->metrics_port = 9090;
    strncpy(cfg->etcd.endpoints[0], "http://localhost:2379", MAX_ENDPOINT_LEN - 1);
    cfg->etcd.endpoint_count = 1;
    strncpy(cfg->etcd.prefix, "/alb", sizeof(cfg->etcd.prefix) - 1);
    cfg->routing.cpu_weight        = 0.6;
    cfg->routing.mem_weight        = 0.4;
    cfg->routing.scale_threshold   = 0.75;
    cfg->routing.scale_in_threshold = 0.30;
    cfg->routing.eval_intervals    = 3;
    cfg->routing.ramp_duration_sec = RAMP_DURATION_SEC;
    cfg->scaler.scale_out_cooldown_sec = 120;
    cfg->scaler.scale_in_cooldown_sec  = 120;
    cfg->scaler.drain_window_sec       = 30;
    cfg->scaler.min_containers         = 1;
    cfg->timing.push_interval_sec    = PUSH_INTERVAL_SEC;
    cfg->timing.lease_ttl_sec        = LEASE_TTL_SEC;
    cfg->timing.monitor_interval_sec = 5;
}

static const char *str_or(cJSON *obj, const char *key, const char *def) {
    cJSON *v = cJSON_GetObjectItemCaseSensitive(obj, key);
    return (cJSON_IsString(v) && v->valuestring) ? v->valuestring : def;
}
static double dbl_or(cJSON *obj, const char *key, double def) {
    cJSON *v = cJSON_GetObjectItemCaseSensitive(obj, key);
    return cJSON_IsNumber(v) ? v->valuedouble : def;
}
static int int_or(cJSON *obj, const char *key, int def) {
    cJSON *v = cJSON_GetObjectItemCaseSensitive(obj, key);
    return cJSON_IsNumber(v) ? (int)v->valuedouble : def;
}

int config_load(const char *path, AlbConfig *cfg) {
    config_set_defaults(cfg);
    FILE *f = fopen(path, "r");
    if (!f) { LOG_WARN("Config file %s not found — using defaults", path); return 0; }
    fseek(f, 0, SEEK_END); long sz = ftell(f); rewind(f);
    char *buf = malloc(sz + 1);
    fread(buf, 1, sz, f); buf[sz] = '\0'; fclose(f);
    cJSON *root = cJSON_Parse(buf); free(buf);
    if (!root) { LOG_ERROR("JSON parse error in %s", path); return -1; }

    cfg->listen_port  = int_or(root, "listen_port",  cfg->listen_port);
    cfg->metrics_port = int_or(root, "metrics_port", cfg->metrics_port);

    cJSON *etcd = cJSON_GetObjectItem(root, "etcd");
    if (etcd) {
        cJSON *eps = cJSON_GetObjectItem(etcd, "endpoints");
        if (cJSON_IsArray(eps)) {
            cfg->etcd.endpoint_count = 0;
            cJSON *ep; cJSON_ArrayForEach(ep, eps) {
                if (cfg->etcd.endpoint_count >= MAX_ETCD_ENDPOINTS) break;
                if (cJSON_IsString(ep))
                    strncpy(cfg->etcd.endpoints[cfg->etcd.endpoint_count++],
                            ep->valuestring, MAX_ENDPOINT_LEN - 1);
            }
        }
        strncpy(cfg->etcd.prefix, str_or(etcd, "prefix", cfg->etcd.prefix),
                sizeof(cfg->etcd.prefix) - 1);
    }

    cJSON *routing = cJSON_GetObjectItem(root, "routing");
    if (routing) {
        cfg->routing.cpu_weight        = dbl_or(routing, "cpu_weight",        cfg->routing.cpu_weight);
        cfg->routing.mem_weight        = dbl_or(routing, "mem_weight",        cfg->routing.mem_weight);
        cfg->routing.scale_threshold   = dbl_or(routing, "scale_threshold",   cfg->routing.scale_threshold);
        cfg->routing.scale_in_threshold = dbl_or(routing, "scale_in_threshold", cfg->routing.scale_in_threshold);
        cfg->routing.eval_intervals    = int_or(routing, "eval_intervals",    cfg->routing.eval_intervals);
        cfg->routing.ramp_duration_sec = int_or(routing, "ramp_duration_sec", cfg->routing.ramp_duration_sec);
    }

    cJSON *scaler = cJSON_GetObjectItem(root, "scaler");
    if (scaler) {
        strncpy(cfg->scaler.plugin_path, str_or(scaler, "plugin_path", ""), MAX_PATH_LEN - 1);
        strncpy(cfg->scaler.service_id,  str_or(scaler, "service_id",  ""), MAX_SERVICE_ID_LEN - 1);
        cfg->scaler.scale_out_cooldown_sec = int_or(scaler, "scale_out_cooldown_sec", cfg->scaler.scale_out_cooldown_sec);
        cfg->scaler.scale_in_cooldown_sec  = int_or(scaler, "scale_in_cooldown_sec",  cfg->scaler.scale_in_cooldown_sec);
        cfg->scaler.drain_window_sec       = int_or(scaler, "drain_window_sec",       cfg->scaler.drain_window_sec);
        cfg->scaler.min_containers         = int_or(scaler, "min_containers",         cfg->scaler.min_containers);
        cJSON *pcfg = cJSON_GetObjectItem(scaler, "plugin_config");
        if (pcfg) {
            char *s = cJSON_PrintUnformatted(pcfg);
            if (s) { strncpy(cfg->scaler.plugin_config, s, MAX_PLUGIN_CFG_LEN - 1); cJSON_free(s); }
        }
    }

    cJSON *timing = cJSON_GetObjectItem(root, "timing");
    if (timing) {
        cfg->timing.push_interval_sec    = int_or(timing, "push_interval_sec",    cfg->timing.push_interval_sec);
        cfg->timing.lease_ttl_sec        = int_or(timing, "lease_ttl_sec",        cfg->timing.lease_ttl_sec);
        cfg->timing.monitor_interval_sec = int_or(timing, "monitor_interval_sec", cfg->timing.monitor_interval_sec);
    }

    cJSON *admin = cJSON_GetObjectItem(root, "admin");
    if (admin) {
        strncpy(cfg->admin.token, str_or(admin, "token", ""), sizeof(cfg->admin.token) - 1);
    }

    cJSON_Delete(root);

    /* Environment variable override for admin token (takes precedence) */
    const char *env_token = getenv("ALB_ADMIN_TOKEN");
    if (env_token && env_token[0])
        strncpy(cfg->admin.token, env_token, sizeof(cfg->admin.token) - 1);

    return 0;
}

void config_print(const AlbConfig *cfg) {
    LOG_INFO("Config: listen=%d metrics=%d", cfg->listen_port, cfg->metrics_port);
    for (int i = 0; i < cfg->etcd.endpoint_count; i++)
        LOG_INFO("  etcd[%d]=%s", i, cfg->etcd.endpoints[i]);
    LOG_INFO("  routing: cpu_w=%.2f mem_w=%.2f threshold=%.2f intervals=%d ramp=%ds",
             cfg->routing.cpu_weight, cfg->routing.mem_weight,
             cfg->routing.scale_threshold, cfg->routing.eval_intervals,
             cfg->routing.ramp_duration_sec);
    if (cfg->scaler.plugin_path[0])
        LOG_INFO("  scaler: plugin=%s service=%s", cfg->scaler.plugin_path, cfg->scaler.service_id);
    LOG_INFO("  admin: auth %s", cfg->admin.token[0] ? "ENABLED" : "DISABLED (no token set)");
}
