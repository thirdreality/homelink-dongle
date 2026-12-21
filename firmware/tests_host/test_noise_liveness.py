#!/usr/bin/env python3
"""P5.4.3 host test, updated for upstream 14aa2e13.

Before the sync our muse/noise_control.cpp was upstream 4268880 + muse/patches/0001 (drop the session after 150 s
without any inbound frame). Upstream 14aa2e13 has that check itself (RX_IDLE_TIMEOUT_MS), so 0001 is no longer
applied. This test now asserts:
  1. muse/noise_control.cpp is byte-identical to upstream 14aa2e13 (no local patch at all), and patch 0001's own
     macro name is gone (so nobody re-applies it on top by accident);
  2. upstream's RX-idle check gives the same behaviour 0001 was written for. The check's C++ text is EXTRACTED from
     the real source and compiled into a tiny loop driver with a simulated clock (same behaviour assertions as before
     the sync: same thresholds, same four scenarios).
Prints `NOISE LIVENESS HOST TEST: N/N -> ALL PASS` or FAIL lines. Leaves its scratch dir behind (no deletes).
"""
import os, re, subprocess, sys, tempfile

A = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
COMMIT = open(os.path.join(A, "muse/UPSTREAM_COMMIT")).read().strip()
UPROOT = os.environ.get("HL_MUSE_UP") or os.environ.get("MUSE_UPSTREAM") or os.path.join(A, "../_deps/muse-gadget-sdk/esp32")
UP = os.path.join(UPROOT, "main/noise_control.cpp")
SRC = os.path.join(A, "muse/noise_control.cpp")
results = []


def chk(name, ok, extra=""):
    results.append(ok)
    print(("PASS " if ok else "FAIL ") + name + (f"  [{extra}]" if extra else ""))


d = tempfile.mkdtemp(prefix="hl-liveness-", dir=os.environ.get("TMPDIR"))

# 1. integrity: our file == upstream at the vendored commit, byte for byte; the checkout really is that commit
exported = subprocess.run(["git", "-C", UPROOT, "rev-parse", "HEAD"], capture_output=True, text=True).stdout.strip()
chk(f"upstream checkout is commit {COMMIT[:8]}", exported == COMMIT, exported[:12])
same = os.path.exists(UP) and open(UP, "rb").read() == open(SRC, "rb").read()
chk(f"muse/noise_control.cpp == upstream {COMMIT[:8]} (no local patch)", same)

src = open(SRC).read()
chk("patch 0001 is not applied on top (RX_LIVENESS_TIMEOUT_MS absent)", "RX_LIVENESS_TIMEOUT_MS" not in src)
m = re.search(r"#define RX_IDLE_TIMEOUT_MS\s+(\d+)", src)
chk("RX_IDLE_TIMEOUT_MS defined", bool(m))
timeout_ms = int(m.group(1)) if m else 0
ka = int(re.search(r"#define KEEPALIVE_INTERVAL_MS\s+(\d+)", src).group(1))
chk(f"timeout {timeout_ms} ms > 2 keepalive intervals ({ka} ms) so one lost pong does not drop a live session",
    timeout_ms > 2 * ka)
chk("timeout <= 180 s (detect a dead uplink in minutes, not ~20 min)", 0 < timeout_ms <= 180000)
chk("timeout equals patch 0001's 150 s", timeout_ms == 150000, str(timeout_ms))

blk = re.search(r"(const uint64_t rx_idle_us = now_us - last_rx_us;\s*"
                r"if \(rx_idle_us >= static_cast<uint64_t>\(RX_IDLE_TIMEOUT_MS\) \* 1000\) \{.*?\n            \})",
                src, re.S)
chk("RX-idle block found in the session loop", bool(blk))
if blk:
    # It must sit inside run_session's while loop and run on every turn before stack_monitor_poll / idle wait.
    # (With 0001 it sat after the keepalive ping; upstream checks it first inside the keepalive block. Either way it
    # runs once per loop turn, which is what matters.)
    pos = blk.start()
    loop = src.rfind("while (!error && s_running) {", 0, pos)
    poll = src.find("stack_monitor_poll(stack);", pos)
    chk("block is inside the session loop, before stack_monitor_poll and the teardown",
        loop != -1 and loop < pos < poll and src.find("session ending", pos) > poll)
    chk("block sets error and breaks out of the loop", "error = true;" in blk.group(1) and "break;" in blk.group(1))
    # last_rx_us must be refreshed by inbound traffic inside the loop (frames and pongs), not by our own sends
    body_loop = src[loop:pos]
    chk("last_rx_us is updated from inbound traffic inside the loop", body_loop.count("last_rx_us =") >= 2)

# 2. behaviour: drive the extracted block with a simulated clock
body = blk.group(1) if blk else "{}"
drv = r'''
#include <cstdint>
#include <cstdio>
#define ESP_LOGW(tag, ...) (std::printf("W " __VA_ARGS__), std::printf("\n"))
static const char *TAG = "t";
#define RX_IDLE_TIMEOUT_MS %d
static uint64_t g_now;
static uint64_t esp_timer_get_time() { return g_now; }
// returns seconds until the loop breaks, or -1 if it ran the whole horizon
static long run(uint64_t horizon_s, uint64_t pong_every_s) {
    g_now = 0; uint64_t last_rx_us = 0; bool error = false; bool went_silent = false; const char *end_reason = "";
    (void)TAG;
    for (uint64_t t = 0; t <= horizon_s * 10; t++) {           // 100 ms loop turns
        g_now = t * 100000ULL;
        if (pong_every_s && t %% (pong_every_s * 10) == 0) last_rx_us = g_now;
        while (true) {
            const uint64_t now_us = esp_timer_get_time();
            %s
            break;
        }
        if (error) { (void)went_silent; (void)end_reason; return (long)(g_now / 1000000ULL); }
    }
    return -1;
}
int main() {
    std::printf("RES %%ld %%ld %%ld %%ld\n", run(1800, 0), run(1800, 60), run(1800, 140), run(1800, 160));
}
''' % (timeout_ms, body)
open(d + "/drv.cpp", "w").write(drv)
b = subprocess.run(["g++", "-std=gnu++17", "-Wall", "-Werror", "-o", d + "/drv", d + "/drv.cpp"],
                   capture_output=True, text=True)
chk("extracted block compiles in the driver", b.returncode == 0, b.stderr.strip()[:200])
out = subprocess.run([d + "/drv"], capture_output=True, text=True).stdout if b.returncode == 0 else ""
mm = re.search(r"RES (-?\d+) (-?\d+) (-?\d+) (-?\d+)", out)
silent, every60, every140, every160 = (int(x) for x in mm.groups()) if mm else (None,) * 4
chk(f"total silence -> drops at {timeout_ms // 1000} s (was ~1210 s on board before 0001)",
    silent == timeout_ms // 1000, f"got {silent}")
chk("pong every 60 s (normal keepalive) -> never drops in 30 min", every60 == -1, f"got {every60}")
chk("pong every 140 s (< timeout) -> never drops", every140 == -1, f"got {every140}")
chk("pong every 160 s (> timeout) -> drops", every160 == timeout_ms // 1000, f"got {every160}")
chk("timeout log line present", "nothing received for" in out)

n = len(results); p = sum(results)
print(f"NOISE LIVENESS HOST TEST: {p}/{n} -> {'ALL PASS' if p == n else 'FAIL'}")
sys.exit(0 if p == n else 1)
