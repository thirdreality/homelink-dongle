#!/usr/bin/env bash
# Download the pinned toolchain, Bouffalo SDK and Muse SDK into ./_deps. Idempotent. Needs: bash curl tar git sha256sum. Uses about 2.5 GB of disk.
set -euo pipefail
cd "$(dirname "$0")"
. ./manifest.lock
D="$PWD/_deps"; mkdir -p "$D"

fetch_git() {  # dir url commit [mirror]
  local dir="$1" url="$2" commit="$3" mirror="${4:-}"
  if [ -d "$dir/.git" ] && [ "$(git -C "$dir" rev-parse HEAD 2>/dev/null)" = "$commit" ]; then
    echo "[bootstrap] $(basename "$dir") already at $commit"; return 0
  fi
  mkdir -p "$dir"; git -C "$dir" init -q 2>/dev/null || true
  local ok=0 u
  for u in "$url" $mirror; do
    echo "[bootstrap] fetching $(basename "$dir") $commit from $u (can take several minutes, no progress output)"
    if git -C "$dir" fetch -q --depth 1 "$u" "$commit"; then ok=1; break; fi
    echo "[bootstrap] fetch from $u failed"
  done
  [ "$ok" = 1 ] || { echo "[bootstrap] ERROR: cannot fetch $(basename "$dir")"; exit 1; }
  git -C "$dir" -c advice.detachedHead=false checkout -q -f FETCH_HEAD
  [ "$(git -C "$dir" rev-parse HEAD)" = "$commit" ] || { echo "[bootstrap] ERROR: $(basename "$dir") is not at $commit"; exit 1; }
}

# 1. toolchain
TC="$D/toolchain"
if [ -x "$TC/bin/riscv64-unknown-elf-gcc" ] && "$TC/bin/riscv64-unknown-elf-gcc" --version | grep -qF "$TOOLCHAIN_GCC_VERSION"; then
  echo "[bootstrap] toolchain already present"
else
  A="$D/toolchain.tar.gz"
  if [ ! -f "$A" ] || [ "$(sha256sum "$A" | cut -d' ' -f1)" != "$TOOLCHAIN_SHA256" ]; then
    echo "[bootstrap] downloading toolchain (about 160 MB)"
    curl -fsSL --retry 3 -o "$A.part" "$TOOLCHAIN_URL" && mv "$A.part" "$A"
  fi
  got="$(sha256sum "$A" | cut -d' ' -f1)"
  [ "$got" = "$TOOLCHAIN_SHA256" ] || { echo "[bootstrap] ERROR: toolchain sha256 is $got, manifest says $TOOLCHAIN_SHA256. Stop; do not bypass."; exit 1; }
  mkdir -p "$TC.tmp" && tar -xzf "$A" -C "$TC.tmp" --strip-components=1 && mv "$TC.tmp" "$TC"
  "$TC/bin/riscv64-unknown-elf-gcc" --version | grep -qF "$TOOLCHAIN_GCC_VERSION" || { echo "[bootstrap] ERROR: unexpected gcc version"; exit 1; }
fi

# 2. Bouffalo SDK (unmodified)  3. Muse SDK (host tests only)
fetch_git "$D/bouffalo_sdk" "$BOUFFALO_SDK_URL" "$BOUFFALO_SDK_COMMIT" "$BOUFFALO_SDK_URL_MIRROR"
fetch_git "$D/muse-gadget-sdk" "$MUSE_SDK_URL" "$MUSE_SDK_COMMIT"

echo "[bootstrap] OK"
echo "  toolchain : $("$TC/bin/riscv64-unknown-elf-gcc" --version | head -1)"
echo "  bouffalo  : $(git -C "$D/bouffalo_sdk" rev-parse --short HEAD)"
echo "  muse      : $(git -C "$D/muse-gadget-sdk" rev-parse --short HEAD)"
