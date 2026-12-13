/* HomeLink-616 shim: ESP-IDF 6 moved the GCM header under mbedtls/private; SDK mbedtls 3.6.5 has it public. */
#pragma once
#include <mbedtls/gcm.h>
