"""Generates an encrypted per-customer config + a unique key header (run in CI)."""
import os, secrets, pathlib
from urllib.parse import quote
from cryptography.hazmat.primitives.ciphers.aead import AESGCM

host = os.environ["SRT_HOST"].strip()
port = os.environ.get("SRT_PORT", "9000").strip()
latency_ms = int(os.environ.get("SRT_LATENCY_MS", "200"))
streamid = os.environ.get("SRT_STREAMID", "").strip()
passphrase = os.environ.get("SRT_PASSPHRASE", "").strip()

url = f"srt://{host}:{port}?mode=caller&latency={latency_ms * 1000}&connect_timeout=3000&peer_idle_timeout=5000"
if streamid:
    url += "&streamid=" + quote(streamid, safe="")
if passphrase:
    url += "&passphrase=" + quote(passphrase, safe="")

key = secrets.token_bytes(32)
mask = secrets.token_bytes(32)
masked = bytes(a ^ b for a, b in zip(key, mask))
nonce = secrets.token_bytes(12)
blob = AESGCM(key).encrypt(nonce, url.encode(), None)  # ciphertext || tag(16)
ct, tag = blob[:-16], blob[-16:]

out = pathlib.Path("build_config"); out.mkdir(exist_ok=True)
(out / "config.dat").write_bytes(nonce + tag + ct)

def arr(b): return ", ".join(f"0x{x:02x}" for x in b)
pathlib.Path("src/generated_key.h").write_text(
    "#pragma once\n"
    f"static const unsigned char PLR_KEY_A[32] = {{{arr(mask)}}};\n"
    f"static const unsigned char PLR_KEY_B[32] = {{{arr(masked)}}};\n")
print("config generated")
