"""HomeLink-616: phone side of Muse Gadget BLE pairing v5 (community, policy confirm_press), for board tests.

Written from the wire contract (upstream linux/src/musegadget/pairing.py + esp32 link_pairing.c), not from our
firmware. `selftest()` checks it against upstream's published vectors (linux/tests/vectors/link_pairing_v5.json).
"""
import base64
import hashlib
import json
import os

from cryptography.hazmat.primitives import hashes, serialization
from cryptography.hazmat.primitives.asymmetric import ec
from cryptography.hazmat.primitives.ciphers.aead import AESGCM
from cryptography.hazmat.primitives.kdf.hkdf import HKDF, HKDFExpand

VERSION = 5
MODEL = "hatch_link"
SUITE = "p256-hkdf-sha256-aes-gcm-v1"
POLICY_BUTTON = "confirm_press"
AUTH_COMMUNITY = "none"
RECORD_LABEL = "hatch-link ble setup v1"
SESSION_ID_LABEL = b"hatch-link session id v1"
VECTORS = os.path.join(os.environ.get("HL_MUSE_UP", os.path.join(os.path.dirname(os.path.abspath(__file__)), "../_deps/muse-gadget-sdk/esp32")), "../linux/tests/vectors/link_pairing_v5.json")


def b64(b):
    return base64.urlsafe_b64encode(b).rstrip(b"=").decode()


def unb64(s):
    return base64.urlsafe_b64decode(s + "=" * (-len(s) % 4))


def transcript(ready, mobile_pub, mobile_nonce, policy=POLICY_BUTTON):
    button = policy == POLICY_BUTTON
    return "\n".join([
        f"hatch-link-pairing-v{VERSION}", f"version={VERSION}", "initiator_role=mobile", "responder_role=link",
        f"device_id={ready['device_id']}", f"node_id={ready['node_id']}", f"mac={ready['mac']}", f"model={MODEL}",
        f"firmware_version={ready['firmware_version']}", f"selected_cipher_suite={SUITE}",
        f"pairing_auth={AUTH_COMMUNITY}", "pairing_auth_epoch=0", f"pairing_policy={policy}",
        f"confirm_timeout_seconds={60 if button else 0}", f"mobile_pub={mobile_pub}",
        f"device_pub={ready['device_pub']}", f"mobile_nonce={mobile_nonce}", f"device_nonce={ready['device_nonce']}",
    ])


def keys(ecdh, mobile_nonce, device_nonce, th):
    salt = hashlib.sha256(mobile_nonce + device_nonce + th).digest()
    secret = HKDF(algorithm=hashes.SHA256(), length=32, salt=salt, info=RECORD_LABEL.encode()).derive(ecdh)
    tx = HKDFExpand(algorithm=hashes.SHA256(), length=32, info=b"mobile->device").derive(secret)
    rx = HKDFExpand(algorithm=hashes.SHA256(), length=32, info=b"device->mobile").derive(secret)
    sid = hashlib.sha256(SESSION_ID_LABEL + th + ecdh).digest()[:16]
    return tx, rx, sid


class Mobile:
    def __init__(self, private_scalar=None, nonce=None):
        self.priv = (ec.derive_private_key(private_scalar, ec.SECP256R1()) if private_scalar
                     else ec.generate_private_key(ec.SECP256R1()))
        self.pub = self.priv.public_key().public_bytes(serialization.Encoding.X962,
                                                       serialization.PublicFormat.UncompressedPoint)
        self.nonce = nonce or os.urandom(16)
        self.tx_counter = 0
        self.rx_counter = 0

    def hello(self):
        return {"action": "pairing_client_hello", "version": VERSION, "pairing_auth": AUTH_COMMUNITY,
                "pairing_policy": POLICY_BUTTON, "mobile_pub": b64(self.pub), "mobile_nonce": b64(self.nonce)}

    def accept_ready(self, ready):
        """Verify pairing_ready like the app does; derive keys. Raises on any mismatch."""
        assert ready.get("type") == "pairing_ready", ready
        assert ready["version"] == VERSION and ready["model"] == MODEL
        assert ready["pairing_auth"] == AUTH_COMMUNITY and ready["pairing_auth_epoch"] == 0
        assert ready["pairing_policy"] == POLICY_BUTTON
        assert "device_proof" not in ready
        t = transcript(ready, b64(self.pub), b64(self.nonce))
        th = hashlib.sha256(t.encode()).digest()
        assert b64(th) == ready["transcript_hash"], "transcript hash mismatch"
        dev = ec.EllipticCurvePublicKey.from_encoded_point(ec.SECP256R1(), unb64(ready["device_pub"]))
        ecdh = self.priv.exchange(ec.ECDH(), dev)
        tx, rx, sid = keys(ecdh, self.nonce, unb64(ready["device_nonce"]), th)
        assert b64(sid) == ready["session_id"], "session id mismatch"
        self.tx, self.rx, self.sid = AESGCM(tx), AESGCM(rx), b64(sid)
        return t

    @staticmethod
    def _nonce(direction, counter):
        return bytes([direction, 0, 0, 0]) + counter.to_bytes(8, "big")

    def _aad(self, arrow, counter):
        return f"{RECORD_LABEL}|{self.sid}|{arrow}|{counter}".encode()

    def seal(self, command, counter=None):
        if counter is None:
            counter = self.tx_counter
            self.tx_counter += 1
        ct = self.tx.encrypt(self._nonce(0, counter), json.dumps(command, separators=(",", ":")).encode(),
                             self._aad("m2d", counter))
        return {"action": "pairing_encrypted", "session_id": self.sid, "counter": str(counter),
                "ciphertext": b64(ct[:-16]), "tag": b64(ct[-16:])}

    def open(self, env):
        assert env.get("type") == "pairing_encrypted" and env["session_id"] == self.sid, env
        c = int(env["counter"])
        assert c == self.rx_counter, f"device counter {c}, expected {self.rx_counter}"
        self.rx_counter += 1
        pt = self.rx.decrypt(self._nonce(1, c), unb64(env["ciphertext"]) + unb64(env["tag"]), self._aad("d2m", c))
        return json.loads(pt)


def selftest():
    """Check transcript / key schedule / record layer against upstream's community_v5 vector. Returns list of checks."""
    v = next(x for x in json.load(open(VECTORS))["vectors"] if x["name"] == "community_v5")
    out = []
    m = Mobile(int(v["mobile_private_scalar_hex"], 16), unb64(v["mobile_nonce"]))
    out.append(("mobile_pub", b64(m.pub) == v["mobile_pub"]))
    ready = {k: v[k] for k in ("device_id", "node_id", "mac", "firmware_version", "device_pub", "device_nonce",
                               "transcript_hash", "session_id", "version", "model", "pairing_auth",
                               "pairing_auth_epoch", "pairing_policy")}
    ready["type"] = "pairing_ready"
    t = m.accept_ready(ready)
    out.append(("transcript text", t == v["transcript"]))
    out.append(("session_id", m.sid == v["session_id"]))
    env = m.seal(json.loads(v["client_finished_plaintext"]))
    out.append(("client_finished ciphertext", env["ciphertext"] == v["client_finished_ciphertext"]
                and env["tag"] == v["client_finished_tag"]))
    # decrypt side: device record encrypted with mobile_rx key must open
    dev = AESGCM(bytes.fromhex(v["mobile_rx_key_hex"]))
    ct = dev.encrypt(Mobile._nonce(1, 0), b'{"type":"status","status":"confirm_required"}',
                     f"{RECORD_LABEL}|{v['session_id']}|d2m|0".encode())
    got = m.open({"type": "pairing_encrypted", "session_id": v["session_id"], "counter": "0",
                  "ciphertext": b64(ct[:-16]), "tag": b64(ct[-16:])})
    out.append(("open device record", got == {"type": "status", "status": "confirm_required"}))
    return out


if __name__ == "__main__":
    res = selftest()
    for n, ok in res:
        print(("PASS " if ok else "FAIL ") + n)
    raise SystemExit(0 if all(ok for _, ok in res) else 1)
