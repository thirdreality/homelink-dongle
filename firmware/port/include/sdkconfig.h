/* HomeLink-616: Kconfig values the ported Muse files read (ESP-IDF generates this; here it is hand-kept).
 * The SDK token is NOT stored here: it comes from homelink_secrets.h (git-ignored) when present. */
#pragma once

#define CONFIG_HOMEHUB_BLE_NAME_PREFIX "MuseGadget"
#define CONFIG_HOMEHUB_BLE_NAME_SUFFIX ""

/* Host test builds (-DHL_PORT_HOST) never see the real token: tests stay deterministic and the token stays out of
 * host binaries/logs. */
#if !defined(HL_PORT_HOST) && __has_include("homelink_secrets.h")
#include "homelink_secrets.h"   /* defines CONFIG_GADGET_SDK_TOKEN "mgst_..." */
#endif
#ifndef CONFIG_GADGET_SDK_TOKEN
#define CONFIG_GADGET_SDK_TOKEN ""
#endif
/* P5.1 link_pairing.c: community pairing only (no ESP eFuse ECDSA key on BL616CL). Upstream Kconfig defines the
 * epoch even with EFUSE_AUTH off (range 1..1, default 1); it is only reported when the eFuse signer is active. */
#define CONFIG_HOMEHUB_PAIRING_AUTH_EPOCH 1
/* CONFIG_HOMEHUB_PAIRING_EFUSE_AUTH intentionally undefined (upstream sdkconfig.defaults: =n). */

/* P7.3 (B1, `make ... HL_PSRAM=1`): the PSRAM build takes upstream's PSRAM profile. CONFIG_SPIRAM selects the large
 * session/tunnel buffers (they are allocated with MALLOC_CAP_SPIRAM -> PSRAM heap, see hl_esp_port.c), and
 * CONFIG_HOMEHUB_TUNNEL turns on the home-network tunnel stream + device.discover in noise_control.cpp and
 * hl_link_app.c. The HL_TUNDBG test build keeps the tunnel stream replaced by its harness, so no HOMEHUB_TUNNEL there.
 * The A2 build (no CONFIG_PSRAM) sees neither and stays the control-session-only image. */
#if defined(CONFIG_PSRAM) && !defined(HL_PORT_HOST)
#define CONFIG_SPIRAM 1
#ifndef CONFIG_HL_TUNDBG
#define CONFIG_HOMEHUB_TUNNEL 1
#endif
#endif
