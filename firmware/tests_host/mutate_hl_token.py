#!/usr/bin/env python3
"""Mutation check of tests_host/test_hl_token_cmd.py: break the command in a temp copy, the test must fail each time.
usage: mutate_hl_token.py"""
import os
import subprocess
import sys
import tempfile

A = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
src = open(f"{A}/port/hl_link_app.c", encoding="utf-8").read()
MUT = [
    ("validity check dropped", 'if (!identity_sdk_token_valid(argv[2])) {', 'if (0) {'),
    ("restart although storing failed", '''            printf("@sdk_token error storage\\r\\n");
            return 0;
        }
        printf("@sdk_token ok\\r\\n");''', '''            printf("@sdk_token error storage\\r\\n");
        }
        printf("@sdk_token ok\\r\\n");'''),
    ("no restart after set", 'restart_for_sdk_token("token stored");', ''),
    ("clear restarts with nothing stored", '''            printf("@sdk_token none_stored\\r\\n");
            return 0;''', '''            printf("@sdk_token none_stored\\r\\n");'''),
    ("clear does not erase", 'if (!config_erase_key(HL_SDK_TOKEN_KEY)) {', 'if (0) {'),
    ("status prints the token", 'token_fp_text(identity_sdk_token(), fp), identity_sdk_token_changed', '(identity_sdk_token() ? identity_sdk_token() : "none"), identity_sdk_token_changed'),
    ("status ignores the stored token", 'on_device ? "device" : CONFIG_GADGET_SDK_TOKEN[0]', 'CONFIG_GADGET_SDK_TOKEN[0]'),
    ("button release not awaited before the restart", 'hl_ui_wait_button_released(); /* SW1 is the BOOT strap: a restart while it is held enters the ROM */', ''),
]
base = subprocess.run([sys.executable, f"{A}/tests_host/test_hl_token_cmd.py"], capture_output=True, text=True)
print("unmodified source:", "PASS" if base.returncode == 0 else "FAIL", "|", base.stdout.strip().splitlines()[-1][:60])
caught = 0
for name, a, b in MUT:
    assert src.count(a) == 1, (name, src.count(a))
    f = tempfile.NamedTemporaryFile("w", suffix=".c", prefix="hl-token-mut-", delete=False)
    f.write(src.replace(a, b))
    f.close()
    r = subprocess.run([sys.executable, f"{A}/tests_host/test_hl_token_cmd.py", f.name], capture_output=True, text=True)
    os.remove(f.name)
    kind = "compile error" if "COMPILE FAILED" in r.stdout else "test failed" if r.returncode else "MISSED"
    caught += r.returncode != 0
    print(f"  {name}: {kind}")
print(f"mutations caught: {caught}/{len(MUT)}")
sys.exit(0 if base.returncode == 0 and caught == len(MUT) else 1)
