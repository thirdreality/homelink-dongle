/*
 * HomeLink-616 p7.5 (B1 / CONFIG_PSRAM builds only): keep internal RAM for what must live there, SDK untouched.
 *
 * 1. lwIP NAPT table in PSRAM (always on in a PSRAM build).
 *    ip4_napt.c takes its two tables with mem_calloc(). lwipopts_user.h maps all lwIP memory to the Wi-Fi IOB pool
 *    (WRAM, fixed-size buffers), so the table competed with packet buffers there and could not be larger than one
 *    IOB buffer. The app links with -Wl,--wrap=mem_calloc -Wl,--wrap=mem_free: a mem_calloc() of
 *    HL_LWIP_PSRAM_MIN bytes or more comes from the PSRAM heap, and mem_free() returns a PSRAM pointer to that
 *    heap instead of handing it to the IOB pool. Everything else goes to the real functions unchanged.
 *    In this SDK the only mem_calloc() caller outside mem.c is ip4_napt.c (NAPT table, port-map table).
 *    The table is only touched from tcpip_thread (ip4 input/forward and the NAPT timer), never from an ISR.
 *
 * 2. Large plain mallocs prefer PSRAM (only with `make ... HL_PSMALLOC=1`, CONFIG_HL_PSMALLOC).
 *    newlib malloc/calloc (mbedTLS records, Noise session buffers, cJSON, C++ new) call kmalloc() with no heap in
 *    the flags; board.c's order is OCRAM, PSRAM, WRAM, so they fill OCRAM first and task stacks, which can only
 *    live in OCRAM/WRAM, then find no block. With -Wl,--wrap=kmalloc a request with no explicit heap and at least
 *    HL_PSMALLOC_MIN bytes tries the PSRAM heap first and falls back to the SDK order. Requests that name a heap
 *    (FreeRTOS objects through __wrap_pvPortMalloc, the heap_caps shim, the Wi-Fi pool) are passed through.
 *    NOT covered: krealloc() and kmemalign() (their internal kmalloc calls sit in mm.c and are not wrapped).
 *    UNVERIFIED until a board round: a driver that needs such a buffer in internal RAM would misbehave. mbedTLS
 *    runs in software here (the *_USE_HW switches are off in defconfig), so TLS buffers have no DMA constraint.
 */
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "mm.h"
#include "lwip/opt.h"
#include "lwip/mem.h"
#include "hl_psram_mem.h"

#define HL_PSRAM_BASE 0x88000000u
#define HL_PSRAM_SIZE (4u * 1024u * 1024u)

#ifndef HL_LWIP_PSRAM_MIN
#define HL_LWIP_PSRAM_MIN 2048u
#endif
#ifndef HL_PSMALLOC_MIN
#define HL_PSMALLOC_MIN 1024u
#endif

static struct hl_psram_mem_stats s_st;

static int in_psram(const void *p) {
    uintptr_t a = (uintptr_t)p;
    return a >= HL_PSRAM_BASE && a < HL_PSRAM_BASE + HL_PSRAM_SIZE;
}

void hl_psram_mem_get(struct hl_psram_mem_stats *out) {
    *out = s_st;
#ifdef CONFIG_HL_PSMALLOC
    out->malloc_min = HL_PSMALLOC_MIN;
#else
    out->malloc_min = 0;
#endif
    out->napt_max = IP_NAPT_MAX;
}

/* ---- 1. lwIP mem_calloc / mem_free ---- */
void *__real_mem_calloc(mem_size_t count, mem_size_t size);
void __real_mem_free(void *mem);
void *__wrap_mem_calloc(mem_size_t count, mem_size_t size);
void __wrap_mem_free(void *mem);

void *__wrap_mem_calloc(mem_size_t count, mem_size_t size) {
    size_t n = (size_t)count * (size_t)size;
    if (n >= HL_LWIP_PSRAM_MIN) {
        void *p = kmalloc(n, MM_FLAG_HEAP_PSRAM_0);
        if (p != NULL) {
            memset(p, 0, n);
            s_st.lwip_psram_allocs++;
            s_st.lwip_psram_bytes += (uint32_t)n;
            return p;
        }
        s_st.lwip_psram_fail++;
    }
    return __real_mem_calloc(count, size);
}

void __wrap_mem_free(void *mem) {
    if (mem != NULL && in_psram(mem)) {
        s_st.lwip_psram_frees++;
        kfree(mem);
        return;
    }
    __real_mem_free(mem);
}

/* ---- 2. large plain mallocs prefer PSRAM ---- */
#ifdef CONFIG_HL_PSMALLOC
void *__real_kmalloc(size_t size, uint32_t flags);
void *__wrap_kmalloc(size_t size, uint32_t flags);

void *__wrap_kmalloc(size_t size, uint32_t flags) {
    if ((flags & MM_FLAG_HEAP_MASK) == MM_FLAG_HEAP_ANY && size >= HL_PSMALLOC_MIN) {
        void *p = __real_kmalloc(size, flags | MM_FLAG_HEAP_PSRAM_0);
        if (p != NULL) {
            s_st.malloc_psram_allocs++;
            s_st.malloc_psram_bytes += (uint32_t)size;
            if (size > s_st.malloc_psram_largest) s_st.malloc_psram_largest = (uint32_t)size;
            return p;
        }
        s_st.malloc_psram_fail++;
    }
    return __real_kmalloc(size, flags);
}
#endif
