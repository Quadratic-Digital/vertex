#pragma once

#include "config.h"

/* Start the active health check thread.
 * Periodically GET /healthz on each upstream container.
 * Sets container.health_ok = 0 on failure, 1 on success. */
int  healthcheck_init(const AlbConfig *cfg);
void healthcheck_destroy(void);
