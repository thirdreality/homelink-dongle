/*
 * HomeLink-616: libatomic helper the RISC-V toolchain (Xuantie V2.6.1, rv32 newlib) does not ship.
 * Upstream ble_server.c does atomic_exchange() on an atomic_bool; gcc lowers that to __atomic_exchange_1.
 * Implemented with a FreeRTOS critical section (single core, task context only in our callers).
 * Built with -fno-lto (see CMakeLists.txt): libcall definitions must survive LTO to satisfy the linker.
 */
#include <stdint.h>

#include "FreeRTOS.h"
#include "task.h"

__attribute__((used)) uint8_t __atomic_exchange_1(volatile void *mem, uint8_t val, int model)
{
    (void)model;
    taskENTER_CRITICAL();
    uint8_t old = *(volatile uint8_t *)mem;
    *(volatile uint8_t *)mem = val;
    taskEXIT_CRITICAL();
    return old;
}

/* SYNC 14aa2e13: upstream link_probe.c does atomic_compare_exchange_strong() on an atomic_bool. */
__attribute__((used)) _Bool __atomic_compare_exchange_1(volatile void *mem, void *expected, uint8_t desired,
                                                         _Bool weak, int success, int failure)
{
    (void)weak;
    (void)success;
    (void)failure;
    _Bool ok;
    taskENTER_CRITICAL();
    uint8_t cur = *(volatile uint8_t *)mem;
    if (cur == *(uint8_t *)expected) {
        *(volatile uint8_t *)mem = desired;
        ok = 1;
    } else {
        *(uint8_t *)expected = cur;
        ok = 0;
    }
    taskEXIT_CRITICAL();
    return ok;
}

/* SYNC 093f5309: upstream vm_api.c keeps two _Atomic int64_t timestamps (s_last_request_us / s_last_answer_us); on
 * rv32 gcc lowers their load/store to these libcalls. Task context only (HTTP task writes, setup task reads). */
__attribute__((used)) uint64_t __atomic_load_8(const volatile void *mem, int model)
{
    (void)model;
    taskENTER_CRITICAL();
    uint64_t v = *(const volatile uint64_t *)mem;
    taskEXIT_CRITICAL();
    return v;
}

__attribute__((used)) void __atomic_store_8(volatile void *mem, uint64_t val, int model)
{
    (void)model;
    taskENTER_CRITICAL();
    *(volatile uint64_t *)mem = val;
    taskEXIT_CRITICAL();
}
