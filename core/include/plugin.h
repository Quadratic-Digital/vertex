#pragma once

typedef struct {
    const char *name;
    int  (*init)      (const char *config_json);
    int  (*scale_out) (const char *service_id, int count);
    int  (*scale_in)  (const char *task_id);
    int  (*drain)     (const char *task_id, int drain_window_sec);
    void (*destroy)   (void);
} ScalerPlugin;

ScalerPlugin *alb_plugin_load(const char *path);
void alb_plugin_unload(ScalerPlugin *plugin);
