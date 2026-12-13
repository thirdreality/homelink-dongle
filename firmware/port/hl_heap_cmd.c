/*
 * p6.2 TEST-ONLY shell command (remove for production, with hl_pair confirm / hl_net dns / hl_cloud):
 *   hl_heap            -> OCRAM / WRAM free + largest block, Wi-Fi reserve
 *   hl_heap task <B>   -> create a throw-away task with a <B>-byte stack through hl_task_create_guarded() (heap
 *                         path, no static slot); the task prints where its stack lives (OCRAM or WRAM) and exits.
 * Board proof for the pvPortMalloc wrap: on p6.1 (OCRAM-only) any stack bigger than OCRAM's largest block was
 * refused or hit the malloc-failed hook; on p6.2 it must land in WRAM when OCRAM has no block for it.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "FreeRTOS.h"
#include "task.h"
#include "mm.h"
#include "shell.h"
#include "hl_heap_guard.h"
#ifdef CONFIG_PSRAM
#include "hl_psram_mem.h"
#include "hl_tls_park.h"
void wl80211_mac_rx_flow_dump(void); /* Wi-Fi library: prints "[RX_FC] buf: <free>/<total> free, flow ON|OFF" */
#endif

extern uint8_t __HeapBase[], __HeapLimit[];
extern uint8_t _heap_wifi_start[], _heap_wifi_size[];

static const char *where(uintptr_t a) {
    if (a >= (uintptr_t)__HeapBase && a < (uintptr_t)__HeapLimit) return "OCRAM";
    uintptr_t ws = (uintptr_t)_heap_wifi_start;
    if (a >= ws && a < ws + (uintptr_t)_heap_wifi_size) return "WRAM";
    return "other";
}

static void print_heaps(const char *tag) {
    printf("[heap] %s: ocram_free=%u ocram_largest=%u wram_free=%u wram_largest=%u wram_reserve=%u\r\n", tag,
           (unsigned)kfree_size(MM_HEAP_OCRAM_0), (unsigned)kmax_free_size(MM_HEAP_OCRAM_0),
           (unsigned)kfree_size(MM_HEAP_WRAM_0), (unsigned)kmax_free_size(MM_HEAP_WRAM_0),
           (unsigned)HL_GUARD_WRAM_RESERVE);
#ifdef CONFIG_PSRAM
    printf("[heap] %s: psram_free=%u psram_largest=%u\r\n", tag, (unsigned)kfree_size(MM_HEAP_PSRAM_0),
           (unsigned)kmax_free_size(MM_HEAP_PSRAM_0));
    struct hl_psram_mem_stats st;
    hl_psram_mem_get(&st);
    printf("[heap] %s: napt_max=%u lwip_in_psram: allocs=%u bytes=%u frees=%u fail=%u\r\n", tag, (unsigned)st.napt_max,
           (unsigned)st.lwip_psram_allocs, (unsigned)st.lwip_psram_bytes, (unsigned)st.lwip_psram_frees,
           (unsigned)st.lwip_psram_fail);
    printf("[heap] %s: psmalloc min=%u (0=off) allocs=%u bytes=%u largest=%u fail=%u\r\n", tag,
           (unsigned)st.malloc_min, (unsigned)st.malloc_psram_allocs, (unsigned)st.malloc_psram_bytes,
           (unsigned)st.malloc_psram_largest, (unsigned)st.malloc_psram_fail);
    struct hl_tls_park_stats pk;
    hl_tls_park_get(&pk);
    printf("[heap] %s: tlspark on=%u cap=%u now=%u peak=%u bytes=%u calls=%u full=%u alloc_fail=%u\r\n", tag,
           (unsigned)pk.on, (unsigned)pk.cap, (unsigned)pk.now, (unsigned)pk.peak, (unsigned)pk.bytes,
           (unsigned)pk.calls, (unsigned)pk.full, (unsigned)pk.alloc_fail);
    wl80211_mac_rx_flow_dump();
#endif
}

#ifdef CONFIG_PSRAM
#include "bflb_mtimer.h"
/* P7 TEST ONLY, B1 first boot: `hl_heap psram [KB]` (default 256, 4..2048) takes a block from the PSRAM heap, checks
 * that it really lies in 0x88000000..+4 MB, writes and reads back two patterns, and times a 32-bit write pass and a
 * PSRAM->PSRAM memcpy. The SDK's own psram_rw_check() already ran 1 MB at boot; this checks the heap path and gives
 * a speed number for the tunnel buffers. Frees the block before returning. */
static void psram_test(long kb) {
    size_t n = (size_t)kb * 1024;
    uint32_t *p = kmalloc(n, MM_FLAG_HEAP_PSRAM_0);
    if (p == NULL) {
        printf("[heap] psram: kmalloc(%u) failed\r\n", (unsigned)n);
        return;
    }
    uintptr_t a = (uintptr_t)p;
    int in_psram = (a >= 0x88000000u && a + n <= 0x88000000u + 4u * 1024 * 1024);
    size_t words = n / 4, bad = 0;
    uint64_t t0 = bflb_mtimer_get_time_us();
    for (size_t i = 0; i < words; i++) p[i] = (uint32_t)(i * 2654435761u) ^ (uint32_t)a;
    uint64_t t1 = bflb_mtimer_get_time_us();
    for (size_t i = 0; i < words; i++) {
        if (p[i] != ((uint32_t)(i * 2654435761u) ^ (uint32_t)a)) bad++;
    }
    uint64_t t2 = bflb_mtimer_get_time_us();
    for (size_t i = 0; i < words; i++) p[i] = ~(uint32_t)i;
    for (size_t i = 0; i < words; i++) {
        if (p[i] != ~(uint32_t)i) bad++;
    }
    uint64_t t3 = bflb_mtimer_get_time_us();
    memcpy(p, p + words / 2, n / 2);
    uint64_t t4 = bflb_mtimer_get_time_us();
    unsigned wr = (unsigned)(t1 - t0), rd = (unsigned)(t2 - t1), cp = (unsigned)(t4 - t3);
    printf("[heap] psram: %u B at 0x%08x (%s) errors=%u write=%u us read+check=%u us memcpy(%u B)=%u us\r\n",
           (unsigned)n, (unsigned)a, in_psram ? "in PSRAM" : "NOT in PSRAM", (unsigned)bad, wr, rd,
           (unsigned)(n / 2), cp);
    if (wr && cp) {
        printf("[heap] psram: write ~%u KB/s, memcpy ~%u KB/s\r\n", (unsigned)((uint64_t)n * 1000000 / 1024 / wr),
               (unsigned)((uint64_t)(n / 2) * 1000000 / 1024 / cp));
    }
    printf("[heap] psram: %s\r\n", (bad == 0 && in_psram) ? "PASS" : "FAIL");
    kfree(p);
}
#endif

static void probe_task(void *arg) {
    volatile uint32_t marker = (uint32_t)(uintptr_t)arg;
    uintptr_t sp = (uintptr_t)&marker;
    printf("[heap] probe task running: stack bytes=%u sp=0x%08x in %s\r\n", (unsigned)marker, (unsigned)sp, where(sp));
    print_heaps("while probe runs");
    vTaskDelete(NULL);
}

static int hl_heap_cmd(int argc, char **argv) {
#ifdef CONFIG_PSRAM
    if (argc >= 2 && !strcmp(argv[1], "psram")) {
        long kb = argc >= 3 ? strtol(argv[2], NULL, 0) : 256;
        if (kb < 4 || kb > 2048) {
            printf("[heap] psram: KB 4..2048\r\n");
            return 0;
        }
        print_heaps("before");
        psram_test(kb);
        print_heaps("after");
        return 0;
    }
    if (argc >= 3 && !strcmp(argv[1], "park")) { /* p7.6 TEST ONLY: 0 = old behaviour, 1 = park (default) */
        hl_tls_park_set(strtol(argv[2], NULL, 0) != 0);
        print_heaps("now");
        return 0;
    }
#endif
    if (argc >= 3 && !strcmp(argv[1], "task")) {
        long n = strtol(argv[2], NULL, 0);
        if (n < 1024 || n > 32768) {
            printf("[heap] task: stack bytes 1024..32768\r\n");
            return 0;
        }
        print_heaps("before");
        size_t o = 0, w = 0, need = hl_heap_required_for_stack((size_t)n);
        int fits = hl_heap_fits(need, &o, &w);
        printf("[heap] task %ld B: need %u B per block, guard says %s (expect %s)\r\n", n, (unsigned)need,
               fits ? "fits" : "refuse", o >= need ? "OCRAM" : (fits ? "WRAM" : "-"));
        BaseType_t rc = hl_task_create_guarded(probe_task, "hl_probe", (size_t)n, (void *)(uintptr_t)n, 4, NULL);
        printf("[heap] task create rc=%d\r\n", (int)rc);
        return 0;
    }
    print_heaps("now");
    return 0;
}
SHELL_CMD_EXPORT_ALIAS(hl_heap_cmd, hl_heap, hl_heap [task bytes | psram KB | park 0/1] - TEST ONLY);
