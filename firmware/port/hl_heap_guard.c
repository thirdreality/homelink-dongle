/*
 * HomeLink-616 heap guard (P5.4.1 / P5.4.2).
 *
 * Facts this file is built on (SDK source + board measurements, 2026-11-02):
 *  1. SDK heap_3.c pins FreeRTOS stacks/TCBs to OCRAM (kmalloc(size, MM_FLAG_HEAP_OCRAM_0)). Since p6.2 the app wraps
 *     pvPortMalloc to kmalloc(MM_FLAG_HEAP_ANY) (port/hl_freertos_heap.c): OCRAM first, then WRAM. xTaskCreate()
 *     allocates the stack first, then a 104-byte TCB (objdump of build_p5_4_1). kmax_free_size(0) is the max over ALL
 *     heaps, so the guard reads OCRAM and WRAM separately and keeps HL_GUARD_WRAM_RESERVE of WRAM for Wi-Fi.
 *  2. The SDK's weak vApplicationMallocFailedHook() is printf + abort(): one failed allocation hangs the board until
 *     a power cycle (p5.4: `hl_cloud disconnect` with the Noise session up).
 *
 * What it provides:
 *  - hl_heap_required(): exact bytes of ONE free OCRAM block that guarantees both allocations of xTaskCreate succeed,
 *    modelled on the SDK TLSF (tlsf.c adjust_request_size / mapping_search / block_split), not a rough margin.
 *  - hl_task_create_guarded(): product task creation that refuses instead of tripping the hook; a refusal is logged
 *    and the caller's existing "create failed" path runs (all callers already retry). If OCRAM stays too small for
 *    HL_GUARD_RESET_AFTER_REFUSALS refusals over HL_GUARD_RESET_AFTER_MS, reset: a paired board is back online in
 *    ~10-14 s (3 cold boots measured), which beats staying offline.
 *  - vApplicationMallocFailedHook() override: log heaps + task, then reset instead of hanging (any other path).
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#ifndef HL_PORT_HOST
#include "FreeRTOS.h"
#include "task.h"
#include "mm.h"
#include "bl_sys.h"
#include "hl_heap_guard.h"
#define HL_HEAP_OCRAM MM_HEAP_OCRAM_0
#define HL_HEAP_WRAM  MM_HEAP_WRAM_0
static uint32_t now_ms(void) { return (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS); }
static const char *cur_task(void) { return pcTaskGetName(NULL); }
static bool can_sleep(void) { return xTaskGetSchedulerState() == taskSCHEDULER_RUNNING; }
static void sleep_ms(uint32_t ms) { vTaskDelay(pdMS_TO_TICKS(ms)); }
static void lock(void) { vTaskSuspendAll(); }
static void unlock(void) { (void)xTaskResumeAll(); }
static void crit_enter(void) { taskENTER_CRITICAL(); }
static void crit_exit(void) { taskEXIT_CRITICAL(); }
#define RAW_TASK_CREATE(fn, name, bytes, arg, prio, handle) \
    xTaskCreate((fn), (name), (configSTACK_DEPTH_TYPE)((bytes) / sizeof(StackType_t)), (arg), (prio), (handle))
#define RAW_TASK_CREATE_STATIC(fn, name, bytes, arg, prio, stack, tcb) \
    xTaskCreateStatic((fn), (name), (uint32_t)((bytes) / sizeof(StackType_t)), (arg), (prio), (stack), (tcb))
#else
/* Host test: hl_heap_guard.h pulls hl_host_freertos_types.h; the driver provides these. */
#include "hl_heap_guard.h"
size_t kfree_size(uint32_t heap_id);
size_t kmax_free_size(uint32_t heap_id);
int bl_sys_reset_por(void);
uint32_t hl_host_now_ms(void);
const char *hl_host_task_name(void);
void hl_host_sleep_ms(uint32_t ms);
BaseType_t hl_host_raw_create(TaskFunction_t fn, const char *name, size_t bytes, void *arg, UBaseType_t prio,
                              TaskHandle_t *handle);
TaskHandle_t hl_host_raw_create_static(TaskFunction_t fn, const char *name, size_t bytes, void *arg, UBaseType_t prio,
                                       StackType_t *stack, StaticTask_t *tcb);
#define HL_HEAP_OCRAM 2u
#define HL_HEAP_WRAM  3u
static uint32_t now_ms(void) { return hl_host_now_ms(); }
static const char *cur_task(void) { return hl_host_task_name(); }
static bool can_sleep(void) { return true; }
static void sleep_ms(uint32_t ms) { hl_host_sleep_ms(ms); }
static void lock(void) {}
static void unlock(void) {}
static void crit_enter(void) {}
static void crit_exit(void) {}
#define RAW_TASK_CREATE(fn, name, bytes, arg, prio, handle) hl_host_raw_create((fn), (name), (bytes), (arg), (prio), (handle))
#define RAW_TASK_CREATE_STATIC(fn, name, bytes, arg, prio, stack, tcb) \
    hl_host_raw_create_static((fn), (name), (bytes), (arg), (prio), (stack), (tcb))
#endif

/* ---- TLSF model (components/mm/tlsf/tlsf.c) ----------------------------------------------------------------
 * ALIGN_SIZE = block_header_overhead = sizeof(size_t); block_size_min = sizeof(block_header_t) - sizeof(ptr)
 * = 3 pointers; SL_INDEX_COUNT_LOG2 = CONFIG_MM_TLSF_SL_INDEX_COUNT_LOG2 = 5 (generated/autoconfig.h). */
#define HL_TLSF_SL_LOG2   5u
#define HL_TLSF_ALIGN     (sizeof(size_t))
#define HL_TLSF_OVERHEAD  (sizeof(size_t))
#define HL_TLSF_BLOCK_MIN (3u * sizeof(void *))

static unsigned fls_size(size_t x) { return (unsigned)(8u * sizeof(unsigned long) - 1u - (unsigned)__builtin_clzl((unsigned long)x)); }

/* adjust_request_size(): round up to ALIGN, never below block_size_min. */
static size_t tlsf_adjust(size_t n) {
    size_t a = (n + HL_TLSF_ALIGN - 1u) & ~(HL_TLSF_ALIGN - 1u);
    return a < HL_TLSF_BLOCK_MIN ? HL_TLSF_BLOCK_MIN : a;
}

/* Smallest free-block size TLSF will hand out for an adjusted request: mapping_search() rounds the request up to the
 * next second-level class and only looks at that class and above, so a block >= the request but in a lower class is
 * never found. Returns the lower bound of the searched class. */
static size_t tlsf_search_floor(size_t adj) {
    size_t small = (size_t)1u << (HL_TLSF_SL_LOG2 + fls_size(HL_TLSF_ALIGN));
    if (adj < small) return adj; /* first-level 0: exact classes of ALIGN bytes */
    size_t s = adj + (((size_t)1u << (fls_size(adj) - HL_TLSF_SL_LOG2)) - 1u);
    size_t w = (size_t)1u << (fls_size(s) - HL_TLSF_SL_LOG2);
    return s & ~(w - 1u);
}

size_t hl_heap_required(size_t stack_bytes, size_t tcb_bytes) {
    size_t s = tlsf_adjust(stack_bytes), t = tlsf_adjust(tcb_bytes);
    size_t need_stack = tlsf_search_floor(s);
    /* If the stack is cut from this block, block_split() leaves size - (s + overhead); the TCB must be findable there. */
    size_t need_both = s + HL_TLSF_OVERHEAD + tlsf_search_floor(t);
    return need_both > need_stack ? need_both : need_stack;
}

size_t hl_heap_required_for_stack(size_t stack_bytes) { return hl_heap_required(stack_bytes, HL_TCB_BYTES); }

size_t hl_heap_ocram_largest(void) { return kmax_free_size(HL_HEAP_OCRAM); }
size_t hl_heap_wram_largest(void) { return kmax_free_size(HL_HEAP_WRAM); }

/* Mirrors kmalloc(MM_FLAG_HEAP_ANY): OCRAM is tried first, so a fitting OCRAM block always wins; WRAM is accepted only
 * if Wi-Fi keeps HL_GUARD_WRAM_RESERVE free afterwards. */
bool hl_heap_fits(size_t need, size_t *ocram_largest_out, size_t *wram_largest_out) {
    size_t o = hl_heap_ocram_largest(), w = hl_heap_wram_largest();
    if (ocram_largest_out) *ocram_largest_out = o;
    if (wram_largest_out) *wram_largest_out = w;
    if (o >= need) return true;
    return w >= need && kfree_size(HL_HEAP_WRAM) >= need + HL_GUARD_WRAM_RESERVE;
}

bool hl_task_stack_fits(size_t stack_bytes, size_t *ocram_largest_out) {
    return hl_heap_fits(hl_heap_required_for_stack(stack_bytes), ocram_largest_out, NULL);
}

/* ---- P5.4.4 static stack slots ------------------------------------------------------------------------------
 * Board 2026-11-03: after a few reconnects one 12 KB session buffer drifted from WRAM into OCRAM (mm_info: totals
 * unchanged, OCRAM +12,272 / WRAM -12,296), leaving OCRAM's largest block at 6,176 B - every 8/12 KB product task
 * would then be refused. WRAM can't take the session buffers (it is Wi-Fi's pool, 64 KB reserved). So the stacks of
 * the tasks that matter live in .bss instead and don't depend on the heap's shape at all:
 *   slot 0: noise_ctrl (the session task; it held 12 KB of heap whenever online anyway -> no net cost)
 *   slot 1: cloud_conn / vm_auth_rfsh / hl_cloud (short-lived workers; mutually exclusive in practice: they run
 *           under the operation gate) -> +12 KB resident.
 * A slot is busy from xTaskCreateStatic() until FreeRTOS reclaims the TCB (prvDeleteTCB -> portCLEAN_UP_TCB ->
 * hl_task_static_cleanup), i.e. strictly after the task stopped running on that stack. If the slot is still busy
 * after HL_SLOT_WAIT_MS, the caller falls back to the heap + OCRAM guard path (unchanged from P5.4.2). */
#define HL_SLOT_COUNT 2u
typedef struct {
    StackType_t stack[HL_SLOT_STACK_BYTES / sizeof(StackType_t)] __attribute__((aligned(16)));
    StaticTask_t tcb;
    volatile uint8_t busy;
} hl_slot_t;
static hl_slot_t s_slots[HL_SLOT_COUNT];
static unsigned s_static_ok, s_heap_ok, s_refused;

static int slot_for(const char *name) {
    if (!name) return -1;
    if (!strcmp(name, "noise_ctrl")) return 0;
    if (!strcmp(name, "cloud_conn") || !strcmp(name, "vm_auth_rfsh") || !strcmp(name, "hl_cloud")) return 1;
    return -1;
}

static bool slot_try_claim(int i) {
    bool got = false;
    crit_enter();
    if (!s_slots[i].busy) {
        s_slots[i].busy = 1;
        got = true;
    }
    crit_exit();
    return got;
}

/* Called by the idle task (self-deleted task) or by the deleting task, outside critical sections, after the task is
 * off every list. Only clears a flag. */
void hl_task_static_cleanup(void *tcb) {
    for (unsigned i = 0; i < HL_SLOT_COUNT; i++) {
        if (tcb == (void *)&s_slots[i].tcb) s_slots[i].busy = 0;
    }
}

/* Claim the slot for `name`, waiting up to HL_SLOT_WAIT_MS for the idle task to reclaim a just-deleted owner. */
static int slot_acquire(const char *name, size_t stack_bytes) {
    int i = slot_for(name);
    if (i < 0 || stack_bytes > HL_SLOT_STACK_BYTES) return -1;
    for (uint32_t waited = 0;; waited += 10u) {
        if (slot_try_claim(i)) return i;
        if (!can_sleep() || waited >= HL_SLOT_WAIT_MS) return -1;
        sleep_ms(10u);
    }
}

bool hl_task_can_start(const char *name, size_t stack_bytes, size_t *ocram_largest_out) {
    int i = slot_for(name);
    bool fits = hl_heap_fits(hl_heap_required_for_stack(stack_bytes), ocram_largest_out, NULL);
    if (i >= 0 && stack_bytes <= HL_SLOT_STACK_BYTES && !s_slots[i].busy) return true;
    return fits;
}

void hl_task_slot_stats(unsigned *busy_mask, unsigned *static_ok, unsigned *heap_ok, unsigned *refused) {
    unsigned m = 0;
    for (unsigned i = 0; i < HL_SLOT_COUNT; i++) m |= (s_slots[i].busy ? 1u : 0u) << i;
    if (busy_mask) *busy_mask = m;
    if (static_ok) *static_ok = s_static_ok;
    if (heap_ok) *heap_ok = s_heap_ok;
    if (refused) *refused = s_refused;
}

/* ---- guarded task creation for product paths --------------------------------------------------------------- */
static uint32_t s_refusals;
static uint32_t s_first_refusal_ms;
static size_t s_streak_stack;

static void guard_reset(const char *why, uint32_t refusals, uint32_t span_ms) {
    printf("\r\n[hl] %s: OCRAM free %u largest %u, WRAM free %u largest %u after %u refusals in %u s; resetting\r\n",
           why, (unsigned)kfree_size(HL_HEAP_OCRAM), (unsigned)kmax_free_size(HL_HEAP_OCRAM),
           (unsigned)kfree_size(HL_HEAP_WRAM), (unsigned)kmax_free_size(HL_HEAP_WRAM), (unsigned)refusals,
           (unsigned)(span_ms / 1000u));
    bl_sys_reset_por(); /* does not return on target */
}

static void note_refusal(const char *name, size_t stack_bytes, size_t largest, size_t wram_largest, size_t need) {
    uint32_t now = now_ms();
    lock();
    s_refused++;
    if (s_refusals == 0) {
        s_first_refusal_ms = now;
        s_streak_stack = stack_bytes;
    } else if (stack_bytes < s_streak_stack) {
        s_streak_stack = stack_bytes;
    }
    uint32_t n = ++s_refusals;
    uint32_t span = now - s_first_refusal_ms;
    unlock();
    printf("[hl] task '%s' not started: OCRAM largest %u B, WRAM largest %u B (keeps %u B for Wi-Fi) < %u B needed "
           "for a %u B stack (refusal %u, %u s)\r\n",
           name ? name : "?", (unsigned)largest, (unsigned)wram_largest, (unsigned)HL_GUARD_WRAM_RESERVE,
           (unsigned)need, (unsigned)stack_bytes, (unsigned)n, (unsigned)(span / 1000u));
    if (n >= HL_GUARD_RESET_AFTER_REFUSALS && span >= HL_GUARD_RESET_AFTER_MS) {
        guard_reset("task heap exhausted", n, span);
    }
}

static void note_success(const char *name, size_t stack_bytes) {
    uint32_t cleared = 0;
    lock();
    if (s_refusals && stack_bytes >= s_streak_stack) {
        cleared = s_refusals;
        s_refusals = 0;
    }
    unlock();
    if (cleared) printf("[hl] task '%s' started; heap recovered after %u refusals\r\n", name, (unsigned)cleared);
}

BaseType_t hl_task_create_guarded(TaskFunction_t fn, const char *name, size_t stack_bytes, void *arg,
                                  UBaseType_t prio, TaskHandle_t *handle) {
    int slot = slot_acquire(name, stack_bytes);
    if (slot >= 0) {
        TaskHandle_t h = RAW_TASK_CREATE_STATIC(fn, name, stack_bytes, arg, prio, s_slots[slot].stack,
                                                &s_slots[slot].tcb);
        if (h) {
            if (handle) *handle = h;
            s_static_ok++;
            note_success(name, stack_bytes);
            return pdPASS;
        }
        s_slots[slot].busy = 0; /* xTaskCreateStatic only fails on NULL buffers; keep the slot usable anyway */
    }
    size_t need = hl_heap_required_for_stack(stack_bytes);
    size_t largest = 0, wlargest = 0;
    bool fits = hl_heap_fits(need, &largest, &wlargest);
    if (!fits && can_sleep()) {
        /* A task that just exited is freed by the idle task; give it a moment (upstream reserve_stack() does the same). */
        sleep_ms(HL_GUARD_IDLE_WAIT_MS);
        fits = hl_heap_fits(need, &largest, &wlargest);
    }
    if (!fits) {
        note_refusal(name, stack_bytes, largest, wlargest, need);
        return errCOULD_NOT_ALLOCATE_REQUIRED_MEMORY;
    }
    BaseType_t rc = RAW_TASK_CREATE(fn, name, stack_bytes, arg, prio, handle);
    if (rc == pdPASS) {
        s_heap_ok++;
        note_success(name, stack_bytes);
    }
    return rc;
}

/* Strong definition overrides the SDK's __attribute__((weak)) one (components/os/freertos/freertos_port.c).
 * Runs in the failing task's context: no allocation here, only printf (the SDK hook printed fine on p5.4) + reset. */
void vApplicationMallocFailedHook(void) {
    const char *task = cur_task();
    printf("\r\n[hl] FATAL malloc failed in task '%s': OCRAM free %u largest %u, WRAM free %u largest %u; "
           "resetting\r\n",
           task ? task : "?", (unsigned)kfree_size(HL_HEAP_OCRAM), (unsigned)kmax_free_size(HL_HEAP_OCRAM),
           (unsigned)kfree_size(HL_HEAP_WRAM), (unsigned)kmax_free_size(HL_HEAP_WRAM));
    bl_sys_reset_por(); /* does not return on target: GLB_SW_POR_Reset() then while(1) */
}
