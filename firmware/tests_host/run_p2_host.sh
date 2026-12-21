#!/bin/bash
# Host regression for HomeLink P2: our port shims + unmodified upstream Muse files on a fake lfs_kv.
# Also runs the upstream Muse host tests against our vendored copies (+ SDK cJSON so wifi_known is not skipped).
set -u
A=$(cd "$(dirname "$0")/.." && pwd)
SDK=${HL_SDK:-$(cd "$A/../_deps/bouffalo_sdk" && pwd)}
PY=${HL_PY:-python3}   # needs the "cryptography" package
# Upstream reference = the Muse SDK checkout that bootstrap.sh pins to muse/UPSTREAM_COMMIT (manifest.lock).
UP=${HL_MUSE_UP:-$(cd "$A/../_deps/muse-gadget-sdk/esp32" && pwd)}
[ "$(git -C "$UP" rev-parse HEAD 2>/dev/null)" = "$(cat "$A/muse/UPSTREAM_COMMIT")" ] \
  || { echo "upstream checkout missing or not at muse/UPSTREAM_COMMIT: run ./bootstrap.sh"; exit 2; }
export HL_SDK=$SDK HL_MUSE_UP=$UP MUSE_UPSTREAM=$UP
# Scratch dir is left behind on purpose (no delete commands in this tree's scripts); TMPDIR is pruned by the host.
OUT=$(mktemp -d "${TMPDIR:-/tmp}/hl-host-XXXX")
# Headers of the upstream components vendored for 093f5309 (same list as HL_UPC_INC in CMakeLists.txt).
UPCD=$A/third_party/muse_components
UPCI="-I$UPCD/muse_restart/include -I$UPCD/network_proxy/include -I$UPCD/secure_random/include -I$UPCD/muse -I$UPCD/log_tee/include -I$UPCD/noise_device_key_auth/include"
CFLAGS="-std=gnu11 -Wall -Wextra -Werror -DHL_PORT_HOST -DDIAGNOSTIC_LOG_CAPACITY_BYTES=4096 -include sdkconfig.h"
INC="-I$A/tests_host/fakes -I$A/port/include -I$A/muse $UPCI -I$SDK/components/fs/littlefs/lfs_kv -I$SDK/components/utils/cjson"
SRCS="$A/tests_host/test_port_p2.c $A/tests_host/fake_lfs_kv.c $A/port/hl_nvs_lfs.c $A/port/hl_esp_port.c
      $A/muse/config_store.c $A/muse/wifi_known.c $A/muse/diagnostic_log.c $A/muse/identity.c $A/muse/stack_monitor.c
      $A/muse/pairing_transcript.c $A/muse/pairing_signer_policy.c
      $A/third_party/muse_components/network_proxy/network_proxy.c
      $A/muse/device_key.c $A/third_party/muse_components/log_tee/log_tee.c $A/muse/link_events.c"
rc=0
echo "== [1] port layer + upstream files on fake lfs_kv (-Werror)"
# cJSON is third-party: compile it without -Werror
gcc -std=gnu11 -O1 -I$SDK/components/utils/cjson -c $SDK/components/utils/cjson/cJSON.c -o $OUT/cJSON.o || rc=1
gcc $CFLAGS $INC $SRCS $OUT/cJSON.o -lm -o $OUT/p2 && $OUT/p2 || rc=1

echo "== [2] vendored muse/*.c identical to upstream (only diagnostic_log.h has the #ifndef guard)"
for f in config_store wifi_known diagnostic_log identity pairing_transcript pairing_signer_policy stack_monitor device_key; do
  cmp -s "$A/muse/$f.c" "$UP/main/$f.c" || { echo "  DIFF $f.c"; rc=1; }
  [ "$f" = diagnostic_log ] || cmp -s "$A/muse/$f.h" "$UP/main/$f.h" || { echo "  DIFF $f.h"; rc=1; }
done
echo "  checked"

echo "== [3] upstream Muse host tests (CJSON_SOURCE_DIR=SDK cJSON)"
# Clear PYTHONPATH: a caller's PYTHONPATH with another `tests` package shadows upstream's (import errors, 0 tests).
# Output goes to a file (no pipe) so the unittest exit code is not lost.
(cd "$UP" && env -u PYTHONPATH CJSON_SOURCE_DIR=$SDK/components/utils/cjson timeout 240 "$PY" -m unittest \
   tests.test_link_config_store tests.test_link_wifi_known tests.test_link_diagnostic_log \
   tests.test_link_pairing_transcript tests.test_link_pairing_signer_policy > "$OUT/up.log" 2>&1) || rc=1
tail -3 "$OUT/up.log"
# SYNC 093f5309: 8 (was 12): upstream removed 4 test methods from these modules (see SYNC_NOTES3.md).
grep -q "^Ran 8 tests" "$OUT/up.log" || { echo "  expected 8 upstream tests to run"; rc=1; }

echo "== [4] P3 wifi_mgr (port/hl_wifi_mgr.c) on scripted fake platform (-Werror)"
gcc -std=gnu11 -Wall -Wextra -Werror -DHL_PORT_HOST -I$A/tests_host/fakes -I$A/port/include -I$A/muse $UPCI \
    $A/tests_host/test_wifi_p3.c $A/port/hl_wifi_mgr.c -o $OUT/p3 && $OUT/p3 || rc=1
cmp -s "$A/muse/wifi_mgr.h" "$UP/main/wifi_mgr.h" || { echo "  DIFF wifi_mgr.h"; rc=1; }

echo "== [5] P4 ble_server (port/hl_ble_server.c + pairing stub) on scripted fake platform (-Werror)"
gcc -std=gnu11 -Wall -Wextra -Werror -DHL_PORT_HOST -include sdkconfig.h -I$A/tests_host/fakes -I$A/port/include \
    -I$A/muse $UPCI -I$SDK/components/utils/cjson -I$SDK/components/crypto/mbedtls/mbedtls_v3/include \
    $A/tests_host/test_ble_p4.c $A/port/hl_ble_server.c $A/port/hl_link_pairing_stub.c $OUT/cJSON.o -lm \
    $A/third_party/muse_components/network_proxy/network_proxy.c $A/muse/device_key.c \
    -Wl,--wrap=link_pairing_handle_client_hello -Wl,--wrap=link_pairing_decrypt_command \
    -Wl,--wrap=link_pairing_session_confirmed -Wl,--wrap=link_pairing_mark_provisioning_active \
    -Wl,--wrap=link_pairing_provisioning_session_valid -Wl,--wrap=link_pairing_encrypt_status \
    -o $OUT/p4 && $OUT/p4 || rc=1
for h in ble_server.h link_pairing.h; do cmp -s "$A/muse/$h" "$UP/main/$h" || { echo "  DIFF $h"; rc=1; }; done

echo "== [6] upstream BLE contract tests pointed at port/hl_ble_server.c"
(cd "$UP" && env -u PYTHONPATH HL_BLE_SERVER_C="$A/port/hl_ble_server.c" timeout 120 "$PY" "$A/tests_host/run_ble_contract.py") || rc=1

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
# SYNC 14aa2e13: the harness now also needs token_fp.c and upstream's secure_random.c with a faked BT controller
# (flags as in upstream tests/test_link_pairing_handshake.py; gadget=0 only: CONFIG_MUSE_GADGET_BLE_AUDIO is off here).
PAIR_DEFS="-DCONFIG_MUSE_GADGET_BLE_AUDIO=0 -DCONFIG_BT_CONTROLLER_ENABLED=1"
PAIR_INC="-I$A/muse $UPCI -I$OUT/shim -I$UP/tests/pairing_fakes -I$UP/tests/secure_random_fakes -I$SDK/components/utils/cjson -I$MB/include"
PAIR_SRCS="$A/muse/pairing_transcript.c $A/muse/pairing_signer_policy.c $A/muse/token_fp.c $UP/components/secure_random/secure_random.c"
cmp -s "$A/muse/token_fp.c" "$UP/main/token_fp.c" || { echo "  DIFF token_fp.c"; rc=1; }
for en in 0 1; do
  gcc -std=c11 -Wall -Wextra -Werror -Wno-unused-function -Wno-unused-variable -DTEST_PAIRING_EFUSE_AUTH=$en \
      $PAIR_DEFS -DTEST_COUNT_RNG_DRAWS=1 "-DMBEDTLS_CONFIG_FILE=\"$OUT/mbcfg.h\"" $PAIR_INC \
      $UP/tests/link_pairing_handshake_harness.c $PAIR_SRCS $OUT/cJSON.o $OUT/libmb.a -lm -o $OUT/hs$en \
    && $OUT/hs$en | tee $OUT/hs$en.log && grep -q "^PASS actual pairing: eFuse=$en" $OUT/hs$en.log || { echo "  handshake eFuse=$en FAILED"; rc=1; }
  grep -q "no radio: hello refused at each of its [0-9]* security draws" $OUT/hs$en.log || { echo "  handshake eFuse=$en: no-radio refusal line missing"; rc=1; }
done
echo "  interop: vendored link_pairing.c vs independent phone side (tools/hl_mobile.py)"
gcc -std=c11 -Wall -Wextra -Werror -Wno-unused-function -Wno-unused-variable -DTEST_PAIRING_EFUSE_AUTH=0 \
    $PAIR_DEFS "-DMBEDTLS_CONFIG_FILE=\"$OUT/mbcfg.h\"" $PAIR_INC $A/tests_host/pairing_interop.c \
    $PAIR_SRCS $OUT/cJSON.o $OUT/libmb.a -lm -o $OUT/interop \
  && env -u PYTHONPATH "$PY" -B $A/tests_host/pairing_interop.py $OUT/interop \
  || rc=1

echo "== [8] P5.2 upstream vm_api.c over port/hl_http_client.c (esp_http_client shim) vs scripted local HTTP server"
for f in vm_api.c vm_api.h; do cmp -s "$A/muse/$f" "$UP/main/$f" || { echo "  DIFF $f"; rc=1; }; done
gcc -std=gnu11 -Wall -Wextra -Werror -DHL_PORT_HOST -include sdkconfig.h -I$A/tests_host/fakes -I$A/port/include \
    -I$A/muse $UPCI -I$SDK/components/utils/cjson $A/tests_host/http_p52_driver.c $A/muse/vm_api.c $A/port/hl_http_client.c \
    $A/tests_host/fake_http_plat.c $A/port/hl_esp_port.c $A/port/hl_sync_shims.c \
    $A/third_party/muse_components/network_proxy/network_proxy.c $OUT/cJSON.o -lm -o $OUT/http52 \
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

echo "== [11] P5.4.3 muse/noise_control.cpp = upstream (patch 0001 superseded by upstream's RX_IDLE_TIMEOUT_MS); RX liveness timeout (extracted block)"
env -u PYTHONPATH "$PY" -B $A/tests_host/test_noise_liveness.py | grep -E "FAIL|NOISE LIVENESS HOST TEST" ; [ ${PIPESTATUS[0]} = 0 ] || rc=1

echo "== [12] P6 port/hl_ui_logic.c vs upstream led_status.c/button.c (compiled unmodified), led_status.h/button.h identical"
for f in led_status.h button.h; do cmp -s "$A/muse/$f" "$UP/main/$f" || { echo "  DIFF $f"; rc=1; }; done
bash $A/tests_host/ui_p6/run_ui_p6.sh $OUT | grep -E "FAIL|UI P6 HOST TEST" ; [ ${PIPESTATUS[0]} = 0 ] || rc=1

echo "== [13] P7.2 tunnel netif (upstream + patches/0003) + NAPT on the SDK's real lwIP, packets from port/hl_tun_pkt.c"
bash $A/tests_host/tunnel_p72/run_tunnel_p72.sh | grep -E "^ERR|patches/0003|P7.2 TUNNEL HOST TEST|^INFO 140" ; [ ${PIPESTATUS[0]} = 0 ] || rc=1

echo "== [14] SYNC 14aa2e13: upstream's own host tests for files vendored verbatim in this sync (run in the export; cmp guards below)"
# These tests compile/read the EXPORT's copies, so each file they exercise must be byte-identical to ours.
for f in tunnel_relay.c tunnel_relay.h vm_api.c bug_report.c bug_report.h net_discovery.c noise_tunnel.cpp \
         link_events.c link_events.h link_probe.c token_fp.c helper_task.h vm_connect.h setup_boot.h; do
  cmp -s "$A/muse/$f" "$UP/main/$f" || { echo "  DIFF $f"; rc=1; }
done
cmp -s "$UPCD/network_proxy/network_proxy.c" "$UP/components/network_proxy/network_proxy.c" || { echo "  DIFF network_proxy.c"; rc=1; }
(cd "$UP" && env -u PYTHONPATH PYTHONDONTWRITEBYTECODE=1 CJSON_SOURCE_DIR=$SDK/components/utils/cjson timeout 300 "$PY" -m unittest \
   tests.test_tunnel_relay tests.test_link_vm_api tests.test_network_proxy tests.test_link_bug_report \
   tests.test_link_control_stream tests.test_link_discovery tests.test_link_raw_tunnel > "$OUT/up14.log" 2>&1) || rc=1
tail -3 "$OUT/up14.log"
# SYNC 093f5309: 25 (was 27): upstream removed one method each from test_link_bug_report and test_link_discovery.
grep -q "^Ran 25 tests" "$OUT/up14.log" || { echo "  expected 25 upstream tests to run"; rc=1; }
# Not run here: upstream tests that read app.c / ble_server.c / wifi_mgr.c text (our port files are different text)
# and tests that need parts of the upstream repo outside esp32/{main,tests,components,tools} (see SYNC_NOTES.md).

echo "== [15] SYNC stage 2: no log/print in port/, p*_selftest/, main.c formats a token or password (upstream test_token_logs rule)"
"$PY" -B $A/tests_host/test_port_token_logs.py $A || rc=1

echo "== [16] P5.4 TLS park (port/hl_esp_tls.c block extracted, this tree)"
"$PY" -B $A/tests_host/run_tls_park.py || rc=1

echo "== [17] SYNC 093f5309: upstream's own host tests for files this sync refreshed or added verbatim (run in the export)"
# link_events (history + its NVS save), identity (node id rules: gadget-/homelink-, stored ids), device_key,
# log_tee, owner reset (config_store), boot marks. Each compiles the EXPORT's copy: cmp guards first.
for f in link_events.c identity.c identity.h device_key.c device_key.h config_store.c config_store.h setup_boot.h \
         register_family.h wifi_known.c wifi_known_auth.h; do
  cmp -s "$A/muse/$f" "$UP/main/$f" || { echo "  DIFF $f"; rc=1; }
done
for f in log_tee/log_tee.c log_tee/include/log_tee.h; do
  cmp -s "$UPCD/$f" "$UP/components/$f" || { echo "  DIFF $f"; rc=1; }
done
(cd "$UP" && env -u PYTHONPATH PYTHONDONTWRITEBYTECODE=1 CJSON_SOURCE_DIR=$SDK/components/utils/cjson timeout 300 "$PY" -m unittest \
   tests.test_link_events tests.test_link_identity tests.test_device_key tests.test_log_tee tests.test_owner_reset \
   tests.test_owner_marks_at_boot > "$OUT/up17.log" 2>&1) || rc=1
tail -3 "$OUT/up17.log"
grep -q "^Ran 26 tests" "$OUT/up17.log" || { echo "  expected 26 upstream tests to run"; rc=1; }
# test_log_tee.test_no_data_races (ThreadSanitizer) skips itself on some runs of this host and runs on others;
# nothing else may skip. The line printed below says which it was this time.
grep -E "^Ran |^OK" "$OUT/up17.log"
grep -qE "^OK$|^OK \(skipped=1\)$" "$OUT/up17.log" || { echo "  unexpected result line (more than 1 skip, or a failure)"; rc=1; }

echo "== [18] shell hl_token (port/hl_link_app.c block extracted) + the validity rule from muse/identity.c"
"$PY" "$A/tests_host/test_hl_token_cmd.py" > "$OUT/hltoken.log" 2>&1 || rc=1
grep -v "^PASS" "$OUT/hltoken.log"
grep -q "^hl_token host test: 16/16 passed" "$OUT/hltoken.log" || { echo "  expected 16/16"; rc=1; }

echo "HOST SUITE (P2+P3+P4+P5.1+P5.2+P5.4+P5.4.2+P5.4.3+P5.4.4+P6+P7.2+SYNC): $([ $rc = 0 ] && echo PASS || echo FAIL)"
exit $rc
