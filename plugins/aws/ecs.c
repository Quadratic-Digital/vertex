/*
 * plugins/aws/ecs.c — AWS ECS scaler adapter
 *
 * Config: { region, cluster, access_key, secret_key }
 * Uses aws CLI subprocess (popen) — works with IAM roles when no
 * explicit keys are provided.
 *
 * scale_out: describe-services → desiredCount+n → update-service
 * scale_in:  stop-task
 * drain:     sleep(drain_window_sec) — ECS handles deregistration natively
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "alb.h"
#include "plugin.h"
#include "cJSON.h"

static struct {
    char region[64];
    char cluster[256];
    char access_key[128];
    char secret_key[256];
} g_ecs;

/* ------------------------------------------------------------------ */
/* Run an aws CLI command, return stdout as heap string (caller frees) */
/* ------------------------------------------------------------------ */
static char *aws_cmd(const char *cmd)
{
    char full_cmd[2048];
    if (g_ecs.access_key[0] && g_ecs.secret_key[0])
        snprintf(full_cmd, sizeof(full_cmd),
                 "AWS_ACCESS_KEY_ID=%s AWS_SECRET_ACCESS_KEY=%s "
                 "AWS_DEFAULT_REGION=%s %s 2>/dev/null",
                 g_ecs.access_key, g_ecs.secret_key, g_ecs.region, cmd);
    else
        snprintf(full_cmd, sizeof(full_cmd),
                 "AWS_DEFAULT_REGION=%s %s 2>/dev/null",
                 g_ecs.region, cmd);

    FILE *fp = popen(full_cmd, "r");
    if (!fp) return NULL;

    size_t cap = 4096, len = 0;
    char *buf = malloc(cap);
    if (!buf) { pclose(fp); return NULL; }

    while (!feof(fp)) {
        if (len + 256 > cap) {
            cap *= 2;
            char *tmp = realloc(buf, cap);
            if (!tmp) { free(buf); pclose(fp); return NULL; }
            buf = tmp;
        }
        size_t n = fread(buf + len, 1, 255, fp);
        len += n;
    }
    buf[len] = '\0';

    int rc = pclose(fp);
    if (rc != 0) {
        free(buf);
        return NULL;
    }
    return buf;
}

/* ------------------------------------------------------------------ */
/* Get current desiredCount                                            */
/* ------------------------------------------------------------------ */
static int get_desired_count(const char *service_id)
{
    char cmd[512];
    snprintf(cmd, sizeof(cmd),
             "aws ecs describe-services --cluster %s --services %s "
             "--output json",
             g_ecs.cluster, service_id);

    char *out = aws_cmd(cmd);
    if (!out) return -1;

    cJSON *root = cJSON_Parse(out);
    free(out);
    if (!root) return -1;

    int desired = -1;
    cJSON *svcs = cJSON_GetObjectItemCaseSensitive(root, "services");
    if (cJSON_IsArray(svcs) && cJSON_GetArraySize(svcs) > 0) {
        cJSON *svc = cJSON_GetArrayItem(svcs, 0);
        cJSON *dc  = cJSON_GetObjectItemCaseSensitive(svc, "desiredCount");
        if (cJSON_IsNumber(dc))
            desired = (int)dc->valuedouble;
    }

    cJSON_Delete(root);
    return desired;
}

/* ------------------------------------------------------------------ */
/* Plugin interface                                                    */
/* ------------------------------------------------------------------ */
static int ecs_init(const char *config_json)
{
    memset(&g_ecs, 0, sizeof(g_ecs));
    strncpy(g_ecs.region, "us-east-1", sizeof(g_ecs.region) - 1);

    if (!config_json || !config_json[0]) {
        LOG_ERROR("ECS: empty plugin config");
        return -1;
    }

    cJSON *root = cJSON_Parse(config_json);
    if (!root) { LOG_ERROR("ECS: config parse error"); return -1; }

    cJSON *v;
    v = cJSON_GetObjectItemCaseSensitive(root, "region");
    if (cJSON_IsString(v)) strncpy(g_ecs.region, v->valuestring, sizeof(g_ecs.region)-1);

    v = cJSON_GetObjectItemCaseSensitive(root, "cluster");
    if (cJSON_IsString(v)) strncpy(g_ecs.cluster, v->valuestring, sizeof(g_ecs.cluster)-1);

    v = cJSON_GetObjectItemCaseSensitive(root, "access_key");
    if (cJSON_IsString(v)) strncpy(g_ecs.access_key, v->valuestring, sizeof(g_ecs.access_key)-1);

    v = cJSON_GetObjectItemCaseSensitive(root, "secret_key");
    if (cJSON_IsString(v)) strncpy(g_ecs.secret_key, v->valuestring, sizeof(g_ecs.secret_key)-1);

    cJSON_Delete(root);

    if (!g_ecs.cluster[0]) {
        LOG_ERROR("ECS: missing cluster in config");
        return -1;
    }

    LOG_INFO("ECS plugin init: region=%s cluster=%s", g_ecs.region, g_ecs.cluster);
    return 0;
}

static int ecs_scale_out(const char *service_id, int count)
{
    int current = get_desired_count(service_id);
    if (current < 0) {
        LOG_ERROR("ECS: failed to get desiredCount for %s", service_id);
        return -1;
    }

    int desired = current + count;
    char cmd[512];
    snprintf(cmd, sizeof(cmd),
             "aws ecs update-service --cluster %s --service %s "
             "--desired-count %d --output json",
             g_ecs.cluster, service_id, desired);

    char *out = aws_cmd(cmd);
    if (!out) {
        LOG_ERROR("ECS: update-service failed for %s", service_id);
        return -1;
    }
    free(out);

    LOG_INFO("ECS: scaled %s from %d to %d", service_id, current, desired);
    return 0;
}

static int ecs_scale_in(const char *task_id)
{
    char cmd[512];
    snprintf(cmd, sizeof(cmd),
             "aws ecs stop-task --cluster %s --task %s --output json",
             g_ecs.cluster, task_id);

    char *out = aws_cmd(cmd);
    if (!out) {
        LOG_ERROR("ECS: stop-task failed for %s", task_id);
        return -1;
    }
    free(out);

    LOG_INFO("ECS: stopped task %s", task_id);
    return 0;
}

static int ecs_drain(const char *task_id, int drain_window_sec)
{
    /* ECS handles deregistration natively; just wait */
    LOG_INFO("ECS: draining %s for %ds", task_id, drain_window_sec);
    sleep((unsigned)drain_window_sec);
    return 0;
}

static void ecs_destroy(void)
{
    LOG_INFO("ECS plugin destroyed");
}

/* ------------------------------------------------------------------ */
/* Export                                                               */
/* ------------------------------------------------------------------ */
static ScalerPlugin g_plugin = {
    .name      = "aws-ecs",
    .init      = ecs_init,
    .scale_out = ecs_scale_out,
    .scale_in  = ecs_scale_in,
    .drain     = ecs_drain,
    .destroy   = ecs_destroy,
};

ScalerPlugin *alb_plugin_init(void) { return &g_plugin; }
