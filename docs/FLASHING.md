# Flashing a HomeLink616 board

Status of this document: the layout and tool names below were read from the pinned Bouffalo SDK. Serial flashing
of earlier builds has been done on real B1 boards with Bouffalo's Windows flashing tool and with the SDK's browser
page. The `make flash` route below has NOT been exercised from this repository; treat it as the SDK's standard
procedure, not as a tested step.

## Route 0: the flashing page in this repository (tested on a B1 board, 2026-12-21)

`webflash/` (also at <https://thirdreality.github.io/homelink-dongle/webflash/>) flashes the whole image over USB
serial without the key: the board's USB serial chip drives reset and boot. It then stores the owner's Muse SDK
token on the dongle. Steps are in `README.md`, "Update a dongle from the browser". Flashing keeps the settings
partition, so Wi-Fi, pairing and a stored token stay.

## Download mode

`GPIO36` is the user key and also the ROM boot strap. Hold the key while applying power (or while resetting) to
enter the ROM's UART download mode. Release it after power-up.

## What goes where (4 MB flash, from `_deps/bouffalo_sdk/bsp/board/bl616cldk/config/partition_cfg_4M.toml`)

| Item | Address | Size |
|---|---|---|
| boot2 (prebuilt, from the SDK) | 0x000000 | 56 KB |
| partition table | 0x00E000 | |
| firmware (`homelink616_bl616cl.bin`) | 0x010000 | slot of 2.0 MB |
| second firmware slot, shared with `mfg` | 0x210000 | 1.41 MB |
| PSM (settings, pairing data) | 0x3E9000 | 32 KB |

Erasing PSM removes Wi-Fi credentials and pairing.

## Route A: SDK command line (untested from this repository)

```
export PATH="$PWD/_deps/toolchain/bin:$PATH" BL_SDK_BASE="$PWD/_deps/bouffalo_sdk"
make -C firmware flash CHIP=bl616cl BOARD=homelink616 BUILD_DIR=build COMX=/dev/ttyUSB0
```

## Route B: browser page from the SDK

`_deps/bouffalo_sdk/tools/bflb_flash_web/` is a static Web Serial page (Chrome or Edge). It writes one whole-flash
image at address 0 and verifies it. Serve it locally with
`python3 -m http.server 8000 --directory _deps/bouffalo_sdk/tools/bflb_flash_web`.
The whole-flash image is produced by `make -C firmware whole ...` (same variables as route A); per the SDK's
`tools/bflb_tools/project_flash.build` it is written to `firmware/<BUILD_DIR>/whole_flash_data.bin`. Not exercised
from this repository.

## After flashing

Open the console (USB serial, 2000000 baud, 8N1), reset the board, and compare with `expected/boot_log.txt`.
