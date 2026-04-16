#pragma once
#include "config.h"

int  ingestion_init(const AlbConfig *cfg);
void ingestion_destroy(void);
int  ingestion_run(void);

int  proxy_init(const AlbConfig *cfg);
void proxy_destroy(void);
int  proxy_run(void);

int  monitor_init(const AlbConfig *cfg);
void monitor_destroy(void);
int  monitor_run(void);
