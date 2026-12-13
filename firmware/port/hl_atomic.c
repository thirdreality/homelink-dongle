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
