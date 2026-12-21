#!/usr/bin/env bash
# Check a build without a board: image size against expected/, then the host test suite.
# Usage: ./verify.sh [build_dir_name]    Needs: gcc and g++ (host), python3 with the "cryptography" package, patch,
# pkg-config and the OpenSSL development files (libssl-dev).
set -uo pipefail
cd "$(dirname "$0")"
B="${1:-build}"; rc=0
. expected/image.env
BIN="firmware/$B/build_out/homelink616_bl616cl.bin"
if [ -f "$BIN" ]; then
  sz=$(stat -c %s "$BIN")
  if [ "$sz" -ge "$IMAGE_MIN_BYTES" ] && [ "$sz" -le "$IMAGE_MAX_BYTES" ]; then echo "[verify] image size $sz bytes: within $IMAGE_MIN_BYTES..$IMAGE_MAX_BYTES"
  else echo "[verify] FAIL image size $sz bytes outside $IMAGE_MIN_BYTES..$IMAGE_MAX_BYTES"; rc=1; fi
  v=$(strings "$BIN" | grep -E '^homelink616-[0-9]' | sort -u | head -1)
  [ "$v" = "$IMAGE_VERSION" ] && echo "[verify] version string $v" || { echo "[verify] FAIL version string '$v', expected '$IMAGE_VERSION'"; rc=1; }
else echo "[verify] FAIL no image at $BIN (run ./build.sh)"; rc=1; fi
for t in gcc g++ patch strings pkg-config; do command -v $t >/dev/null || { echo "[verify] FAIL host tool '$t' missing"; rc=1; }; done
pkg-config --exists openssl 2>/dev/null || { echo "[verify] FAIL OpenSSL development files missing (libssl-dev): an upstream host test would be skipped"; rc=1; }
PY="${HL_PY:-python3}"
"$PY" -c "import cryptography" 2>/dev/null || { echo "[verify] FAIL python package 'cryptography' missing for $PY (pip install cryptography, or set HL_PY)"; rc=1; }
mkdir -p out
echo "[verify] host tests (under a minute), log: out/host_tests.log"
HL_PY="$PY" bash firmware/tests_host/run_p2_host.sh > out/host_tests.log 2>&1 || rc=1
grep -v "^PASS" out/host_tests.log | grep -E "^== |^FAIL|^ERR|  DIFF|FAILED$|TEST: FAIL|HOST SUITE"
grep -q "^HOST SUITE .*: PASS$" out/host_tests.log || rc=1
[ $rc = 0 ] && echo "[verify] ALL PASS" || echo "[verify] FAILED"
exit $rc
