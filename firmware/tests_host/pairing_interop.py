"""Drive tests_host/pairing_interop (vendored upstream link_pairing.c) with the independent phone side
tools/hl_mobile.py (already checked against upstream's published v5 vectors). Exit 0 = all checks pass."""
import json
import subprocess
import sys

import os
sys.path.insert(0, os.environ.get("HL_TOOLS", os.path.join(os.path.dirname(os.path.abspath(__file__)), "../../tools")))
import hl_mobile  # noqa: E402

exe = sys.argv[1]
p = subprocess.Popen([exe], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
checks = []


def ask(line):
    p.stdin.write(line + "\n")
    p.stdin.flush()
    return p.stdout.readline().rstrip("\n")


def chk(name, ok, ev=""):
    checks.append(ok)
    print(("PASS " if ok else "FAIL ") + name + (f" — {ev}" if ev and not ok else ""))


vec = hl_mobile.selftest()
chk("phone side matches upstream vectors", all(ok for _, ok in vec))
m = hl_mobile.Mobile()
r = ask("HELLO " + json.dumps(m.hello()))
ok = r.startswith("OK ")
try:
    m.accept_ready(json.loads(r[3:]))
except Exception as e:  # noqa: BLE001
    ok = False
    r = f"{e} / {r[:100]}"
chk("pairing_ready verified independently (transcript hash, session id)", ok, r)
r = ask("ENC " + json.dumps(m.seal({"action": "pairing_client_finished"})))
chk("device decrypts phone record (m2d key/nonce/AAD)", r == 'OK {"action":"pairing_client_finished"}', r)
r = ask("FINISHED")
chk("client_finished -> nonzero generation", r.startswith("GEN ") and r != "GEN 0", r)
chk("press before arm is ignored", ask("PRESS") == "GEN 0")
r = ask("STATUS confirm_required")
try:
    st = m.open(json.loads(r[3:]))
except Exception as e:  # noqa: BLE001
    st = {"err": str(e)}
chk("phone decrypts device status (d2m key/nonce/AAD)", st == {"type": "status", "status": "confirm_required"}, str(st))
chk("arm confirmation", ask("ARM") == "GEN 1")
chk("press -> confirmed generation", ask("PRESS") not in ("GEN 0", ""))
r = ask("STATUS pairing_confirmed")
st = m.open(json.loads(r[3:]))
chk("pairing_confirmed carries sdk_token", st.get("status") == "pairing_confirmed"
    and st.get("sdk_token", "").startswith("mgst_TEST_ONLY"), str(st))
r = ask("ENC " + json.dumps(m.seal({"action": "wifi_scan"})))
chk("second phone record (counter 1)", r == 'OK {"action":"wifi_scan"}', r)
r = ask("JSONOUT " + json.dumps({"type": "wifi_scan_result", "networks": []}))
chk("device json record (counter 2)", m.open(json.loads(r[3:])).get("type") == "wifi_scan_result")
# SYNC 093f5309 (#601): a status with a reason, as the phone reads it
r = ask("STATUS wifi_failed wrong_password")
st = m.open(json.loads(r[3:])) if r.startswith("OK ") else {}
chk("wifi_failed carries its reason (counter 3)", st == {"type": "status", "status": "wifi_failed",
                                                       "reason": "wrong_password"}, str(st))
replay = m.seal({"action": "wifi_scan"}, counter=0)
chk("replayed counter rejected", ask("ENC " + json.dumps(replay)) == "ERR error_pairing_decrypt")
p.stdin.close()
p.wait(5)
print(f"P5.1 INTEROP: {sum(checks)}/{len(checks)} -> {'ALL PASS' if all(checks) else 'FAIL'}")
sys.exit(0 if all(checks) else 1)
