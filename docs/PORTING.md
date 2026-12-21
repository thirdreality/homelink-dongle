# Porting guide: a new board, a new peripheral

Read `AGENTS.md` first. This file explains where a change goes and which limits it must respect. Numbers marked
"measure" must be measured on the build or board in question; do not copy them from here.

## How the firmware is put together

```
firmware/main.c                 SDK start-up, shell, brings up Wi-Fi/BLE stacks
firmware/hl_io.c                board bring-up print, LED and key shell commands
firmware/homelink616/           the board: pin map and GPIO helpers
firmware/port/                  everything the Muse code expects from ESP-IDF, implemented on the Bouffalo SDK
firmware/muse/                  Muse gadget SDK application files, unmodified except two patches
firmware/third_party/noise_core Noise protocol core from the Muse SDK
```

The Muse files were written for ESP-IDF. They are compiled unchanged against stand-in headers in
`firmware/port/include/` (`esp_*.h`, `freertos/*.h`, `nvs.h`, ...). Those stand-ins are only on the include path
of the Muse and port sources, so the Bouffalo SDK never sees them. `firmware/CMakeLists.txt` lists, group by
group, which sources get which include path and flags.

## Adding a board

The board directory is outside the SDK so that the SDK stays an unmodified checkout.

1. Copy `firmware/homelink616/` to `firmware/<newboard>/`. It has three files:
   `CMakeLists.txt` (reuses the SDK's `bl616cldk` board code for clocks, console, flash and RF),
   `board_homelink.h` (pin map), `board_homelink.c` (LED PWM and key helpers).
2. Change the pin map. Keep the function names (`hl_board_init`, `hl_led_pwm`, `hl_key_pressed`, ...); the UI
   code in `firmware/port/hl_ui.c` calls them.
3. Build with `BOARD=<newboard>` (edit the `make` line in `build.sh`, or add a second script). The SDK looks for
   the board directory inside `firmware/`. Also replace the two `.../homelink616` include paths in
   `firmware/CMakeLists.txt`.
4. If the chip variant has no PSRAM, build without `HL_PSRAM=1`. That configuration has no home-network tunnel.

Pins used on HomeLink616 B1: LED red `GPIO9`, green `GPIO8`, blue `GPIO6` (active high, PWM0), key `GPIO36`
(pressed reads 1, also the boot strap), console `GPIO34/35`, spare `GPIO10`.

## Adding a peripheral (for example a radar module on UART or SPI)

1. Driver: a new `firmware/port/hl_<name>.c` with its header in `firmware/port/include/`. Use the Bouffalo SDK
   driver API (`bflb_uart.h`, `bflb_spi.h`, `bflb_gpio.h`) directly; do not go through the ESP stand-ins.
2. Pins: add them to the board header, not to the driver.
3. Build wiring: add the file to a source group in `firmware/CMakeLists.txt` with
   `INCLUDE_DIRECTORIES` containing `port/include` and the board directory, and `-Wall;-Werror`.
4. Task: create it with `hl_task_create_guarded()` (`firmware/port/include/hl_heap_guard.h`) rather than calling
   `xTaskCreate` directly (see "Memory" below).
5. Shell command for bring-up: `SHELL_CMD_EXPORT_ALIAS(...)`, as the existing `hl_*` commands do.
6. Host test: put the logic that does not touch hardware in its own file and add a test under
   `firmware/tests_host/`, called from `run_p2_host.sh`. The existing tests show the pattern: a fake platform
   header directory, the real source file, a small driver.
7. Reporting to the Muse cloud or app: that is a change in what the gadget advertises and answers. Check the Muse
   SDK for the corresponding command or capability before adding one here.

`GPIO10` is the only spare pin brought out on the B1 board. A UART peripheral also needs a free UART; the console
uses one.

## Memory: the limit that decides most designs

The BL616CL has three places to allocate from:

| Region | Use | Constraint |
|---|---|---|
| OCRAM (on-chip) | FreeRTOS task stacks and control blocks, default heap | Smallest and most contended. Stacks can only come from here. |
| WRAM (on-chip, shared with Wi-Fi) | Wi-Fi buffers, lwIP pbufs, overflow from OCRAM | Shared with the radio; the Wi-Fi share is capped in `defconfig`. |
| PSRAM (4 MB, B1 only) | Large buffers, NAPT table, big mallocs when `HL_PSMALLOC=1` | Plenty free. Not usable for task stacks. |

Consequences:

- A new task costs on-chip RAM for its whole stack. Measure the high-water mark and size the stack from it.
- Long-running operation fragments OCRAM. `hl_heap_guard.c` reserves static stack slots and refuses a task
  creation that would leave too little contiguous OCRAM. Use it.
- Large buffers (more than a few KB) should go to PSRAM.
- Largest free block per region: `hl_heap_ocram_largest()` and `hl_heap_wram_largest()` in
  `firmware/port/include/hl_heap_guard.h`. Print them before and after your change. (`hl_heap` on the shell is a
  test probe for the guard, not a status command.)

## Flash

- Image size: see `expected/image.env`. The reference build is about 1.23 MB.
- The second firmware slot in the partition table is 1.41 MB. Staying below it keeps a later dual-slot update
  possible, which is why the upper bound in `expected/image.env` is 1.4 MB.
- Settings live in the 32 KB PSM partition (LittleFS key-value store, `firmware/port/hl_nvs_lfs.c`).
- Changing the partition table requires a full reflash of every unit.

## Updating to a newer Muse SDK

1. `firmware/muse/UPSTREAM_COMMIT` names the commit the carried files came from.
2. Replace the carried files with the new upstream versions, re-apply the current patches in
   `firmware/muse/patches/` (0003 to 0005; 0001 and 0002 are superseded and kept for reference), set
   `MUSE_SDK_COMMIT` in `manifest.lock` and `UPSTREAM_COMMIT` to the new commit.
3. `./bootstrap.sh && ./build.sh && ./verify.sh`. The host tests compare the carried files with upstream and
   compile upstream's own tests against them, so a mismatch shows up here.
4. New upstream code usually needs new stand-ins in `firmware/port/include/`; the compiler errors list them.

## Updating the Bouffalo SDK or the toolchain

Change the commit or URL in `manifest.lock`, run the three scripts, and then test on a board. A newer SDK can
change heap placement and Wi-Fi memory use, which host tests do not cover.
