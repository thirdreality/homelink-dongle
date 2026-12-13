# homelink-dongle

Firmware for the ThirdReality HomeLink616 dongle: a port of the Muse gadget SDK "Home Link" to the Bouffalo
BL616CL (Wi-Fi 6 + BLE, RISC-V), built on the unmodified Bouffalo SDK.

This repository is small on purpose. It holds only our own sources, a manifest of pinned versions, and three
scripts. The toolchain and the vendor SDK are downloaded at the pinned versions; they are not copied here.

## Build

```
./bootstrap.sh    # toolchain + Bouffalo SDK + Muse SDK into ./_deps (about 2.5 GB, 5-10 min)
./build.sh        # firmware/build/build_out/homelink616_bl616cl.bin
./verify.sh       # image size and version check + host tests, no board needed
```

Needs Linux x86_64 with `bash curl tar git sha256sum make cmake ninja gcc g++ strings patch python3` and the Python package
`cryptography`. `Dockerfile` gives a known-good environment:

```
docker build -t homelink-dongle-build .
docker run --rm -u $(id -u):$(id -g) -v "$PWD":/work -w /work homelink-dongle-build \
    bash -c "./bootstrap.sh && ./build.sh && ./verify.sh"
```

If you are an AI agent, read `AGENTS.md` first.

## What is pinned (manifest.lock)

| Component | Version | Source |
|---|---|---|
| Toolchain | T-Head Xuantie-900 GCC 10.2.0, V2.6.1 | T-Head download server, checked by SHA-256 |
| Bouffalo SDK | v2.3.37 + 4 commits, unmodified | github.com/bouffalolab/bouffalo_sdk |
| Muse gadget SDK | commit 4268880 | github.com/facebookincubator/muse-gadget-sdk |

## Layout

| Path | Contents |
|---|---|
| `firmware/homelink616/` | Board definition (pin map, LED, key) |
| `firmware/port/` | Our adaptation layer: ESP-IDF stand-ins on the Bouffalo SDK, Wi-Fi, BLE, TLS, tunnel, UI |
| `firmware/muse/` | Files taken from the Muse gadget SDK, plus the two patches we carry |
| `firmware/third_party/noise_core/` | Vendored from the Muse gadget SDK, unmodified |
| `firmware/tests_host/` | Host tests: our port and the upstream files on fakes, real lwIP, real mbedTLS |
| `tools/` | Helper used by the host tests (phone side of BLE pairing) |
| `expected/` | Reference image size, version and boot log lines |
| `docs/` | `PORTING.md` (new board, new peripheral, resource limits), `FLASHING.md` |

## Hardware

Board B1: TRWB20 module with BL616CL (4 MB flash, 4 MB PSRAM in the chip), RGB status LED, one key, USB serial
console. Pin map: `firmware/homelink616/board_homelink.h`.

## Status

- Builds from a clean checkout; host tests pass.
- Version 0.9.0-rc2 has not been run on a board yet. The previous candidate, 0.9.0-rc1, has.
- No over-the-air update; boards are updated over serial (see `docs/FLASHING.md`).

## Device token

The Muse SDK token is not in this repository. To build an image that can talk to the cloud, copy
`firmware/port/include/homelink_secrets.h.example` to `homelink_secrets.h` in the same directory and put your
token in it. That file is git-ignored. Without it the build still succeeds, with an empty token.

## License

Apache-2.0, see `LICENSE` and `NOTICE`.
