# AGENTS.md — instructions for an AI agent working in this repository

This file is written for an automated agent. It is rules and pass criteria, not a tutorial.

## Goal

Produce the HomeLink616 firmware image (Bouffalo BL616CL, Muse Home Link port) from a clean machine, and verify it
without hardware.

## The only commands to run

```
./bootstrap.sh    # downloads the pinned toolchain, Bouffalo SDK and Muse SDK into ./_deps (about 2.5 GB, 5-10 min)
./build.sh        # builds firmware/build/build_out/homelink616_bl616cl.bin (about 1 min)
./verify.sh       # checks image size and version, runs the host test suite (about 30 s)
```

Host requirements: Linux x86_64, `bash curl tar git sha256sum make cmake ninja gcc g++ strings patch python3`, and
the Python package `cryptography` (set `HL_PY` to use another interpreter for the tests). `Dockerfile` describes a
known-good environment; using it is optional. If a tool is missing, install it; do not skip the step that needs it.

`bootstrap.sh` is silent for several minutes while it fetches the SDK. That is normal; do not interrupt it.

## The owner's SDK token (read before building for a board)

Every person who builds this firmware uses their own Muse SDK token. The repository has none.

- The token lives in `firmware/port/include/homelink_secrets.h`, which the owner creates from the `.example` file
  next to it (README.md, "Before you build"). It is git-ignored.
- You do not create, fill in, read aloud or move that file. Do not ask the owner to paste the token into the
  conversation, and do not print, log, commit or upload the file, the image built from it, or its build directory.
- An image for a real board: run `HL_REQUIRE_TOKEN=1 ./build.sh`. If it stops because the file is missing or still
  holds the placeholder, stop too: tell the owner to create the file themselves, then build again.
- Checking the build without a board (levels 1 and 2 below): plain `./build.sh` is enough; it builds without a
  token and says `token : NONE`.
- Report the `token` line that `build.sh` prints. It never contains the token.

## Pass criteria

| Level | Criterion | Needs a board |
|---|---|---|
| 1 | `./build.sh` prints `[build] OK` | no |
| 2 | `./verify.sh` prints `[verify] ALL PASS` | no |
| 3 | Flashed board prints the lines in `expected/boot_log.txt` | yes |

Report the level reached and the `size` / `sha256` / `version` lines printed by `build.sh`. Do not claim level 3
without a serial log from a real board.

The image embeds its build date and time, so `sha256` differs on every build while `size` stays the same. Compare
size and version, not the hash. `out/build.log` contains three warnings that are expected: one CMake warning, one
make jobserver warning, and a `CryptographyDeprecationWarning` from the SDK's certificate bundle script.

## Rules

1. Versions are pinned in `manifest.lock`. Do not substitute another toolchain, SDK commit or download URL.
   Bouffalo's newer gcc 14 toolchain is for a later SDK and is not what this firmware was tested with.
2. If a checksum or commit check in `bootstrap.sh` fails: stop and report. Do not bypass the check.
3. If a download fails for network reasons, retry or use the mirror already listed in `manifest.lock`. Nothing else.
4. Never edit files under `_deps/`. The Bouffalo SDK is used unmodified; every adaptation lives in `firmware/`.
5. Never commit `firmware/port/include/homelink_secrets.h` or print its contents. Without it the build uses an
   empty token, which is fine for levels 1 and 2.
6. After any source change, run `./build.sh && ./verify.sh` again. A change is not done until both pass.
7. Do not delete or weaken a host test to make it pass. If a test is wrong, say so and explain.

## Where things are

| Path | What it is | May be edited |
|---|---|---|
| `firmware/homelink616/` | Board definition: pin map, LED and key helpers | yes (this is where a new board starts) |
| `firmware/port/` | Our code: ESP-IDF stand-ins on Bouffalo SDK, Wi-Fi, BLE, TLS, tunnel glue, UI | yes |
| `firmware/muse/` | Files taken from the Muse gadget SDK at `muse/UPSTREAM_COMMIT` | no, see below |
| `firmware/muse/patches/` | The only two changes we carry against upstream | only together with the patched file |
| `firmware/third_party/noise_core/` | Vendored from the Muse SDK, unmodified | no |
| `firmware/tests_host/` | Host tests (fakes, drivers, runners) | yes, to add tests |
| `firmware/CMakeLists.txt`, `defconfig`, `Kconfig` | Build wiring and options | yes |
| `expected/` | What a correct build and boot look like | only with a version change |
| `docs/PORTING.md` | How to add a board or a peripheral, with the resource limits | |
| `docs/FLASHING.md` | How to put the image on a board | |

`firmware/muse/*.c|h` must stay byte-identical to upstream (the host tests compare them), except
`diagnostic_log.h` (include guard), `noise_control.cpp` (patch 0001) and `tunnel_netif.c` (patch 0002).
To change behaviour of upstream code, change `firmware/port/` or add a patch file and update the test that
checks it.

## Hard limits (see docs/PORTING.md for the reasons)

- Build flags `HL_PSRAM=1 HL_PSMALLOC=1` are the product configuration (board B1, BL616CL with 4 MB PSRAM in the
  chip). An image built with `HL_PSRAM=1` hangs at boot on a chip without PSRAM.
- Image size must stay below 1.4 MB (`expected/image.env`).
- On-chip RAM, not PSRAM, is the scarce resource: FreeRTOS task stacks can only come from on-chip RAM.
- The partition table cannot change without a full reflash of every unit.

## Known gaps (state them, do not work around them silently)

- No over-the-air update. Units are updated by serial or browser flashing.
- `GPIO36` is both the user key and the ROM boot strap.
- Levels 1 and 2 are checked automatically; level 3 has only been done by hand.
