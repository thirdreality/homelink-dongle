/*
 * P5.4.2 host test: hl_heap_guard against the SDK's REAL TLSF allocator (components/mm/tlsf/tlsf.c, copied into the
 * build by run_heap_guard.sh) and the guarded task-create policy.
 *  A. model vs real TLSF: build a pool whose largest free block (as tlsf_walk_pool reports it, i.e. what mm_info and
 *     kmax_free_size see) is exactly F; allocate stack then TCB like xTaskCreate. hl_heap_required() must never say
 *     "fits" when the real allocator fails (unsafe), and should not be wasteful (slack reported).
 *  B. guarded create: refuse below threshold, idle-wait retry, log, reset only after N refusals over >= T ms,
 *     streak cleared by a success of the same or larger stack, board snapshot of 2026-11-02 refused.
 *  C. malloc-failed hook resets.
 *  E. p6.2 WRAM fallback rule (OCRAM first, WRAM only with HL_GUARD_WRAM_RESERVE left), board snapshots 11-02/11-04.
 *  F. the pvPortMalloc wrapper (hl_freertos_heap.c): flags 0, inside suspend/resume, hook on NULL.
 * Prints one "RESULT pass=N fail=M" line; exit code = fail count != 0.
 */
#include <setjmp.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hl_heap_guard.h"
#include "tlsf.h"

void vApplicationMallocFailedHook(void);

/* ---- fakes for the guard's host seams ---- */
static size_t g_free[8], g_max[8];
static uint32_t g_now;
static int g_reset, g_created, g_sleeps;
static size_t g_created_bytes;
static size_t g_max_after_sleep; /* if nonzero, OCRAM largest becomes this after the idle wait */
static jmp_buf g_jb;
static int g_expect_reset;

size_t kfree_size(uint32_t h) { return h < 8 ? g_free[h] : 0; }
size_t kmax_free_size(uint32_t h) {
    if (h == 0) {
        size_t m = 0;
        for (int i = 1; i < 8; i++) if (g_max[i] > m) m = g_max[i];
        return m;
    }
    return h < 8 ? g_max[h] : 0;
}
int bl_sys_reset_por(void) {
    g_reset++;
    if (g_expect_reset) longjmp(g_jb, 1);
    return 0;
}
uint32_t hl_host_now_ms(void) { return g_now; }
const char *hl_host_task_name(void) { return "cloud_conn"; }
void hl_host_sleep_ms(uint32_t ms) {
    g_sleeps++;
    g_now += ms;
    if (g_max_after_sleep) g_max[2] = g_max_after_sleep;
}
BaseType_t hl_host_raw_create(TaskFunction_t f, const char *n, size_t b, void *a, UBaseType_t p, TaskHandle_t *h) {
    (void)f; (void)n; (void)a; (void)p; (void)h;
    g_created++;
    g_created_bytes = b;
    return pdPASS;
}
static int g_static_created;
static StackType_t *g_static_stack;
static StaticTask_t *g_static_tcb;
static size_t g_static_bytes;
TaskHandle_t hl_host_raw_create_static(TaskFunction_t f, const char *n, size_t b, void *a, UBaseType_t p,
                                       StackType_t *stack, StaticTask_t *tcb) {
    (void)f; (void)n; (void)a; (void)p;
    g_static_created++;
    g_static_stack = stack;
    g_static_tcb = tcb;
    g_static_bytes = b;
    return (TaskHandle_t)tcb;
}
static void dummy_task(void *a) { (void)a; }

static int pass, fail;
static void chk(const char *name, int ok) {
    printf("%s %s\n", ok ? "PASS" : "FAIL", name);
    if (ok) pass++; else fail++;
}

/* ---- A. real TLSF ---- */
static unsigned char pool[1 << 20] __attribute__((aligned(16)));
static size_t walk_max;
static void walker(void *p, size_t s, int used, void *u) {
    (void)p; (void)u;
    if (!used && s > walk_max) walk_max = s;
}
/* Heap whose only usable free block is F bytes (by the walker); then stack + TCB as xTaskCreate does. */
static int real_alloc(size_t F, size_t st, size_t tcb, size_t *walked) {
    tlsf_t t = tlsf_create_with_pool(pool, sizeof pool);
    void *hole = tlsf_malloc(t, F);
    void *pin = tlsf_malloc(t, 64);
    for (size_t k = 1 << 19; k >= 8; k /= 2) {
        while (tlsf_malloc(t, k)) { }
    }
    tlsf_free(t, hole);
    walk_max = 0;
    tlsf_walk_pool(tlsf_get_pool(t), walker, NULL);
    *walked = walk_max;
    void *s = tlsf_malloc(t, st);
    void *c = s ? tlsf_malloc(t, tcb) : NULL;
    (void)pin;
    tlsf_destroy(t);
    return s && c;
}

static void test_model(void) {
    /* Multiples of a class width (8192, 12288...) never exercise TLSF class rounding: the TCB term dominates there.
     * Off-boundary sizes (12292, 8196, 5000) do - the first mutation run showed class rounding untested without them. */
    const size_t stacks[] = { 1024, 4096, 5000, 6000, 8192, 8196, 12000, 12288, 12292, 16384 };
    int points = 0, unsafe = 0;
    long worst_slack = 0;
    for (unsigned i = 0; i < sizeof stacks / sizeof *stacks; i++) {
        size_t st = stacks[i], need = hl_heap_required(st, HL_TCB_BYTES), minok = 0;
        for (size_t F = st > 256 ? st - 256 : 8; F <= need + 1024; F += 4) {
            size_t w;
            int ok = real_alloc(F, st, HL_TCB_BYTES, &w);
            if (w != F) continue; /* pool shaping did not produce exactly F */
            points++;
            if (ok && !minok) minok = F;
            if (F >= need && !ok) {
                printf("  UNSAFE stack=%zu block=%zu required=%zu\n", st, F, need);
                unsafe++;
            }
        }
        long slack = minok ? (long)need - (long)minok : -1;
        if (slack > worst_slack) worst_slack = slack;
        printf("  stack %5zu: required %5zu, smallest working block %5zu, slack %ld B\n", st, need, minok, slack);
    }
    chk("A1 model never says fits when real TLSF fails (stack+TCB)", unsafe == 0 && points > 500);
    chk("A2 model not wasteful (slack <= 1 KB for every stack size)", worst_slack <= 1024);
    chk("A3 board snapshot 12248 < required(12288)", 12248 < hl_heap_required_for_stack(12288));
    size_t w;
    chk("A4 real TLSF: 12248-byte block cannot hold a 12288 stack", !real_alloc(12248, 12288, HL_TCB_BYTES, &w) || w != 12248);
}

/* ---- B. guarded create ---- */
static void reset_state(void) {
    memset(g_free, 0, sizeof g_free);
    memset(g_max, 0, sizeof g_max);
    g_reset = g_created = g_sleeps = g_static_created = 0;
    g_static_tcb = NULL; g_static_stack = NULL; g_static_bytes = 0;
    g_max_after_sleep = 0;
}

static void test_guard(void) {
    size_t need12 = hl_heap_required_for_stack(12288), need8 = hl_heap_required_for_stack(8192);
    BaseType_t rc;

    reset_state();
    g_max[2] = need12; g_max[3] = 200000; g_now = 1000;
    rc = hl_task_create_guarded(dummy_task, "heap_w12", 12288, NULL, 5, NULL);
    chk("B1 enough OCRAM: created once with the byte size, no wait", rc == pdPASS && g_created == 1 && g_created_bytes == 12288 && g_sleeps == 0);

    reset_state();
    g_max[2] = 12248; g_max[3] = 30904; g_free[3] = 0; g_now = 1000;
    rc = hl_task_create_guarded(dummy_task, "heap_w12", 12288, NULL, 5, NULL);
    chk("B2 OCRAM 12248 and WRAM without free reserve: refused, not created, one idle wait, no reset", rc == errCOULD_NOT_ALLOCATE_REQUIRED_MEMORY && g_created == 0 && g_sleeps == 1 && g_reset == 0);

    reset_state();
    g_max[2] = need12 - 1; g_max_after_sleep = need12; g_now = 1000;
    rc = hl_task_create_guarded(dummy_task, "heap_n12", 12288, NULL, 5, NULL);
    chk("B3 idle wait frees a dead task's stack -> created after the wait", rc == pdPASS && g_created == 1 && g_sleeps == 1);
    /* B2 left a streak of 1 refusal; B3's 12 KB success must clear it (checked in B6 via fresh streak) */

    reset_state();
    g_max[2] = 4000; g_max[3] = 300000; g_free[3] = 0; g_now = 1000;
    rc = hl_task_create_guarded(dummy_task, "heap_w8", 8192, NULL, 4, NULL);
    chk("B4 a big WRAM block without the Wi-Fi reserve free does not help a small OCRAM", rc != pdPASS && g_created == 0);

    /* hl_task_stack_fits() (hl_cloud shell path) boundary, OCRAM side */
    reset_state();
    size_t seen = 0;
    g_max[2] = need12; g_max[3] = 0;
    int at = hl_task_stack_fits(12288, &seen) && seen == need12;
    g_max[2] = need12 - 1; g_max[3] = 1 << 20; g_free[3] = 0;
    int below = !hl_task_stack_fits(12288, NULL);
    chk("B4b hl_task_stack_fits: OCRAM == required fits; required-1 refused when WRAM has no reserve", at && below);

    /* The guard's refusal streak is static: start every policy case from a clean streak (a 12 KB success clears it),
     * otherwise refusals from the previous case leak in (first run: B7 reset early on B6's leftovers). */
#define CLEAN_STREAK(t) do { reset_state(); g_max[2] = need12; g_now = (t); \
        hl_task_create_guarded(dummy_task, "clean", 12288, NULL, 5, NULL); reset_state(); } while (0)

    /* B5 reset policy: refusals spanning < 120 s -> no reset; first refusal with n >= 3 and span >= 120 s -> reset */
    CLEAN_STREAK(5000);
    g_max[2] = need8 - 4;
    g_now = 10000;  hl_task_create_guarded(dummy_task, "heap_w12", 12288, NULL, 5, NULL);
    g_now = 40000;  hl_task_create_guarded(dummy_task, "heap_w12", 12288, NULL, 5, NULL);
    g_now = 70000;  hl_task_create_guarded(dummy_task, "heap_w12", 12288, NULL, 5, NULL);
    g_now = 125000; hl_task_create_guarded(dummy_task, "heap_w12", 12288, NULL, 5, NULL); /* n=4, span 115 s */
    int early = g_reset;
    g_expect_reset = 1;
    if (!setjmp(g_jb)) {
        g_now = 131000; /* n=5, span 121 s */
        hl_task_create_guarded(dummy_task, "heap_w12", 12288, NULL, 5, NULL);
    }
    g_expect_reset = 0;
    chk("B5 no reset while refusals span < 120 s; reset once span >= 120 s", early == 0 && g_reset == 1);

    /* B5b two refusals only (even over a long span) -> no reset */
    CLEAN_STREAK(200000);
    g_max[2] = need8 - 4;
    g_now = 210000; hl_task_create_guarded(dummy_task, "heap_w12", 12288, NULL, 5, NULL);
    g_now = 900000; hl_task_create_guarded(dummy_task, "heap_w12", 12288, NULL, 5, NULL);
    chk("B5b fewer than 3 refusals never reset", g_reset == 0);

    /* B6 a success clears the streak */
    CLEAN_STREAK(1000000);
    g_max[2] = need8 - 4;
    g_now = 1010000; hl_task_create_guarded(dummy_task, "heap_w12", 12288, NULL, 5, NULL);
    g_now = 1100000; hl_task_create_guarded(dummy_task, "heap_w12", 12288, NULL, 5, NULL);
    g_max[2] = need12;
    g_now = 1110000; hl_task_create_guarded(dummy_task, "heap_w12", 12288, NULL, 5, NULL); /* success clears */
    g_max[2] = need8 - 4;
    g_now = 1200000; hl_task_create_guarded(dummy_task, "heap_w12", 12288, NULL, 5, NULL); /* would be n=3 span 190 s */
    chk("B6 a 12 KB success clears the streak (next refusal is #1, no reset)", g_reset == 0);

    /* B7 a SMALLER task succeeding must not hide a 12 KB starvation */
    CLEAN_STREAK(2000000);
    g_max[2] = need8; /* 8 KB fits, 12 KB does not */
    g_now = 2010000; hl_task_create_guarded(dummy_task, "heap_n12", 12288, NULL, 5, NULL);
    g_now = 2011000; hl_task_create_guarded(dummy_task, "heap_w8", 8192, NULL, 4, NULL);   /* succeeds */
    int created8 = g_created;
    g_now = 2060000; hl_task_create_guarded(dummy_task, "heap_n12", 12288, NULL, 5, NULL);
    int early7 = g_reset;
    g_expect_reset = 1;
    if (!setjmp(g_jb)) {
        g_now = 2140000; /* n=3, span 130 s */
        hl_task_create_guarded(dummy_task, "heap_n12", 12288, NULL, 5, NULL);
    }
    g_expect_reset = 0;
    chk("B7 8 KB success does not clear a 12 KB starvation streak", created8 == 1 && early7 == 0 && g_reset == 1);
    CLEAN_STREAK(3000000);
#undef CLEAN_STREAK
}


/* ---- D. P5.4.4 static stack slots ---- */
static void test_slots(void) {
    size_t need12 = hl_heap_required_for_stack(12288);
    BaseType_t rc;
    TaskHandle_t h = NULL;

    reset_state();
    g_max[2] = 0; g_now = 5000000; /* OCRAM completely fragmented */
    rc = hl_task_create_guarded(dummy_task, "noise_ctrl", 12288, NULL, 5, &h);
    StaticTask_t *tcb0 = g_static_tcb; StackType_t *stk0 = g_static_stack;
    chk("D1 noise_ctrl with OCRAM largest 0 -> static slot, 12288 B, no heap create, no refusal, handle set",
        rc == pdPASS && g_static_created == 1 && g_static_bytes == 12288 && g_created == 0 && g_reset == 0 &&
        h == (TaskHandle_t)tcb0 && ((uintptr_t)stk0 % 16) == 0);

    reset_state();
    g_max[2] = need12;
    rc = hl_task_create_guarded(dummy_task, "noise_ctrl", 12288, NULL, 5, NULL);
    chk("D2 slot busy (owner not reclaimed) -> waits <= 200 ms, then heap path when OCRAM fits",
        rc == pdPASS && g_static_created == 0 && g_created == 1 && g_sleeps >= 1 && g_sleeps <= 21);

    reset_state();
    g_max[2] = 6176;
    rc = hl_task_create_guarded(dummy_task, "noise_ctrl", 12288, NULL, 5, NULL);
    chk("D3 slot busy and OCRAM 6176 (board 11-03) -> refused, not created", rc != pdPASS && g_created == 0 &&
        g_static_created == 0);

    unsigned busy = 0, sok = 0, hok = 0, ref = 0;
    hl_task_slot_stats(&busy, &sok, &hok, &ref);
    chk("D4 stats: slot0 busy, >=1 static, >=1 heap, >=1 refused", (busy & 1u) && sok >= 1 && hok >= 1 && ref >= 1);

    StaticTask_t other;
    hl_task_static_cleanup(&other);
    reset_state(); g_max[2] = 0;
    rc = hl_task_create_guarded(dummy_task, "noise_ctrl", 12288, NULL, 5, NULL);
    chk("D5 cleanup of an unrelated TCB does not free the slot", rc != pdPASS && g_static_created == 0);

    hl_task_static_cleanup(tcb0);           /* idle task reclaimed noise_ctrl */
    reset_state(); g_max[2] = 0; g_now = 5100000;
    rc = hl_task_create_guarded(dummy_task, "noise_ctrl", 12288, NULL, 5, NULL);
    chk("D6 after the owner's TCB is reclaimed the slot is reused (same stack), no wait",
        rc == pdPASS && g_static_created == 1 && g_static_stack == stk0 && g_sleeps == 0);
    hl_task_static_cleanup(g_static_tcb);

    reset_state(); g_max[2] = 0;
    rc = hl_task_create_guarded(dummy_task, "cloud_conn", 12288, NULL, 5, NULL);
    StaticTask_t *tcb1 = g_static_tcb; StackType_t *stk1 = g_static_stack;
    chk("D7 cloud_conn -> worker slot (different stack from noise_ctrl's)", rc == pdPASS && g_static_created == 1 &&
        stk1 != stk0);
    reset_state(); g_max[2] = 0;
    rc = hl_task_create_guarded(dummy_task, "noise_ctrl", 12288, NULL, 5, NULL);
    chk("D8 noise_ctrl still gets slot 0 while the worker slot is busy", rc == pdPASS && g_static_created == 1 &&
        g_static_stack == stk0);
    hl_task_static_cleanup(g_static_tcb);
    reset_state(); g_max[2] = hl_heap_required_for_stack(8192);
    rc = hl_task_create_guarded(dummy_task, "vm_auth_rfsh", 8192, NULL, 4, NULL);
    chk("D9 vm_auth_rfsh while cloud_conn holds the shared slot -> heap path (8 KB fits)",
        rc == pdPASS && g_static_created == 0 && g_created == 1 && g_created_bytes == 8192);
    hl_task_static_cleanup(tcb1);
    reset_state(); g_max[2] = 0;
    rc = hl_task_create_guarded(dummy_task, "vm_auth_rfsh", 8192, NULL, 4, NULL);
    chk("D10 vm_auth_rfsh with the shared slot free -> static, 8192 B on the 12 KB slot",
        rc == pdPASS && g_static_created == 1 && g_static_bytes == 8192 && g_static_stack == stk1);
    StaticTask_t *tcb_rf = g_static_tcb;

    size_t seen = 0;
    reset_state(); g_max[2] = 100;
    int busy_small = !hl_task_can_start("hl_cloud", 12288, &seen) && seen == 100;
    g_max[2] = need12;
    int busy_big = hl_task_can_start("hl_cloud", 12288, NULL);
    hl_task_static_cleanup(tcb_rf);
    g_max[2] = 0;
    int free_slot = hl_task_can_start("hl_cloud", 12288, NULL);
    int no_slot = !hl_task_can_start("other", 12288, NULL);
    chk("D11 hl_task_can_start: slot free -> yes even with OCRAM 0; busy -> OCRAM decides; unknown name -> OCRAM",
        busy_small && busy_big && free_slot && no_slot);

    reset_state(); g_max[2] = 0;
    rc = hl_task_create_guarded(dummy_task, "noise_ctrl", 16384, NULL, 5, NULL);
    chk("D12 a stack larger than the slot never uses it", rc != pdPASS && g_static_created == 0);
    /* D12 left a 16 KB refusal streak; only a >= 16 KB success clears it (B7 rule) - first run of D13 tripped on it */
    reset_state(); g_max[2] = hl_heap_required_for_stack(16384); g_now = 5900000;
    hl_task_create_guarded(dummy_task, "clean16", 16384, NULL, 5, NULL);

    /* a static 12 KB success clears a 12 KB refusal streak (no reset later) */
    reset_state(); g_max[2] = need12; g_now = 6000000;
    hl_task_create_guarded(dummy_task, "clean", 12288, NULL, 5, NULL);
    reset_state(); g_max[2] = 100;
    g_now = 6010000; hl_task_create_guarded(dummy_task, "heap_x", 12288, NULL, 5, NULL);
    g_now = 6020000; hl_task_create_guarded(dummy_task, "heap_x", 12288, NULL, 5, NULL);
    g_now = 6030000; hl_task_create_guarded(dummy_task, "noise_ctrl", 12288, NULL, 5, NULL); /* static OK */
    StaticTask_t *t13 = g_static_tcb;
    g_now = 6200000; hl_task_create_guarded(dummy_task, "heap_x", 12288, NULL, 5, NULL); /* would be n=3, 190 s */
    chk("D13 static 12 KB success clears the refusal streak", g_reset == 0 && g_static_created == 1);
    hl_task_static_cleanup(t13);
    reset_state(); g_max[2] = need12; g_now = 7000000;
    hl_task_create_guarded(dummy_task, "clean", 12288, NULL, 5, NULL);
    reset_state();
}


/* ---- E. p6.2 WRAM fallback (pvPortMalloc wrapped to MM_FLAG_HEAP_ANY) ---- */
static void test_wram(void) {
    size_t need12 = hl_heap_required_for_stack(12288), need4 = hl_heap_required_for_stack(4096);
    size_t o = 0, w = 0;
    BaseType_t rc;

    /* board 11-04 drift snapshot (p6): OCRAM free 3,776 / largest 1,768, WRAM free 43,296 (largest not logged ->
     * use the free total as an upper bound and a smaller realistic block) */
    reset_state(); g_max[2] = 1768; g_free[2] = 3776; g_max[3] = 30000; g_free[3] = 43296; g_now = 8000000;
    rc = hl_task_create_guarded(dummy_task, "ws_unpair", 4096, NULL, 5, NULL);
    chk("E1 drift snapshot 11-04: 4 KB task now starts (WRAM), was refused when pinned to OCRAM",
        rc == pdPASS && g_created == 1 && g_reset == 0);

    reset_state(); g_max[2] = 12248; g_free[2] = 26392; g_max[3] = 30904; g_free[3] = 31000;
    int ok12 = hl_heap_fits(need12, &o, &w) && o == 12248 && w == 30904;
    chk("E2 crash snapshot 11-02 (OCRAM 12248, WRAM free 31000): 12 KB fits via WRAM, both largest reported", ok12);

    /* reserve boundary: WRAM free exactly need + reserve -> yes, one byte less -> no */
    reset_state(); g_max[2] = 0; g_max[3] = need12; g_free[3] = need12 + HL_GUARD_WRAM_RESERVE;
    int edge_yes = hl_heap_fits(need12, NULL, NULL);
    g_free[3] = need12 + HL_GUARD_WRAM_RESERVE - 1;
    int edge_no = !hl_heap_fits(need12, NULL, NULL);
    chk("E3 WRAM reserve boundary: free == need+16 KB fits, one byte less refused", edge_yes && edge_no);

    /* WRAM free is plenty but no single block is big enough -> refused (largest block decides, not the total) */
    reset_state(); g_max[2] = 0; g_max[3] = need12 - 1; g_free[3] = 80000;
    chk("E4 WRAM fragmented (largest need-1, free 80 KB): refused", !hl_heap_fits(need12, NULL, NULL));

    /* OCRAM fitting wins even when WRAM is below its reserve (kmalloc tries OCRAM first) */
    reset_state(); g_max[2] = need4; g_max[3] = 0; g_free[3] = 0;
    rc = hl_task_create_guarded(dummy_task, "heap_e5", 4096, NULL, 5, NULL);
    chk("E5 OCRAM fits -> created regardless of WRAM", rc == pdPASS && g_created == 1);

    /* hl_task_can_start (hl_cloud shell) uses the same rule */
    reset_state(); g_max[2] = 100; g_max[3] = 30904; g_free[3] = 31000;
    int cs = hl_task_can_start("other", 12288, &o) && o == 100;
    g_free[3] = 20000;
    int cs_no = !hl_task_can_start("other", 12288, NULL);
    chk("E6 hl_task_can_start: WRAM fallback allowed with reserve, refused without", cs && cs_no);
    reset_state(); g_max[2] = need12; g_now = 9000000;
    hl_task_create_guarded(dummy_task, "clean", 12288, NULL, 5, NULL);
    reset_state();
}

/* ---- F. the pvPortMalloc wrapper itself (port/hl_freertos_heap.c compiled into this binary) ---- */
void *__wrap_pvPortMalloc(size_t n);
static uint32_t g_km_flags = 0xffffffffu;
static size_t g_km_size;
static int g_km_fail, g_susp_depth, g_susp_max, g_km_in_susp, g_hook_calls;
static unsigned char g_km_buf[64];
void *kmalloc(size_t size, uint32_t flags) {
    g_km_flags = flags; g_km_size = size; g_km_in_susp = g_susp_depth > 0;
    return g_km_fail ? NULL : g_km_buf;
}
void vTaskSuspendAll(void) { g_susp_depth++; if (g_susp_depth > g_susp_max) g_susp_max = g_susp_depth; }
long xTaskResumeAll(void) { g_susp_depth--; return 0; }
static void test_wrapper(void) {
    g_km_fail = 0; g_hook_calls = 0;
    void *p = __wrap_pvPortMalloc(100);
    chk("F1 wrapper calls kmalloc(n, MM_FLAG_HEAP_ANY=0) inside suspend/resume, returns its pointer",
        p == g_km_buf && g_km_flags == 0u && g_km_size == 100 && g_km_in_susp && g_susp_depth == 0);
    g_km_fail = 1; reset_state();
    g_expect_reset = 1;
    if (!setjmp(g_jb)) {
        (void)__wrap_pvPortMalloc(200);
        g_reset = -100;
    }
    g_expect_reset = 0;
    chk("F2 NULL from kmalloc -> malloc-failed hook (resets), scheduler resumed first", g_reset == 1 && g_susp_depth == 0);
    g_km_fail = 0;
}

static void test_hook(void) {
    reset_state();
    g_max[2] = 12248; g_free[2] = 26392; g_max[3] = 30904; g_free[3] = 31000;
    g_expect_reset = 1;
    if (!setjmp(g_jb)) {
        vApplicationMallocFailedHook();
        g_reset = -100; /* returned without resetting */
    }
    g_expect_reset = 0;
    chk("C1 malloc-failed hook resets exactly once", g_reset == 1);
}

int main(void) {
    test_model();
    test_guard();
    test_slots();
    test_wram();
    test_wrapper();
    test_hook();
    printf("RESULT pass=%d fail=%d\n", pass, fail);
    return fail ? 1 : 0;
}
