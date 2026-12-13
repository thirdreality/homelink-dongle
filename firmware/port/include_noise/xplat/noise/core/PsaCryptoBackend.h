/* HomeLink-616: upstream noise_control.cpp instantiates PsaCryptoBackend. The Bouffalo SDK mbedTLS is built
 * without PSA Crypto (CONFIG_MBEDTLS_PSA_CRYPTO_C off), so on this port the name resolves to the vendored
 * MbedtlsCryptoBackend: same CryptoBackend interface, same primitives (X25519, SHA-256, HKDF, AES-256-GCM),
 * verified on target against independent OpenSSL vectors by `noise_test` (P1).
 * This directory is searched before third_party/noise_core/include only for the upstream noise files. */
#pragma once
#include <xplat/noise/core/MbedtlsCryptoBackend.h>
namespace musegadgets::noise::core {
using PsaCryptoBackend = MbedtlsCryptoBackend;
} // namespace musegadgets::noise::core
