#pragma once
#include "alb.h"
#include "config.h"

int  router_init(const AlbConfig *cfg);
void router_destroy(void);

/* Select upstream for the given service. NULL service = any.
 * If sticky_id is non-NULL, prefer the container with that id. */
int  router_select(const char *service, const char *sticky_id,
                   char *host, int *port, char *container_id);

void router_inc_inflight(const char *host, int port);
void router_dec_inflight(const char *host, int port);
