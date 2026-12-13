#!/usr/bin/env python3
"""P5.4.3 host test: muse/noise_control.cpp = upstream + muse/patches/0001 (nothing else), and the patched
RX-liveness check behaves as intended. The check's C++ text is EXTRACTED from the real source and compiled into a
tiny loop driver with a simulated clock, so editing/reverting the patch in the source is what gets tested.
Prints `NOISE LIVENESS HOST TEST: N/N -> ALL PASS` or FAIL lines."""
import os, re, subprocess, sys, tempfile, shutil

A = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
UP = os.path.join(os.environ.get("HL_MUSE_UP", os.path.join(A, "../_deps/muse-gadget-sdk/esp32")), "main/noise_control.cpp")
SRC = os.path.join(A, "muse/noise_control.cpp")
PATCH = os.path.join(A, "muse/patches/0001-rx-liveness-timeout.patch")
results = []


def chk(name, ok, extra=""):
    results.append(ok)
    print(("PASS " if ok else "FAIL ") + name + (f"  [{extra}]" if extra else ""))


d = tempfile.mkdtemp(prefix="hl-liveness-")
try:
    # 1. patch integrity: upstream + 0001 == our file, byte for byte
    shutil.copy(UP, d + "/noise_control.cpp")
    r = subprocess.run(["patch", "-s", "-p3", "-d", d, "-i", PATCH], capture_output=True, text=True)
    same = r.returncode == 0 and open(d + "/noise_control.cpp", "rb").read() == open(SRC, "rb").read()
    chk("muse/noise_control.cpp == upstream 4268880 + patches/0001 only", same, r.stderr.strip()[:120])

    src = open(SRC).read()
    m = re.search(r"#define RX_LIVENESS_TIMEOUT_MS\s+(\d+)", src)
    chk("RX_LIVENESS_TIMEOUT_MS defined", bool(m))
    timeout_ms = int(m.group(1)) if m else 0
    ka = int(re.search(r"#define KEEPALIVE_INTERVAL_MS\s+(\d+)", src).group(1))
    chk(f"timeout {timeout_ms} ms > 2 keepalive intervals ({ka} ms) so one lost pong does not drop a live session",
        timeout_ms > 2 * ka)
    chk("timeout <= 180 s (detect a dead uplink in minutes, not ~20 min)", 0 < timeout_ms <= 180000)

    blk = re.search(r"(if \(esp_timer_get_time\(\) - last_rx_us\s*>= static_cast<uint64_t>\(RX_LIVENESS_TIMEOUT_MS\)"
                    r" \* 1000\) \{.*?\n        \})", src, re.S)
    chk("liveness block found in the session loop", bool(blk))
    # it must sit inside run_session's while loop, after the keepalive ping and before stack_monitor_poll
    if blk:
        pos = blk.start()
        loop = src.rfind("while (!error && s_running) {", 0, pos)
        ping = src.rfind("keepalive ping sent", 0, pos)
        poll = src.find("stack_monitor_poll(stack);", pos)
        chk("block is inside the session loop, after keepalive, before stack_monitor_poll",
            loop != -1 and loop < ping < pos < poll and src.find("session ending", pos) > poll)

    # 2. behaviour: drive the extracted block with a simulated clock
    body = blk.group(1) if blk else "{}"
    drv = r'''
#include <cstdint>
#include <cstdio>
#define ESP_LOGW(tag, ...) (std::printf("W " __VA_ARGS__), std::printf("\n"))
static const char *TAG = "t";
#define RX_LIVENESS_TIMEOUT_MS %d
static uint64_t g_now;
static uint64_t esp_timer_get_time() { return g_now; }
// returns seconds until the loop breaks, or -1 if it ran the whole horizon
static long run(uint64_t horizon_s, uint64_t pong_every_s) {
    g_now = 0; uint64_t last_rx_us = 0; bool error = false; (void)TAG;
    for (uint64_t t = 0; t <= horizon_s * 10; t++) {           // 100 ms loop turns
        g_now = t * 100000ULL;
        if (pong_every_s && t %% (pong_every_s * 10) == 0) last_rx_us = g_now;
        while (true) {
            %s
            break;
        }
        if (error) return (long)(g_now / 1000000ULL);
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
    chk(f"total silence -> drops at {timeout_ms // 1000} s (was ~1210 s on board)", silent == timeout_ms // 1000,
        f"got {silent}")
    chk("pong every 60 s (normal keepalive) -> never drops in 30 min", every60 == -1, f"got {every60}")
    chk("pong every 140 s (< timeout) -> never drops", every140 == -1, f"got {every140}")
    chk("pong every 160 s (> timeout) -> drops", every160 == timeout_ms // 1000, f"got {every160}")
    chk("timeout log line present", "nothing received for" in out)
finally:
    shutil.rmtree(d)

n = len(results); p = sum(results)
print(f"NOISE LIVENESS HOST TEST: {p}/{n} -> {'ALL PASS' if p == n else 'FAIL'}")
sys.exit(0 if p == n else 1)
