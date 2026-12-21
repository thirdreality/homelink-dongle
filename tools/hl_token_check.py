#!/usr/bin/env python3
"""Check the builder's own Muse SDK token without ever printing it.

  hl_token_check.py source <homelink_secrets.h>   is a usable token configured for the build?
  hl_token_check.py image  <firmware.bin>         does this image carry a token?

Exit code: 0 = a token is present, 3 = no token, 2 = the header is there but the token in it is not usable.
Only the length and a short one-way fingerprint are printed, so two builds can be compared without showing the token.
"""
import hashlib
import re
import sys

PLACEHOLDER = "your-token-here"
TOKEN_LEN = 48          # length of the tokens gadgets.muse.ai issues today


def fingerprint(token: bytes) -> str:
    return hashlib.sha256(token).hexdigest()[:8]


def source(path: str) -> int:
    try:
        text = open(path, encoding="utf-8", errors="replace").read()
    except FileNotFoundError:
        print(f"[token] none: {path} does not exist")
        return 3
    text = re.sub(r"/\*.*?\*/", "", text, flags=re.S)          # a token in a comment is not a token
    text = "\n".join(line.split("//")[0] for line in text.splitlines())
    found = re.findall(r'^\s*#\s*define\s+CONFIG_GADGET_SDK_TOKEN\s+"([^"]*)"', text, flags=re.M)
    if not found:
        print(f"[token] ERROR: {path} has no line  #define CONFIG_GADGET_SDK_TOKEN \"mgst_...\"")
        return 2
    if len(found) > 1:
        print(f"[token] ERROR: {path} defines CONFIG_GADGET_SDK_TOKEN {len(found)} times; keep one")
        return 2
    token = found[0]
    if token == "":
        print(f"[token] none: {path} sets an empty token")
        return 3
    if token == PLACEHOLDER:
        print(f"[token] ERROR: {path} still holds the placeholder. Put your own token from gadgets.muse.ai in it.")
        return 2
    if not token.startswith("mgst_") or not re.fullmatch(r"[A-Za-z0-9_\-]+", token):
        print(f"[token] ERROR: the value in {path} is not a Muse SDK token (it must start with mgst_ and have no spaces)")
        return 2
    note = "" if len(token) == TOKEN_LEN else f"; WARNING: {len(token)} characters, tokens are normally {TOKEN_LEN}"
    print(f"[token] set: {len(token)} characters, fingerprint {fingerprint(token.encode())}{note}")
    return 0


def image(path: str) -> int:
    data = open(path, "rb").read()
    tokens = sorted(set(re.findall(rb"mgst_[A-Za-z0-9_\-]{20,}", data)))
    if not tokens:
        print(f"[token] image carries no token: {path}")
        return 3
    for t in tokens:
        print(f"[token] image carries a token: {len(t)} characters, fingerprint {fingerprint(t)}")
    return 0


if __name__ == "__main__":
    if len(sys.argv) != 3 or sys.argv[1] not in ("source", "image"):
        print(__doc__)
        sys.exit(64)
    sys.exit(source(sys.argv[2]) if sys.argv[1] == "source" else image(sys.argv[2]))
