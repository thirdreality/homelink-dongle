# homelink-dongle

Firmware for the ThirdReality HomeLink616 dongle: a port of the Muse gadget SDK "Home Link" to the Bouffalo
BL616CL (Wi-Fi 6 + BLE, RISC-V), built on the unmodified Bouffalo SDK.

This repository is small on purpose. It holds only our own sources, a manifest of pinned versions, and three
scripts. The toolchain and the vendor SDK are downloaded at the pinned versions; they are not copied here.

## Before you build: your own Muse SDK token

This repository contains no Muse SDK token, and ThirdReality does not supply one. A dongle can be set up with Muse
only if its firmware carries a token, and that token has to be your own:

1. Sign in at [gadgets.muse.ai](https://gadgets.muse.ai/settings/sdk-tokens) (Account > SDK tokens) and generate
   a token (`mgst_...`). Read the [Gadget SDK Terms](https://gadgets.muse.ai/sdk-terms) first. The token is personal
   to you; the devices that use it and what they do are your responsibility, and the limits in those terms apply
   to you.
2. Put it in the build, yourself, in an editor:
   ```
   cp firmware/port/include/homelink_secrets.h.example firmware/port/include/homelink_secrets.h
   # then replace your-token-here with your token
   ```
   The file is git-ignored. Do not paste the token into a chat, an issue or a commit.
3. Build (next section), yourself or by handing this repository to an AI agent.

`build.sh` checks the file and prints `token : set` or `token : NONE`; it never prints the token. It stops if the
placeholder is still there, and with `HL_REQUIRE_TOKEN=1` it also stops when there is no token at all.

- An image built with a token contains it. Do not share that image or its build directory; share the source and
  let the other person build with their own token.
- An image built without a token boots, but cannot be set up with Muse. It is what CI builds, and it is enough for
  `verify.sh`.
- To change the token, edit the file and build again. A board that was already set up has to be set up again.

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

## License

Apache-2.0, see `LICENSE` and `NOTICE`.
