#!/usr/bin/env python3
"""SYNC 14aa2e13 stage 2: no log line or console print in OUR code formats a secret.

Same rule and regexes as upstream esp32/tests/test_token_logs.py (test_firmware_logs_no_token_characters), applied
to the port layer instead of upstream's main/: a token may be logged only as token_fp_text() (length + SHA-256
prefix) or as a length; never with a "%.Ns" prefix format. Extended here to Wi-Fi passwords, which may only be
logged as set/none. ESP_LOGx lines tagged "link.*" end up in the diagnostic log that bug.report sends.

Usage: test_port_token_logs.py [repo_root]   (exit 0 = clean)
"""
import re
import sys
from pathlib import Path

ROOT = Path(sys.argv[1]) if len(sys.argv) > 1 else Path(__file__).resolve().parents[1]

# upstream's list ... (identity_sdk_token() is matched outside the \b...\b group: there is no word boundary after
# its ")" so upstream's own pattern never matches that alternative)
SECRET = re.compile(r"identity_sdk_token\(\)|\b(s_sdk_token|sdk_token|token|access_token|refresh_token|"
                    r"access|refresh|raw|tok|paired_sdk_hint|hex|key|"
                    # ... plus passwords (port addition)
                    r"password|passwd|pw|psk|s_last_pw)\b")
SDK = re.compile(r"identity_sdk_token\(\)|\b(s_sdk_token|paired_sdk_hint)\b")
PASSWORD = re.compile(r"\b(password|passwd|pw|psk)\b")
LOG = re.compile(r"(ESP_LOG[EWIDV]|printf)\s*\((.*?)\);", re.S)
# An argument that only tests or measures the secret does not print it.
HARMLESS = re.compile(r"\?\s*\"[^\"]*\"\s*:\s*\"[^\"]*\"|strlen\s*\(")


def split_args(args: str):
    out, depth, cur = [], 0, ""
    for ch in args:
        if ch == "," and depth == 0:
            out.append(cur)
            cur = ""
            continue
        depth += ch in "([{"
        depth -= ch in ")]}"
        cur += ch
    out.append(cur)
    return [a.strip() for a in out if a.strip()]


def main() -> int:
    files = sorted(list((ROOT / "port").glob("*.c")) + list(ROOT.glob("p*_selftest/*.c")) + [ROOT / "main.c"])
    bad = []
    checked = 0
    for path in files:
        text = path.read_text(errors="replace")
        for m in LOG.finditer(text):
            call = m.group(2)
            fmt = re.search(r'"((?:[^"\\]|\\.)*)"', call)
            if not fmt or "%" not in fmt.group(1):
                continue
            checked += 1
            args = call[fmt.end():]
            where = f"{path.relative_to(ROOT)}: {' '.join(m.group(0).split())[:110]}"
            if re.search(r"%\.\d+s|%\.\*s", fmt.group(1)) and SECRET.search(args):
                bad.append("prefix of a secret: " + where)
            elif any(SDK.search(a) and "token_fp_text" not in a and not HARMLESS.search(a) for a in split_args(args)):
                bad.append("SDK token: " + where)
            else:
                for a in split_args(args):
                    if PASSWORD.search(a) and not HARMLESS.search(a):
                        bad.append("password: " + where)
                        break
    for b in bad:
        print("  FAIL " + b)
    app = (ROOT / "port/hl_link_app.c").read_text()
    if "token_fp_text(" not in app:
        print("  FAIL port/hl_link_app.c no longer logs the SDK token through token_fp_text()")
        bad.append("fp")
    print(f"PORT TOKEN LOGS: {checked} formatted log calls in {len(files)} files, {len(bad)} bad -> "
          f"{'ALL PASS' if not bad else 'FAIL'}")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
