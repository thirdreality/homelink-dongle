#!/usr/bin/env python3
"""Host test of the p7.6 TLS receive parking.

Extract the real text of s_park / rx_park / bio_send / bio_recv from THIS tree's
port/hl_esp_tls.c, compile it with tests_host/test_tls_park.c, run. Build output goes to $TMPDIR (left behind).
"""
import os, subprocess, sys, tempfile

here = os.path.dirname(os.path.abspath(__file__))
app = os.path.abspath(os.path.join(here, ".."))
src = open(os.path.join(app, "port", "hl_esp_tls.c")).read()
a = src.index("static struct hl_tls_park_stats s_park")
b = src.index("esp_tls_t *esp_tls_init(void)")
# drop the #endif closing the PSRAM block opened above the extract
blk = src[a:b].replace("#endif\n\nstatic int bio_send", "\nstatic int bio_send", 1)
out = tempfile.mkdtemp(prefix="hl-tls-park-", dir=os.environ.get("TMPDIR"))
open(os.path.join(out, "park_block.inc"), "w").write(blk)
exe = os.path.join(out, "test_tls_park")
r = subprocess.run(["gcc", "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-O1", "-g", "-fsanitize=address,undefined",
                    "-DHL_TLS_PARK_DEFAULT=1", "-I", out, os.path.join(app, "tests_host", "test_tls_park.c"),
                    "-o", exe])
if r.returncode:
    sys.exit("compile failed")
sys.exit(subprocess.run([exe]).returncode)
