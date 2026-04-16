/*
 * core/src/plugin.c — Dynamic plugin loader
 *
 * dlopen(path) → dlsym("alb_plugin_init") → call → ScalerPlugin*
 * alb_plugin_unload() → dlclose()
 */

#include <stdio.h>
#include <dlfcn.h>
#include "alb.h"
#include "plugin.h"

typedef ScalerPlugin *(*PluginInitFn)(void);

/* File-scope handle for the single active plugin */
static void *s_dl_handle = NULL;

ScalerPlugin *alb_plugin_load(const char *path)
{
    void *handle = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (!handle) {
        LOG_ERROR("dlopen(%s): %s", path, dlerror());
        return NULL;
    }

    dlerror(); /* clear */
    PluginInitFn init_fn = (PluginInitFn)dlsym(handle, "alb_plugin_init");
    const char *err = dlerror();
    if (err) {
        LOG_ERROR("dlsym(alb_plugin_init): %s", err);
        dlclose(handle);
        return NULL;
    }

    ScalerPlugin *plugin = init_fn();
    if (!plugin) {
        LOG_ERROR("alb_plugin_init() returned NULL");
        dlclose(handle);
        return NULL;
    }

    /* For simplicity we support one plugin at a time. */
    s_dl_handle = handle;

    LOG_INFO("Plugin loaded: %s from %s", plugin->name, path);
    return plugin;
}

void alb_plugin_unload(ScalerPlugin *plugin)
{
    (void)plugin;
    if (s_dl_handle) {
        dlclose(s_dl_handle);
        s_dl_handle = NULL;
    }
}
