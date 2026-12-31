"""The encrypted requests and replies between device and server, for the tests
and tools/fake_ingest.py. The format is described in the firmware's
server_link.h. Needs the Python package `cryptography`.
"""
import base64, hashlib, hmac, json, os
from cryptography.hazmat.primitives.ciphers import Cipher, algorithms, modes


def _sign(token, *parts):
    return hmac.new(token.encode(), "\n".join(parts).encode(), hashlib.sha256)

def _crypt(token, way, iv, data):
    key = _sign(token, f"solar-{way}-key", iv).digest()
    c = Cipher(algorithms.AES(key), modes.CTR(bytes.fromhex(iv))).encryptor()
    return c.update(data) + c.finalize()

def _seal(token, way, doc, *signed_first):
    iv = os.urandom(16).hex()
    data = base64.b64encode(_crypt(token, way, iv, json.dumps(doc).encode())).decode()
    sign = _sign(token, f"solar-{way}", *signed_first, iv, data).hexdigest()
    return iv, json.dumps({"iv": iv, "sign": sign, "data": data}, separators=(",", ":")).encode()

def _open(token, way, raw, *signed_first):
    m = json.loads(raw)
    good = _sign(token, f"solar-{way}", *signed_first, m["iv"], m["data"]).hexdigest()
    if not hmac.compare_digest(good, m["sign"]):
        raise ValueError("wrong signature")
    return m["iv"], json.loads(_crypt(token, way, m["iv"], base64.b64decode(m["data"])))

def seal_request(token, doc):
    """What a device sends: (iv, bytes). Adds a MAC that fits the device_id."""
    return _seal(token, "up", {"mac": "a0b1c2" + str(doc.get("device_id", ""))[-6:], **doc})

def open_request(token, raw):
    return _open(token, "up", raw)

def seal_reply(token, doc, request_iv):
    return _seal(token, "down", doc, request_iv)[1]

def open_reply(token, raw, request_iv):
    return _open(token, "down", raw, request_iv)[1]
