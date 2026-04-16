#pragma once
#include "alb.h"
#include "config.h"
#include <stdint.h>

int  state_init(const AlbConfig *cfg);
void state_destroy(void);
int  state_upsert(const Container *c);
int  state_set_draining(const char *container_id);
int  state_remove(const char *container_id);
const ContainerPool *state_pool_acquire(void);
void                 state_pool_release(void);
int  state_is_leader(void);
int  state_log_scale_event(const char *direction, const char *service_id, int delta);
