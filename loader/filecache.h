#pragma once
#include <stdint.h>
void cache_start(void);
int cache_get(const char *path, uint32_t at, void *to, uint32_t size);
void cache_put(const char *path, uint32_t at, const void *from, uint32_t size);
const char *cache_doing(void);
