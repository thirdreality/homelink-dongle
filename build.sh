#!/usr/bin/env bash
# Build the HomeLink616 firmware with the pinned toolchain and SDK from ./_deps. Run ./bootstrap.sh first.
# Usage: ./build.sh [build_dir_name]     (default: build)   Needs: make cmake ninja python3.
set -euo pipefail
cd "$(dirname "$0")"
B="${1:-build}"
TC="$PWD/_deps/toolchain/bin"; export BL_SDK_BASE="$PWD/_deps/bouffalo_sdk"
[ -x "$TC/riscv64-unknown-elf-gcc" ] && [ -f "$BL_SDK_BASE/project.build" ] || { echo "[build] ERROR: run ./bootstrap.sh first"; exit 1; }
# The Muse SDK token is the builder's own (README.md, "Before you build"). It is checked here and never printed.
# HL_REQUIRE_TOKEN=1 makes a missing token an error: use it for an image that is meant to go on a board.
S=firmware/port/include/homelink_secrets.h
t=0; python3 tools/hl_token_check.py source "$S" || t=$?
case "$t" in
  0) TOKEN="set (your own token is inside this image: do not share the image or the build directory)" ;;
  3) TOKEN="NONE (this image cannot be set up with Muse; see README.md, \"Before you build\")"
     [ "${HL_REQUIRE_TOKEN:-0}" = 1 ] && { echo "[build] ERROR: HL_REQUIRE_TOKEN=1 and no token. Create $S from $S.example first."; exit 1; } ;;
  *) echo "[build] ERROR: fix $S (see $S.example), or remove it to build without a token."; exit 1 ;;
esac
export PATH="$TC:$PATH"
mkdir -p out
# HL_PSRAM=1 HL_PSMALLOC=1: the B1 board (4 MB PSRAM module). This is the only supported product configuration.
make -C firmware CHIP=bl616cl BOARD=homelink616 CROSS_COMPILE=riscv64-unknown-elf- HL_PSRAM=1 HL_PSMALLOC=1 \
     BUILD_DIR="$B" -j"$(nproc)" > "out/$B.log" 2>&1 || { tail -40 "out/$B.log"; echo "[build] FAILED, full log: out/$B.log"; exit 1; }
BIN="firmware/$B/build_out/homelink616_bl616cl.bin"
[ -f "$BIN" ] || { echo "[build] ERROR: $BIN missing, see out/$B.log"; exit 1; }
echo "[build] OK"
echo "  image  : $BIN"
echo "  size   : $(stat -c %s "$BIN") bytes"
echo "  sha256 : $(sha256sum "$BIN" | cut -d' ' -f1)"
echo "  version: $(strings "$BIN" | grep -E '^homelink616-[0-9]' | sort -u | head -1)"
echo "  token  : $TOKEN"
# The image must agree with what was configured: a token only when one was set, and never otherwise.
i=0; python3 tools/hl_token_check.py image "$BIN" > "out/$B.token.txt" || i=$?
if [ "$t" = 0 ] && [ "$i" != 0 ]; then echo "[build] ERROR: a token was configured but the image has none (out/$B.token.txt)"; exit 1; fi
if [ "$t" = 3 ] && [ "$i" = 0 ]; then echo "[build] ERROR: no token was configured but the image carries one (out/$B.token.txt)"; exit 1; fi
