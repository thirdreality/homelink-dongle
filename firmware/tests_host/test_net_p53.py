
"""P5.4 host test: port/hl_net.c connect fallback + port/hl_dns.c codec (ASan/UBSan).
A scripted 'system resolver' (SYS_ANSWER) and a local fake public resolver (UDP) stand in for DHCP DNS and
8.8.8.8; TCP targets are local listeners (alive) or closed ports (dead, immediate refusal).
usage: test_net_p53.py <driver>"""
import os, socket, struct, subprocess, sys, threading
DRV = sys.argv[1]
res = []
def chk(n, ok, ev=""):
    res.append(bool(ok)); print(("PASS " if ok else "FAIL ") + n + ("" if ok else f" -- {ev}"))

r = subprocess.run([DRV, "dns-unit"], capture_output=True, text=True)
print(r.stdout, end="")
chk("DNS codec unit tests (driver)", r.returncode == 0, r.stderr[-800:])

lst = socket.socket(); lst.bind(("127.0.0.1", 0)); lst.listen(16); PORT = lst.getsockname()[1]
def acceptor():
    while True:
        c, _ = lst.accept(); c.close()
threading.Thread(target=acceptor, daemon=True).start()

class FakeDNS:
    def __init__(self):
        self.s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); self.s.bind(("127.0.0.1", 0))
        self.port = self.s.getsockname()[1]; self.answer = "127.0.0.1"; self.queries = 0; self.mode = "ok"
        threading.Thread(target=self.loop, daemon=True).start()
    def loop(self):
        while True:
            q, a = self.s.recvfrom(512); self.queries += 1
            if self.mode == "silent": continue
            qid = q[:2]; qsec = q[12:]
            if self.mode == "garbage":
                self.s.sendto(b"\x00\x01garbage", a)   # wrong id + junk first, then the real answer
            hdr = qid + b"\x81\x80" + struct.pack(">HHHH", 1, 1, 0, 0)
            ans = b"\xc0\x0c" + struct.pack(">HHIH", 1, 1, 60, 4) + socket.inet_aton(self.answer)
            self.s.sendto(hdr + qsec + ans, a)
D = FakeDNS()

def run(sys_answer, *targets):
    env = dict(os.environ, SYS_ANSWER=sys_answer, HL_DNS_PORT=str(D.port))
    a = []
    for h, p in targets: a += [h, str(p)]
    p = subprocess.run([DRV, "connect", *a], capture_output=True, text=True, env=env, timeout=60)
    return [l for l in p.stdout.splitlines() if l.startswith(("OK", "FAIL"))], p.stdout, p.returncode

dead = 1  # port 1 on 127.0.0.x: refused immediately
D.queries = 0
out, log, rc = run("127.0.0.1", ("api.muse.ai", PORT))
chk("system DNS answer connects -> used, no public DNS query", out == ["OK 127.0.0.1"] and D.queries == 0, (out, D.queries))

# system answer = 127.0.0.3 (nothing listening on PORT there? -> refused). Use a closed port via the same port
# number on another loopback address: Linux loopback accepts 127.0.0.3 but nobody listens there.
D.queries = 0; D.answer = "127.0.0.1"
out, log, rc = run("127.0.0.3", ("api.muse.ai", PORT), ("api.muse.ai", PORT))
chk("system answer does not connect -> public DNS fallback connects", out[:1] == ["OK 127.0.0.1"] and "via 127.0.0.1 (DNS 127.0.0.1" in log, log)
chk("dead system address is reported", "127.0.0.3 (system) did not connect" in log, log)
chk("second connect in same process uses the cached good address first (one fallback query total)",
    out == ["OK 127.0.0.1", "OK 127.0.0.1"] and D.queries == 1, (out, D.queries))

D.queries = 0
out, log, rc = run("fail", ("hatch.metaaivm.com", PORT))
chk("system resolver fails -> public DNS answer used", out == ["OK 127.0.0.1"] and D.queries == 1, (out, D.queries, log))

D.queries = 0; D.answer = "127.0.0.4"
out, log, rc = run("127.0.0.3", ("api.muse.ai", PORT))
chk("everything dead -> FAIL after trying system + each public server (dedup)", out == ["FAIL"] and D.queries == 3
    and "no address connected (2 tried)" in log, (out, D.queries, log))

D.queries = 0; D.answer = "127.0.0.1"; D.mode = "garbage"
out, log, rc = run("fail", ("api.muse.ai", PORT))
chk("stray/garbled datagram ignored, real answer still used", out == ["OK 127.0.0.1"], (out, log))

D.mode = "silent"; D.queries = 0
out, log, rc = run("fail", ("api.muse.ai", PORT))
chk("silent public resolvers -> FAIL within budget (no hang)", out == ["FAIL"] and D.queries == 3, (out, D.queries, log))
D.mode = "ok"

out, log, rc = run("fail", ("127.0.0.1", PORT))
chk("IP literal connects without any DNS", out == ["OK 127.0.0.1"], log)
out, log, rc = run("fail", ("127.0.0.1", dead))
chk("dead IP literal -> FAIL, no DNS fallback", out == ["FAIL"] and "(literal) did not connect" in log, log)

print(f"P5.4 NET HOST TEST: {sum(res)}/{len(res)} -> {'ALL PASS' if all(res) else 'FAIL'}")
sys.exit(0 if all(res) else 1)
