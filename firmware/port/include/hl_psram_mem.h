/* HomeLink-616 p7.5: counters of port/hl_psram_mem.c (PSRAM builds). Cumulative since boot; bytes are requested sizes. */
#pragma once
#include <stdint.h>

struct hl_psram_mem_stats {
    uint32_t napt_max;             /* IP_NAPT_MAX of this build */
    uint32_t lwip_psram_allocs;    /* mem_calloc() served from PSRAM (the NAPT table) */
    uint32_t lwip_psram_bytes;
    uint32_t lwip_psram_frees;
    uint32_t lwip_psram_fail;      /* PSRAM had no block: fell back to the Wi-Fi pool */
    uint32_t malloc_min;           /* 0 = large-malloc policy not built in (no HL_PSMALLOC) */
    uint32_t malloc_psram_allocs;  /* plain kmalloc() served from PSRAM */
    uint32_t malloc_psram_bytes;
    uint32_t malloc_psram_largest;
    uint32_t malloc_psram_fail;    /* PSRAM had no block: fell back to the SDK order */
};

void hl_psram_mem_get(struct hl_psram_mem_stats *out);
