#!/bin/bash
# P7.2 host test: muse/tunnel_netif.c (upstream + patches/0002) + port/include/hl_tunnel_port.h on the SDK's real lwIP
# (NAPT included), driven with packets from port/hl_tun_pkt.c. Usage: run_tunnel_p72.sh [app_dir]
# The optional app_dir lets the mutation check run this against a modified temp copy of homelink_app.
set -u
A=${1:-$(cd "$(dirname "$0")/../.." && pwd)}
REAL=$(cd "$(dirname "$0")/../.." && pwd)
SDK=${HL_SDK:-$(cd "$REAL/../_deps/bouffalo_sdk" && pwd)}
# Upstream reference: the Muse SDK checkout that bootstrap.sh pins to muse/UPSTREAM_COMMIT.
UPC=$(cut -c1-8 "$REAL/muse/UPSTREAM_COMMIT")
UP=${HL_MUSE_UP:-$(cd "$REAL/../_deps/muse-gadget-sdk/esp32" && pwd)}
[ "$(git -C "$UP" rev-parse HEAD 2>/dev/null)" = "$(cat "$REAL/muse/UPSTREAM_COMMIT")" ] \
  || { echo "ERR upstream checkout missing or not at muse/UPSTREAM_COMMIT: run ./bootstrap.sh"; exit 2; }
PATCH_NAME=0003-tunnel-netif-bouffalo-lwip-14aa2e13.patch
T=$A/tests_host/tunnel_p72
L=$SDK/components/net/lwip/lwip/src
# Scratch dir is left behind on purpose (no delete commands in this tree's scripts).
OUT=$(mktemp -d "${TMPDIR:-/tmp}/hl-host-XXXX")
rc=0
cmp -s "$A/muse/tunnel_netif.h" "$UP/main/tunnel_netif.h" || { echo "ERR vendored muse/tunnel_netif.h differs from upstream"; rc=1; }
mkdir -p "$OUT/up/esp32/main" && cp "$UP/main/tunnel_netif.c" "$OUT/up/esp32/main/"
patch -s -p1 -d "$OUT/up" -i "$A/muse/patches/$PATCH_NAME" || { echo "ERR patches/$PATCH_NAME does not apply to upstream"; rc=1; }
cmp -s "$A/muse/tunnel_netif.c" "$OUT/up/esp32/main/tunnel_netif.c" || { echo "ERR muse/tunnel_netif.c != upstream + patches/$PATCH_NAME"; rc=1; }
[ $rc = 0 ] && echo "OK muse/tunnel_netif.c == upstream $UPC + patches/$PATCH_NAME only; tunnel_netif.h identical"
UPCD=$A/third_party/muse_components
INC="-I$T/shim -I$T -I$T/fake -I$A/port/include -I$A/muse -I$UPCD/muse_restart/include -I$UPCD/network_proxy/include -I$UPCD/secure_random/include -I$UPCD/muse -I$L/include"
# lwIP is third-party: no -Werror. Everything of core + ipv4 except what the config leaves out anyway.
LW=$(ls $L/core/*.c $L/core/ipv4/*.c $L/netif/ethernet.c | grep -v -E "altcp|/dns\.c|dhcp\.c|autoip\.c")
(cd "$OUT" && gcc -std=gnu11 -O1 -g -w -fsanitize=address,undefined -fno-sanitize=alignment $INC -c $LW 2> "$OUT/lwip.err") \
    || { head -30 "$OUT/lwip.err"; echo "ERR lwIP host build"; exit 1; }
# -fno-sanitize=alignment: lwIP reads packed headers at odd offsets by design
CF="-std=gnu11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize=alignment"
gcc $CF $INC -include hl_tunnel_port.h -c "$A/muse/tunnel_netif.c" -o "$OUT/tunnel_netif.o" || { echo "ERR tunnel_netif.c build"; exit 1; }
# SYNC 14aa2e13: tunnel_netif.c now calls into tunnel_relay.c (source check + broadcast/multicast relay); the real
# file is linked so the packets in this test go through upstream's tunnel_relay_from_vm() as on the board.
gcc $CF $INC -include hl_tunnel_port.h -DHL_ESP_NETIF_FULL -c "$A/muse/tunnel_relay.c" -o "$OUT/tunnel_relay.o" || { echo "ERR tunnel_relay.c build"; exit 1; }
gcc $CF $INC -c "$A/muse/stack_monitor.c" -o "$OUT/stack_monitor.o" || exit 1
gcc $CF $INC -c "$A/port/hl_tun_pkt.c" -o "$OUT/hl_tun_pkt.o" || { echo "ERR hl_tun_pkt.c build"; exit 1; }
gcc $CF $INC -c "$T/test_tunnel_p72.c" -o "$OUT/test.o" || { echo "ERR test build"; exit 1; }
gcc -fsanitize=address,undefined "$OUT"/*.o -o "$OUT/t" || { echo "ERR link"; exit 1; }
ASAN_OPTIONS=detect_leaks=0 "$OUT/t" > "$OUT/out.txt" 2> "$OUT/err.txt"; trc=$?
cat "$OUT/out.txt"; grep -E "^INFO|ERROR|runtime error" "$OUT/err.txt"
[ $trc = 0 ] || rc=1
grep -q "^P7.2 TUNNEL HOST TEST: [0-9]*/[0-9]* -> ALL PASS" "$OUT/out.txt" || rc=1
grep -q "^ERR" "$OUT/out.txt" && rc=1
exit $rc
