#pragma once

#define MAX_ETCD_ENDPOINTS  5
#define MAX_ENDPOINT_LEN    256
#define MAX_PATH_LEN        512
#define MAX_SERVICE_ID_LEN  256
#define MAX_PLUGIN_CFG_LEN  4096

typedef struct {
    int  listen_port;
    int  metrics_port;
    struct {
        char endpoints[MAX_ETCD_ENDPOINTS][MAX_ENDPOINT_LEN];
        int  endpoint_count;
        char prefix[64];
    } etcd;
    struct {
        double cpu_weight;
        double mem_weight;
        double scale_threshold;
        double scale_in_threshold;
        int    eval_intervals;
        int    ramp_duration_sec;
    } routing;
    struct {
        char plugin_path[MAX_PATH_LEN];
        char service_id[MAX_SERVICE_ID_LEN];
        char plugin_config[MAX_PLUGIN_CFG_LEN];
        int  scale_out_cooldown_sec;
        int  scale_in_cooldown_sec;
        int  drain_window_sec;
        int  min_containers;
    } scaler;
    struct {
        int push_interval_sec;
        int lease_ttl_sec;
        int monitor_interval_sec;
    } timing;
    struct {
        int  enabled;
        char cert_path[MAX_PATH_LEN];
        char key_path[MAX_PATH_LEN];
        char ca_path[MAX_PATH_LEN];
    } tls;
    struct {
        char token[256];        /* Bearer token for /admin/* endpoints */
    } admin;
} AlbConfig;

int  config_load(const char *path, AlbConfig *cfg);
void config_set_defaults(AlbConfig *cfg);
void config_print(const AlbConfig *cfg);
