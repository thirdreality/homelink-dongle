#!/usr/bin/env python3
"""Host test of the shell command hl_token (port/hl_link_app.c): the real source text of the command is cut out of
the file and compiled against small stand-ins, together with the real validity rule cut out of muse/identity.c.
Checks what is stored, erased and answered, that a restart happens only after a successful change, and that no
scenario ever prints a character sequence of the token.
usage: test_hl_token_cmd.py [path to hl_link_app.c]     exit 0 = all passed"""
import os
import re
import subprocess
import sys
import tempfile

A = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SRC = sys.argv[1] if len(sys.argv) > 1 else f"{A}/port/hl_link_app.c"
app = open(SRC, encoding="utf-8").read()
m = re.search(r"#define HL_SDK_TOKEN_KEY.*?\n(?=static esp_err_t cloud_count_cb)", app, re.S)
assert m, "hl_token block not found"
block = m.group(0)
ident = open(f"{A}/muse/identity.c", encoding="utf-8").read()
v = re.search(r"\nbool identity_sdk_token_valid\(const char \*token\) \{.*?\n\}\n", ident, re.S)
assert v, "identity_sdk_token_valid not found"

GOOD = "mgst_" + "hostTestOnlyNotARealToken0123456789abcdefg"[:42] + "A"
assert len(GOOD) == 48
PRELUDE = r'''
#include <ctype.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define IDENTITY_SDK_TOKEN_LEN 48
#define TOKEN_FP_TEXT_LEN 40
#define pdMS_TO_TICKS(x) (x)
#ifndef BUILD_TOKEN
#define BUILD_TOKEN ""
#endif
#define CONFIG_GADGET_SDK_TOKEN BUILD_TOKEN
static char g_store[64]; static int g_has, g_fail_set, g_fail_erase, g_other;
bool identity_sdk_token_valid(const char *token);
static bool identity_set_sdk_token(const char *t) {
    if (!identity_sdk_token_valid(t) || g_fail_set) return false;
    snprintf(g_store, sizeof(g_store), "%s", t); g_has = 1; printf("EV set\n"); return true; }
static bool config_get_str(const char *k, char *out, size_t n) {
    if (strcmp(k, "sdk_token") || !g_has) return false;
    snprintf(out, n, "%s", g_store); return true; }
static bool config_erase_key(const char *k) {
    if (strcmp(k, "sdk_token") || g_fail_erase) return false;
    g_has = 0; printf("EV erase\n"); return true; }
static const char *identity_sdk_token(void) {
    if (g_has && identity_sdk_token_valid(g_store)) return g_store;
    return CONFIG_GADGET_SDK_TOKEN[0] ? CONFIG_GADGET_SDK_TOKEN : NULL; }
static const char *token_fp_text(const char *s, char out[TOKEN_FP_TEXT_LEN]) {
    snprintf(out, TOKEN_FP_TEXT_LEN, "%s", s ? "fp-of-a-token" : "none"); return out; }
static bool identity_sdk_token_changed_since_pairing(char *h, size_t n) { (void)h; (void)n; return g_other; }
static void hl_ui_wait_button_released(void) { printf("EV wait_release\n"); }
static void vTaskDelay(int t) { (void)t; }
static void hl_run_shutdown_handlers(void) { printf("EV shutdown\n"); }
static void bl_sys_reset_por(void) { printf("EV reset\n"); }
'''
MAIN = r'''
int main(int argc, char **argv) {
    /* argv[1] = flags: s stored token present, S stored but not valid, f set fails, e erase fails, o paired with another */
    if (strchr(argv[1], 's')) { snprintf(g_store, sizeof(g_store), "%s", GOOD_TOKEN); g_has = 1; }
    if (strchr(argv[1], 'S')) { snprintf(g_store, sizeof(g_store), "%s", "mgst_short"); g_has = 1; }
    g_fail_set = !!strchr(argv[1], 'f'); g_fail_erase = !!strchr(argv[1], 'e'); g_other = !!strchr(argv[1], 'o');
    hl_token_cmd(argc - 1, argv + 1);
    printf("END has=%d\n", g_has);
    return 0;
}
'''
tmp = tempfile.mkdtemp(prefix="hl-token-cmd-")
c = f"{tmp}/t.c"
open(c, "w").write(PRELUDE + v.group(0) + block.replace("\\r\\n", "\\n") + MAIN)
exes = {}
for name, build_token in (("none", ""), ("build", GOOD[:-1] + "E")):
    exe = f"{tmp}/t_{name}"
    r = subprocess.run(["gcc", "-std=gnu11", "-Wall", "-Werror", "-Wno-unused-function", f'-DGOOD_TOKEN="{GOOD}"',
                        f'-DBUILD_TOKEN="{build_token}"', "-o", exe, c], capture_output=True, text=True)
    if r.returncode:
        print("COMPILE FAILED\n" + r.stderr[:3000])
        sys.exit(1)
    exes[name] = exe


def run(exe, flags, *args):
    out = subprocess.run([exes[exe], flags or "-", *args], capture_output=True, text=True).stdout
    return out.splitlines()


fails = 0


def check(name, lines, want_in_order, absent=()):
    global fails
    pos, ok = 0, True
    for w in want_in_order:
        try:
            pos = next(i for i in range(pos, len(lines)) if w in lines[i]) + 1
        except StopIteration:
            ok = False
    ok = ok and not any(a in l for a in absent for l in lines)
    leaked = any(GOOD[5:17] in l or GOOD[-12:] in l for l in lines)
    ok = ok and not leaked
    fails += not ok
    print(f"{'PASS' if ok else 'FAIL'} {name}" + ("" if ok else f"   got: {lines}") + (" TOKEN PRINTED" if leaked else ""))


R = ["EV wait_release", "EV shutdown", "EV reset"]
check("set, valid: stored, answered ok, then restart", run("none", "", "set", GOOD), ["EV set", "@sdk_token ok"] + R + ["END has=1"])
check("set, too short: refused, nothing stored, no restart", run("none", "", "set", GOOD[:-3]), ["@sdk_token error invalid", "END has=0"], ["EV "])
check("set, wrong prefix: refused", run("none", "", "set", "abcd_" + GOOD[5:]), ["@sdk_token error invalid", "END has=0"], ["EV "])
check("set, wrong last character: refused", run("none", "", "set", GOOD[:-1] + "B"), ["@sdk_token error invalid", "END has=0"], ["EV "])
check("set, storage fails: says so, no restart", run("none", "f", "set", GOOD), ["@sdk_token error storage", "END has=0"], ["EV reset", "@sdk_token ok"])
check("set without a value: usage only", run("none", "", "set"), ["usage: hl_token", "END has=0"], ["EV "])
check("clear, nothing stored: no erase, no restart", run("none", "", "clear"), ["@sdk_token none_stored", "END has=0"], ["EV "])
check("clear, stored: erased, answered, then restart", run("none", "s", "clear"), ["EV erase", "@sdk_token cleared"] + R + ["END has=0"])
check("clear, erase fails: says so, no restart", run("none", "se", "clear"), ["@sdk_token error storage", "END has=1"], ["EV reset", "cleared"])
check("status, no token anywhere", run("none", "", "status"), ["source=none token=none paired_with_another=0"], ["EV "])
check("status, token on the device", run("none", "s", "status"), ["source=device token=fp-of-a-token paired_with_another=0"], ["EV "])
check("status, stored value unusable and no build token", run("none", "S", "status"), ["source=none token=none"], ["EV "])
check("status, build token only", run("build", "", "status"), ["source=build token=fp-of-a-token"], ["EV "])
check("status, device token wins over the build's", run("build", "s", "status"), ["source=device"], ["EV "])
check("status, paired with another token", run("none", "so", "status"), ["paired_with_another=1"], ["EV "])
check("no arguments: usage", run("none", ""), ["usage: hl_token"], ["EV "])
print(f"hl_token host test: {16 - fails}/16 passed  (scratch dir left in place: {tmp})")
sys.exit(1 if fails else 0)
