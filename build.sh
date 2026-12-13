#!/usr/bin/env bash
# Build the HomeLink616 firmware with the pinned toolchain and SDK from ./_deps. Run ./bootstrap.sh first.
# Usage: ./build.sh [build_dir_name]     (default: build)   Needs: make cmake ninja python3.
set -euo pipefail
cd "$(dirname "$0")"
B="${1:-build}"
TC="$PWD/_deps/toolchain/bin"; export BL_SDK_BASE="$PWD/_deps/bouffalo_sdk"
[ -x "$TC/riscv64-unknown-elf-gcc" ] && [ -f "$BL_SDK_BASE/project.build" ] || { echo "[build] ERROR: run ./bootstrap.sh first"; exit 1; }
S=firmware/port/include/homelink_secrets.h
[ -f "$S" ] || echo "[build] NOTE: $S not found. The image builds, but has an empty Muse SDK token (see $S.example)."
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
