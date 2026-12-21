# homelink-dongle

Firmware for the ThirdReality HomeLink616 dongle: a port of the Muse gadget SDK "Home Link" to the Bouffalo
BL616CL (Wi-Fi 6 + BLE, RISC-V), built on the unmodified Bouffalo SDK.

This repository is small on purpose. It holds only our own sources, a manifest of pinned versions, and three
scripts. The toolchain and the vendor SDK are downloaded at the pinned versions; they are not copied here.

## Update a dongle from the browser (no build)

`webflash/` is a flashing page that runs in desktop Chrome or Edge (Web Serial). It carries one firmware image,
`homelink616-0.9.0-rc1-sync4`, which has **no Muse SDK token inside**; after flashing you store your own token on the
dongle from the same page.

1. Get your own token at [gadgets.muse.ai](https://gadgets.muse.ai/settings/sdk-tokens) (Account > SDK tokens); read
   the [Gadget SDK Terms](https://gadgets.muse.ai/sdk-terms) first. The token is personal to you.
2. Open the page: <https://thirdreality.github.io/homelink-dongle/webflash/>, or serve it yourself
   (`cd webflash && python3 -m http.server 8765`, then open `http://localhost:8765`). Opening `index.html` as a file
   does not work: Web Serial needs HTTPS or localhost.
3. Plug the dongle in, click **Connect**, pick the serial port (CH340), click **Flash**.
4. Paste your token under **Your Muse SDK token** and click **Store on the dongle**. The dongle restarts.
5. Add the dongle in the Muse app.

The token goes to the dongle over USB only; the page does not keep it, upload it or log it. Later firmware updates keep
the stored token and the pairing. A dongle that was set up before with another token: hold the side key for 5 seconds
after storing yours, then add it in the Muse app again. On the serial shell (2000000 baud) the same is
`hl_token status | set mgst_... | clear`.

About this image:
- It was built from the sources in `firmware/` (version `homelink616-0.9.0-rc1-sync4`) in our build container. A build
  from this repository has the same version and size; it is not byte-identical, because the image embeds the build
  date and source paths.
- Run on a B1 board on 2026-12-21, through this page: update from the previous firmware, store a token, unplug and
  plug in again (token still there), pairing in the Muse app. Not yet run on a board: removing the token, the long
  press reset with a token stored, and a later firmware update over a stored token.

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
- A token stored on the dongle with `hl_token set` (or the flashing page) is used instead of the one in the build.
  `make ... HL_NO_TOKEN=1` builds without a token even when the header exists.

## Build

```
./bootstrap.sh    # toolchain + Bouffalo SDK + Muse SDK into ./_deps (about 2.5 GB, 5-10 min)
./build.sh        # firmware/build/build_out/homelink616_bl616cl.bin
./verify.sh       # image size and version check + host tests, no board needed
```

Needs Linux x86_64 with `bash curl tar git sha256sum make cmake ninja gcc g++ strings patch pkg-config python3`, the
OpenSSL development files (`libssl-dev`; one upstream host test builds against them) and the Python package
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
| Muse gadget SDK | commit 093f530 | github.com/facebookincubator/muse-gadget-sdk |

## Layout

| Path | Contents |
|---|---|
| `firmware/homelink616/` | Board definition (pin map, LED, key) |
| `firmware/port/` | Our adaptation layer: ESP-IDF stand-ins on the Bouffalo SDK, Wi-Fi, BLE, TLS, tunnel, UI |
| `firmware/muse/` | Files taken from the Muse gadget SDK, plus the patches we carry (`patches/`) |
| `firmware/third_party/` | `noise_core` and `muse_components`, vendored from the Muse gadget SDK |
| `firmware/tests_host/` | Host tests: our port and the upstream files on fakes, real lwIP, real mbedTLS |
| `tools/` | Helper used by the host tests (phone side of BLE pairing), token check used by `build.sh` and CI |
| `webflash/` | Browser flashing page and the image it offers |
| `expected/` | Reference image size, version and boot log lines |
| `docs/` | `PORTING.md` (new board, new peripheral, resource limits), `FLASHING.md` |

## Hardware

Board B1: TRWB20 module with BL616CL (4 MB flash, 4 MB PSRAM in the chip), RGB status LED, one key, USB serial
console. Pin map: `firmware/homelink616/board_homelink.h`.

## Status

- Builds from a clean checkout; host tests pass.
- Version 0.9.0-rc1-sync4 (Muse SDK 093f530) runs on a B1 board: flashing from the browser page, storing a token and
  pairing in the Muse app were done on 2026-12-21. Other functions of this version have not been re-tested on a board.
- Some source comments mention `SYNC_NOTES*.md` and `sync_tools/`. Those are our internal working notes of the
  upstream sync and are not part of this repository.
- No over-the-air update; boards are updated over serial (see `docs/FLASHING.md`).

## License

Apache-2.0, see `LICENSE` and `NOTICE`.
