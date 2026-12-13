#!/usr/bin/env bash
# P5.4.2/P5.4.4 host test: hl_heap_guard vs the SDK's real TLSF + guarded task-create policy. Prints `HEAP GUARD HOST TEST: ...`.
set -u
HERE="$(cd "$(dirname "$0")" && pwd)"
APP="$(cd "$HERE/../.." && pwd)"
SDK_TLSF="${HL_SDK:-$APP/../_deps/bouffalo_sdk}/components/mm/tlsf"
OUT="$(mktemp -d "${TMPDIR:-/tmp}/hl-heapguard-XXXXXX")"
# SL_LOG2 must match the firmware (generated/autoconfig.h CONFIG_MM_TLSF_SL_INDEX_COUNT_LOG2).
SL=$(grep -h "define CONFIG_MM_TLSF_SL_INDEX_COUNT_LOG2" "$APP"/build*/generated/autoconfig.h 2>/dev/null | awk '{print $3}' | sort -u)
[ -z "$SL" ] && SL=5
if [ "$SL" != "5" ]; then echo "HEAP GUARD HOST TEST: FAIL (firmware SL_LOG2=$SL, guard assumes 5)"; exit 1; fi
gcc -std=gnu11 -O1 -Wall -Werror -DHL_PORT_HOST -DCONFIG_MM_TLSF_SL_INDEX_COUNT_LOG2=5 -DCONFIG_MM_TLSF_FL_INDEX_MAX=24 \
    -I "$HERE" -I "$APP/port/include" -I "$SDK_TLSF" \
    -o "$OUT/t" "$HERE/test_heap_guard.c" "$APP/port/hl_heap_guard.c" "$APP/port/hl_freertos_heap.c" -x c "$SDK_TLSF/tlsf.c" -w 2>"$OUT/cc.log"
rc=$?
if [ $rc -ne 0 ]; then cat "$OUT/cc.log"; echo "HEAP GUARD HOST TEST: FAIL (compile)"; exit 1; fi
"$OUT/t" > "$OUT/run.log" 2>&1
rc=$?
grep -E "^(PASS|FAIL)|^  |RESULT" "$OUT/run.log"
res=$(grep -E "^RESULT" "$OUT/run.log")
n_pass=$(grep -c "^PASS" "$OUT/run.log")
# guard against "0 tests = pass"
if [ $rc -eq 0 ] && [ "$n_pass" -ge 35 ]; then echo "HEAP GUARD HOST TEST: $n_pass/$n_pass -> ALL PASS"; s=0; else echo "HEAP GUARD HOST TEST: FAIL ($res)"; s=1; fi
python3 -c "import shutil,sys; shutil.rmtree(sys.argv[1])" "$OUT"
exit $s
