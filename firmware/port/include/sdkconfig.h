/* HomeLink-616: Kconfig values the ported Muse files read (ESP-IDF generates this; here it is hand-kept).
 * The SDK token is NOT stored here: it comes from homelink_secrets.h (git-ignored) when present. */
#pragma once

#define CONFIG_HOMEHUB_BLE_NAME_PREFIX "MuseGadget"
#define CONFIG_HOMEHUB_BLE_NAME_SUFFIX ""

/* Host test builds (-DHL_PORT_HOST) never see the real token: tests stay deterministic and the token stays out of
 * host binaries/logs. */
/* `make ... HL_NO_TOKEN=1` (CONFIG_HL_NO_SDK_TOKEN) builds the image that leaves the factory: no token inside, even
 * when homelink_secrets.h is present on the build machine. Its owner stores their own with `hl_token set`. */
#if !defined(HL_PORT_HOST) && !defined(CONFIG_HL_NO_SDK_TOKEN) && __has_include("homelink_secrets.h")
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
/* SYNC 14aa2e13 stage 2: private bug.report command (upstream sdkconfig.defaults: =y). PSRAM product build only:
 * the 16 KB log ring, its snapshot, the base64 text and the report JSON are all PSRAM allocations
 * (SYNC_NOTES.md section 14), and the command arrives through on_control_command(), which only this build has. */
#define CONFIG_HOMEHUB_SUPPORT_BUG_REPORT 1
#endif
#endif

/* ---- Upstream sync 14aa2e13 (stage 1): switches the new muse/ files read. See SYNC_NOTES.md. ----
 * Everything not listed here stays undefined = off (display, avatar, voice, camera, WASM apps, BLE session
 * CONFIG_MUSE_GADGET_BLE_SESSION, OTA, CONFIG_HOMEHUB_ERROR_REPORT crash report (CONFIG_HOMEHUB_SUPPORT_BUG_REPORT
 * is ON in the PSRAM product build since stage 2, see above),
 * CONFIG_ESP_TLS_CLIENT_SESSION_TICKETS TLS resumption, CONFIG_HOMEHUB_CUSTOM_SERVER_HOSTS, CONFIG_MUSE_BOOTGUARD,
 * CONFIG_MUSE_GADGET_WDT, CONFIG_MUSE_STACKS_IN_PSRAM, CONFIG_ESP_HTTP_CLIENT_ENABLE_CUSTOM_TRANSPORT = no proxy). */
/* #511: no extra daemon requests (display.draw_file etc.); frame buffers stay 12 KB instead of 64 KB under SPIRAM. */
#define CONFIG_HOMEHUB_DAEMON_REQUESTS 0
/* #487 net.forward: off in stage 1 (needs the lwIP input hook + IP_NAPT_PORTMAP + more pcbs; see SYNC_NOTES.md). */
#define CONFIG_HOMEHUB_NET_FORWARD 0
/* #414 identity.c: no product code in the BLE name. */
#define CONFIG_HOMEHUB_BLE_PRODUCT_CODE ""
/* #333 link.register model_id / metadata.model_name. PLACEHOLDER values (SYNC-TODO: product decision; ids starting
 * with "muse-" or "esp-link" are reserved upstream, protocols/DEVICE.md). The old firmware sent "esp-link". */
#define CONFIG_MUSE_DEVICE_MODEL_ID "homelink616"
#define CONFIG_MUSE_DEVICE_MODEL_NAME "HomeLink616"
#define CONFIG_GADGET_PRODUCT_NAME "HomeLink616"

/* ---- Upstream sync 093f5309: new upstream options, all OFF here (upstream's own switches; every use is `#if`).
 * See SYNC_NOTES3.md section 6 for what each one would do. MUSE_NODE_ID_PREFIX and MUSE_DEVICE_FAMILY are
 * deliberately NOT defined anywhere in this tree: a new setup offers gadget-XXXXXX and link.register sends
 * device_family "gadget" (upstream default, owner's decision). ---- */
/* #588 device-key login + VM attestation (needs SNTP wall-clock time, an attestation verifier and a device key
 * from the Muse app's provision_v2): off = the session authenticates with the device token only, as before. */
#define CONFIG_HOMEHUB_DEVICE_KEY_AUTH 0
#define CONFIG_HOMEHUB_DEV_SKIP_ATTESTATION 0
/* Battery products' daily wake window (deep sleep between windows): not this product. */
#define CONFIG_HOMEHUB_DAILY_WAKE 0
