#!/bin/bash
# Host regression for HomeLink P2: our port shims + unmodified upstream Muse files on a fake lfs_kv.
# Also runs the upstream Muse host tests against our vendored copies (+ SDK cJSON so wifi_known is not skipped).
set -u
A=$(cd "$(dirname "$0")/.." && pwd)
SDK=${HL_SDK:-$(cd "$A/../_deps/bouffalo_sdk" && pwd)}
UP=${HL_MUSE_UP:-$(cd "$A/../_deps/muse-gadget-sdk/esp32" && pwd)}
PY=${HL_PY:-python3}   # needs the "cryptography" package
export HL_SDK=$SDK HL_MUSE_UP=$UP
OUT=$(mktemp -d "${TMPDIR:-/tmp}/hl-host-XXXX")
trap 'rm -r "$OUT"' EXIT
CFLAGS="-std=gnu11 -Wall -Wextra -Werror -DHL_PORT_HOST -DDIAGNOSTIC_LOG_CAPACITY_BYTES=4096 -include sdkconfig.h"
INC="-I$A/tests_host/fakes -I$A/port/include -I$A/muse -I$SDK/components/fs/littlefs/lfs_kv -I$SDK/components/utils/cjson"
SRCS="$A/tests_host/test_port_p2.c $A/tests_host/fake_lfs_kv.c $A/port/hl_nvs_lfs.c $A/port/hl_esp_port.c
      $A/muse/config_store.c $A/muse/wifi_known.c $A/muse/diagnostic_log.c $A/muse/identity.c $A/muse/stack_monitor.c
      $A/muse/pairing_transcript.c $A/muse/pairing_signer_policy.c"
rc=0
echo "== [1] port layer + upstream files on fake lfs_kv (-Werror)"
# cJSON is third-party: compile it without -Werror
gcc -std=gnu11 -O1 -I$SDK/components/utils/cjson -c $SDK/components/utils/cjson/cJSON.c -o $OUT/cJSON.o || rc=1
gcc $CFLAGS $INC $SRCS $OUT/cJSON.o -lm -o $OUT/p2 && $OUT/p2 || rc=1

echo "== [2] vendored muse/*.c identical to upstream (only diagnostic_log.h has the #ifndef guard)"
for f in config_store wifi_known diagnostic_log identity pairing_transcript pairing_signer_policy stack_monitor; do
  cmp -s "$A/muse/$f.c" "$UP/main/$f.c" || { echo "  DIFF $f.c"; rc=1; }
  [ "$f" = diagnostic_log ] || cmp -s "$A/muse/$f.h" "$UP/main/$f.h" || { echo "  DIFF $f.h"; rc=1; }
done
echo "  checked"

echo "== [3] upstream Muse host tests (CJSON_SOURCE_DIR=SDK cJSON)"
# Clear PYTHONPATH: a caller's PYTHONPATH with another `tests` package shadows upstream's (import errors, 0 tests).
# Output goes to a file (no pipe) so the unittest exit code is not lost.
(cd "$UP" && env -u PYTHONPATH CJSON_SOURCE_DIR=$SDK/components/utils/cjson timeout 240 python3 -m unittest \
   tests.test_link_config_store tests.test_link_wifi_known tests.test_link_diagnostic_log \
   tests.test_link_pairing_transcript tests.test_link_pairing_signer_policy > "$OUT/up.log" 2>&1) || rc=1
tail -3 "$OUT/up.log"
grep -q "^Ran 12 tests" "$OUT/up.log" || { echo "  expected 12 upstream tests to run"; rc=1; }

echo "== [4] P3 wifi_mgr (port/hl_wifi_mgr.c) on scripted fake platform (-Werror)"
gcc -std=gnu11 -Wall -Wextra -Werror -DHL_PORT_HOST -I$A/tests_host/fakes -I$A/port/include -I$A/muse \
    $A/tests_host/test_wifi_p3.c $A/port/hl_wifi_mgr.c -o $OUT/p3 && $OUT/p3 || rc=1
cmp -s "$A/muse/wifi_mgr.h" "$UP/main/wifi_mgr.h" || { echo "  DIFF wifi_mgr.h"; rc=1; }

echo "== [5] P4 ble_server (port/hl_ble_server.c + pairing stub) on scripted fake platform (-Werror)"
gcc -std=gnu11 -Wall -Wextra -Werror -DHL_PORT_HOST -include sdkconfig.h -I$A/tests_host/fakes -I$A/port/include \
    -I$A/muse -I$SDK/components/utils/cjson -I$SDK/components/crypto/mbedtls/mbedtls_v3/include \
    $A/tests_host/test_ble_p4.c $A/port/hl_ble_server.c $A/port/hl_link_pairing_stub.c $OUT/cJSON.o -lm \
    -Wl,--wrap=link_pairing_handle_client_hello -o $OUT/p4 && $OUT/p4 || rc=1
for h in ble_server.h link_pairing.h; do cmp -s "$A/muse/$h" "$UP/main/$h" || { echo "  DIFF $h"; rc=1; }; done

echo "== [6] upstream BLE contract tests pointed at port/hl_ble_server.c"
(cd "$UP" && env -u PYTHONPATH HL_BLE_SERVER_C="$A/port/hl_ble_server.c" timeout 120 python3 "$A/tests_host/run_ble_contract.py") || rc=1

echo "== [7] P5.1 upstream link_pairing handshake harness (real crypto) on vendored muse/link_pairing.c + SDK mbedtls 3.6.5"
cmp -s "$A/muse/link_pairing.c" "$UP/main/link_pairing.c" || { echo "  DIFF link_pairing.c"; rc=1; }
MB=$SDK/components/crypto/mbedtls/mbedtls_v3
cat > $OUT/mbcfg.h <<'CFG'
#pragma once
#define MBEDTLS_PLATFORM_C
#define MBEDTLS_BIGNUM_C
#define MBEDTLS_ECP_C
#define MBEDTLS_ECP_DP_SECP256R1_ENABLED
#define MBEDTLS_ECDSA_C
#define MBEDTLS_ECDSA_DETERMINISTIC
#define MBEDTLS_ASN1_PARSE_C
#define MBEDTLS_ASN1_WRITE_C
#define MBEDTLS_MD_C
#define MBEDTLS_SHA256_C
#define MBEDTLS_SHA224_C
#define MBEDTLS_HKDF_C
#define MBEDTLS_HMAC_DRBG_C
#define MBEDTLS_AES_C
#define MBEDTLS_CIPHER_C
#define MBEDTLS_GCM_C
#define MBEDTLS_BASE64_C
#define MBEDTLS_CTR_DRBG_C
#define MBEDTLS_ENTROPY_C
#define MBEDTLS_PSA_CRYPTO_C
CFG
mkdir -p $OUT/mb $OUT/shim/mbedtls/private
printf '#pragma once\n#include <mbedtls/gcm.h>\n' > $OUT/shim/mbedtls/private/gcm.h
: > $OUT/shim/sdkconfig.h
for f in $MB/library/*.c; do
  gcc -std=gnu11 -O1 -I$MB/include -I$MB/library "-DMBEDTLS_CONFIG_FILE=\"$OUT/mbcfg.h\"" -c $f -o $OUT/mb/$(basename $f .c).o 2>/dev/null
done
ar rcs $OUT/libmb.a $OUT/mb/*.o
for en in 0 1; do
  gcc -std=c11 -Wall -Wextra -Werror -Wno-unused-function -Wno-unused-variable -DTEST_PAIRING_EFUSE_AUTH=$en \
      "-DMBEDTLS_CONFIG_FILE=\"$OUT/mbcfg.h\"" -I$A/muse -I$OUT/shim -I$UP/tests/pairing_fakes \
      -I$SDK/components/utils/cjson -I$MB/include $UP/tests/link_pairing_handshake_harness.c \
      $A/muse/pairing_transcript.c $A/muse/pairing_signer_policy.c $OUT/cJSON.o $OUT/libmb.a -lm -o $OUT/hs$en \
    && $OUT/hs$en | tee $OUT/hs$en.log && grep -q "^PASS actual pairing: eFuse=$en" $OUT/hs$en.log || { echo "  handshake eFuse=$en FAILED"; rc=1; }
done
echo "  interop: vendored link_pairing.c vs independent phone side (tools/hl_mobile.py)"
gcc -std=c11 -Wall -Wextra -Werror -Wno-unused-function -Wno-unused-variable -DTEST_PAIRING_EFUSE_AUTH=0 \
    "-DMBEDTLS_CONFIG_FILE=\"$OUT/mbcfg.h\"" -I$A/muse -I$OUT/shim -I$UP/tests/pairing_fakes \
    -I$SDK/components/utils/cjson -I$MB/include $A/tests_host/pairing_interop.c \
    $A/muse/pairing_transcript.c $A/muse/pairing_signer_policy.c $OUT/cJSON.o $OUT/libmb.a -lm -o $OUT/interop \
  && env -u PYTHONPATH "$PY" -B $A/tests_host/pairing_interop.py $OUT/interop \
  || rc=1

echo "== [8] P5.2 upstream vm_api.c over port/hl_http_client.c (esp_http_client shim) vs scripted local HTTP server"
for f in vm_api.c vm_api.h; do cmp -s "$A/muse/$f" "$UP/main/$f" || { echo "  DIFF $f"; rc=1; }; done
gcc -std=gnu11 -Wall -Wextra -Werror -DHL_PORT_HOST -include sdkconfig.h -I$A/tests_host/fakes -I$A/port/include \
    -I$A/muse -I$SDK/components/utils/cjson $A/tests_host/http_p52_driver.c $A/muse/vm_api.c $A/port/hl_http_client.c \
    $A/tests_host/fake_http_plat.c $A/port/hl_esp_port.c $OUT/cJSON.o -lm -o $OUT/http52 \
  && env -u PYTHONPATH "$PY" -B $A/tests_host/test_http_p52.py $OUT/http52 \
  || rc=1

echo "== [9] P5.4 port/hl_net.c (connect fallback: system DNS -> public DNS, cache) + port/hl_dns.c codec, ASan/UBSan"
gcc -std=gnu11 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-omit-frame-pointer -DHL_PORT_HOST \
    -I$A/tests_host/net_shim -I$A/port/include $A/tests_host/net_p53_driver.c $A/port/hl_net.c $A/port/hl_dns.c \
    -o $OUT/net54 \
  && env -u PYTHONPATH "$PY" -B $A/tests_host/test_net_p53.py $OUT/net54 \
  || rc=1

echo "== [10] P5.4.2/P5.4.4 port/hl_heap_guard.c (+static stack slots) vs SDK TLSF (components/mm/tlsf) + guarded task-create policy"
bash $A/tests_host/heap_guard/run_heap_guard.sh | grep -E "FAIL|HEAP GUARD HOST TEST" || rc=1
bash $A/tests_host/heap_guard/run_heap_guard.sh > /dev/null 2>&1 || rc=1

echo "== [11] P5.4.3 muse/noise_control.cpp = upstream + patches/0001 only; RX liveness timeout (extracted block)"
env -u PYTHONPATH python3 -B $A/tests_host/test_noise_liveness.py | grep -E "FAIL|NOISE LIVENESS HOST TEST" ; [ ${PIPESTATUS[0]} = 0 ] || rc=1

echo "== [12] P6 port/hl_ui_logic.c vs upstream led_status.c/button.c (compiled unmodified), led_status.h/button.h identical"
for f in led_status.h button.h; do cmp -s "$A/muse/$f" "$UP/main/$f" || { echo "  DIFF $f"; rc=1; }; done
bash $A/tests_host/ui_p6/run_ui_p6.sh $OUT | grep -E "FAIL|UI P6 HOST TEST" ; [ ${PIPESTATUS[0]} = 0 ] || rc=1

echo "== [13] P7.2 tunnel netif (upstream + patches/0002) + NAPT on the SDK's real lwIP, packets from port/hl_tun_pkt.c"
bash $A/tests_host/tunnel_p72/run_tunnel_p72.sh | grep -E "^ERR|patches/0002|P7.2 TUNNEL HOST TEST|^INFO 140" ; [ ${PIPESTATUS[0]} = 0 ] || rc=1

echo "HOST SUITE (P2+P3+P4+P5.1+P5.2+P5.4+P5.4.2+P5.4.3+P5.4.4+P6+P7.2): $([ $rc = 0 ] && echo PASS || echo FAIL)"
exit $rc
