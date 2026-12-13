// HomeLink-616: minimal C++ runtime for the bare-metal BL616CL build.
// The SDK links only `-lc -lm` (no libstdc++) and never runs __libc_init_array on bl616cldk, so:
//  - no global objects with constructors in our C++ code (function-local statics only),
//  - C++ sources build with -fno-threadsafe-statics (no __cxa_guard_*),
//  - the few runtime hooks the compiler emits are provided here.
#include <cstddef>
#include <cstdio>
#include <cstdlib>

extern "C" {
#include "FreeRTOS.h"
#include "task.h"

void* __dso_handle = nullptr;

// Destructors of function-local statics register here; firmware never exits, so nothing to run.
int __cxa_atexit(void (*)(void*), void*, void*) { return 0; }

void __cxa_pure_virtual(void) {
  printf("[cxx] pure virtual call\r\n");
  configASSERT(0);
  for (;;) {}
}
}

// -fno-exceptions: allocation failure returns nullptr (callers check), never throws.
void* operator new(std::size_t n) { return pvPortMalloc(n ? n : 1); }
void* operator new[](std::size_t n) { return pvPortMalloc(n ? n : 1); }
void operator delete(void* p) noexcept { vPortFree(p); }
void operator delete[](void* p) noexcept { vPortFree(p); }
void operator delete(void* p, std::size_t) noexcept { vPortFree(p); }
void operator delete[](void* p, std::size_t) noexcept { vPortFree(p); }
