#pragma once
#include <stddef.h>
#define MALLOC_CAP_8BIT 0
static size_t shim_heap = 100000;
static inline size_t heap_caps_get_free_size(int c) { (void)c; return shim_heap; }
