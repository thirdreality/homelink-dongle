"""P5.2 host test: upstream vm_api.c + port/hl_http_client.c (esp_http_client shim) against a local scripted
HTTP server. Checks wire format (method, path, headers, JSON body incl. sdk_token), Content-Length / chunked /
close-delimited bodies, 401/403/5xx handling and retries, refresh fallback, and the same-origin redirect rule
(Authorization dropped on cross-origin redirect). Usage: test_http_p52.py <driver-binary>"""
import json
import os
import socket
import subprocess
import sys
import threading

DRV = sys.argv[1]
checks = []


def chk(name, ok, ev=""):
    checks.append(bool(ok))
    print(("PASS " if ok else "FAIL ") + name + ("" if ok else f" -- {ev}"))


class Server:
    def __init__(self):
        self.sock = socket.socket()
        self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.sock.bind(("127.0.0.1", 0))
        self.sock.listen(8)
        self.port = self.sock.getsockname()[1]
        self.script = []   # list of raw responses (bytes)
        self.reqs = []
        threading.Thread(target=self.loop, daemon=True).start()

    def loop(self):
        while True:
            c, _ = self.sock.accept()
            data = b""
            while b"\r\n\r\n" not in data:
                d = c.recv(4096)
                if not d:
                    break
                data += d
            head, _, body = data.partition(b"\r\n\r\n")
            lines = head.decode().split("\r\n")
            hdr = {k.lower(): v for k, v in (l.split(": ", 1) for l in lines[1:] if ": " in l)}
            n = int(hdr.get("content-length", "0"))
            while len(body) < n:
                body += c.recv(4096)
            self.reqs.append({"line": lines[0], "hdr": hdr, "body": body.decode()})
            resp = self.script.pop(0) if self.script else b"HTTP/1.1 500 X\r\nContent-Length: 0\r\n\r\n"
            c.sendall(resp)
            c.close()


def resp(status, body=b"", mode="cl", extra=""):
    if isinstance(body, str):
        body = body.encode()
    h = f"HTTP/1.1 {status} X\r\n{extra}"
    if mode == "cl":
        return (h + f"Content-Length: {len(body)}\r\n\r\n").encode() + body
    if mode == "chunked":
        out = (h + "Transfer-Encoding: chunked\r\n\r\n").encode()
        for i in range(0, len(body), 5):
            part = body[i:i + 5]
            out += f"{len(part):x}\r\n".encode() + part + b"\r\n"
        return out + b"0\r\n\r\n"
    return (h + "\r\n").encode() + body  # close-delimited


S = Server()
env = dict(os.environ, FAKE_HTTP_PORT=str(S.port))


def run(cmd):
    r = subprocess.run([DRV] + cmd, capture_output=True, text=True, env=env, timeout=60)
    lines = [l for l in r.stdout.splitlines() if l.startswith(("OK", "ERR"))]  # skip ESP_LOG lines
    return r.returncode, (lines[-1] if lines else r.stdout.strip()[-300:])


TOK = {"access_token": "dev-a", "refresh_token": "dev-r"}
# 1 mint: headers + body, chunked response
S.script = [resp(200, json.dumps(TOK), "chunked")]
S.reqs.clear()
rc, out = run(["mint", "user-at", "homelink-3025d9", "mgst_TEST"])
r = S.reqs[0] if S.reqs else {}
chk("mint -> token pair (chunked body, 7-byte reads)", rc == 0 and out == "OK dev-a dev-r", out)
chk("mint POST /device_token/mint HTTP/1.1", r.get("line") == "POST /device_token/mint HTTP/1.1", r.get("line"))
chk("mint Host api.muse.ai", r.get("hdr", {}).get("host") == "api.muse.ai", r.get("hdr"))
chk("mint Authorization Bearer user token", r.get("hdr", {}).get("authorization") == "Bearer user-at")
chk("mint X-API-Version 1.0.0 + JSON content type", r.get("hdr", {}).get("x-api-version") == "1.0.0"
    and r.get("hdr", {}).get("content-type") == "application/json")
chk("mint body device_id + sdk_token", json.loads(r.get("body") or "{}") == {"device_id": "homelink-3025d9",
                                                                             "sdk_token": "mgst_TEST"}, r.get("body"))
# 2 fetch_vms, close-delimited body
vms = {"vm_list": [{"vm_ws_url": "wss://a", "vm_auth_token": "t1", "vm_name": "Home", "vm_id": "v1", "default": True},
                   {"vm_url": "wss://b", "vm_name": "no token"}]}
S.script = [resp(200, json.dumps(vms), "close")]
S.reqs.clear()
rc, out = run(["vms", "dev-a"])
chk("fetch_vms (close-delimited) -> 1 usable VM", rc == 0 and out == "OK 1 Home v1 default=1", out)
chk("fetch_vms GET /fetch_vms, no body length", S.reqs and S.reqs[0]["line"] == "GET /fetch_vms HTTP/1.1"
    and "content-length" not in S.reqs[0]["hdr"], S.reqs[:1])
# 3 401 -> AUTH, not retried
S.script = [resp(401, "no")]
S.reqs.clear()
rc, out = run(["vms", "bad"])
chk("fetch_vms 401 -> AUTH, single request", out == "ERR -2" and len(S.reqs) == 1, (out, len(S.reqs)))
# 4 503 then 200 -> retried
S.script = [resp(503, "busy"), resp(200, json.dumps(vms))]
S.reqs.clear()
rc, out = run(["vms", "dev-a"])
chk("fetch_vms 503 then 200 -> retried OK", out.startswith("OK 1") and len(S.reqs) == 2, (out, len(S.reqs)))
# 5 400 -> FAILED, not retried
S.script = [resp(400, "bad")]
S.reqs.clear()
rc, out = run(["vms", "dev-a"])
chk("fetch_vms 400 -> FAILED, no retry", out == "ERR -1" and len(S.reqs) == 1, (out, len(S.reqs)))
# 6 refresh via refresh-token leg (access NULL)
S.script = [resp(200, json.dumps({"access_token": "n-a", "refresh_token": "n-r"}))]
S.reqs.clear()
rc, out = run(["refresh", "-", "hatch:raw-r", "homelink-3025d9", "mgst_TEST"])
chk("refresh(NULL, refresh) -> one call with Bearer hatch_refresh:<raw>", out == "OK n-a n-r method=2" and
    len(S.reqs) == 1 and S.reqs[0]["hdr"].get("authorization") == "Bearer hatch_refresh:raw-r", (out, S.reqs[:1]))
# 7 same-origin redirect keeps auth, cross-origin drops it
S.script = [resp(307, "", extra=f"Location: http://api.muse.ai:{443}/fetch_vms2\r\n"), resp(200, json.dumps(vms))]
S.reqs.clear()
rc, out = run(["vms", "dev-a"])
chk("redirect https->http (scheme change) drops Authorization", out.startswith("OK") and len(S.reqs) == 2
    and S.reqs[1]["hdr"].get("authorization") is None, S.reqs)
S.script = [resp(307, "", extra="Location: /other\r\n"), resp(200, json.dumps(vms))]
S.reqs.clear()
rc, out = run(["vms", "dev-a"])
chk("redirect to path on same origin keeps Authorization", out.startswith("OK") and len(S.reqs) == 2
    and S.reqs[1]["hdr"].get("authorization") == "Bearer dev-a" and S.reqs[1]["line"] == "GET /other HTTP/1.1",
    S.reqs)
S.script = [resp(302, "", extra="Location: https://evil.example/x\r\n"), resp(200, json.dumps(vms))]
S.reqs.clear()
rc, out = run(["vms", "dev-a"])
chk("redirect cross-origin drops Authorization", len(S.reqs) == 2 and "authorization" not in S.reqs[1]["hdr"]
    and S.reqs[1]["hdr"].get("host") == "evil.example", S.reqs)
# 8 no cert bundle -> TLS refused, no connection
S.reqs.clear()
rc, out = run(["vms-notls", "dev-a"])
chk("no cert bundle -> TLS refused before connecting", out == "ERR -1 connects=0" and not S.reqs, out)
# 9 malformed status line / truncated body
S.script = [b"garbage\r\n\r\n"] * 4
S.reqs.clear()
rc, out = run(["vms", "dev-a"])
chk("malformed status line -> FAILED (retried as transport error)", out == "ERR -1", out)
S.script = [b"HTTP/1.1 200 OK\r\nContent-Length: 100\r\n\r\n{\"vm_list\":[]}"] * 4
rc, out = run(["vms", "dev-a"])
chk("truncated Content-Length body -> FAILED", out == "ERR -1", out)
# 10 Meta edge sends ~1.3 KB proxy-status headers: must be skipped, not fatal
longh = "proxy-status: http_request_error; e_proxy=\"" + "A" * 1400 + "\"\r\n"
S.script = [resp(200, json.dumps(vms), "chunked", extra=longh)]
S.reqs.clear()
rc, out = run(["vms", "dev-a"])
chk("1.4 KB response header skipped (Meta proxy-status)", out.startswith("OK 1") and len(S.reqs) == 1, out)
S.script = [b"HTTP/1.1 200 " + b"X" * 2000 + b"\r\nContent-Length: 0\r\n\r\n"] * 4
rc, out = run(["vms", "dev-a"])
chk("over-long STATUS line still rejected", out == "ERR -1", out)
print(f"P5.2 HTTP HOST TEST: {sum(checks)}/{len(checks)} -> {'ALL PASS' if all(checks) else 'FAIL'}")
sys.exit(0 if all(checks) else 1)
