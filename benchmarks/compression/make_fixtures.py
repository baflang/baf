#!/usr/bin/env python3
"""Writes the fixtures next to this script: one payload in each format.

Half of the payload is source code from the standard library, and half is a log
in JSON. The fixtures are in the repository so that results stay comparable, so
only run this to change them. It needs Python 3.14 for zstd.
"""
import gzip
import json
import random
import zlib
from compression import zstd
from pathlib import Path

HALF = 128 * 1024
here = Path(__file__).resolve().parent
std = here.parent.parent / "std"
code = b"".join((std / name).read_bytes() for name in (
    "strings/strings.baf", "net/url/url.baf", "encoding/json/json.baf", "os/os.baf", "time/time.baf",
    "bufio/bufio.baf", "slices/slices.baf", "path/filepath/filepath.baf", "bytes/bytes.baf"))

rng = random.Random(1)
paths = ["/", "/healthz", "/assets/app.js", "/assets/app.css", "/api/items", "/api/users", "/api/search"]
log = bytearray()
at = 1766448000.0
while len(log) < HALF:
    at += rng.expovariate(40)
    path = rng.choice(paths)
    if path.startswith("/api/"):
        path += f"/{rng.randrange(100000)}"
    record = {"time": round(at, 3), "level": rng.choices(["info", "warn", "error"], [90, 7, 3])[0],
              "method": rng.choices(["GET", "POST", "PUT"], [80, 15, 5])[0], "path": path,
              "status": rng.choices([200, 304, 404, 500], [80, 12, 6, 2])[0],
              "ms": round(rng.lognormvariate(1, 1), 2), "request": f"{rng.getrandbits(64):016x}"}
    log += json.dumps(record, separators=(",", ":")).encode() + b"\n"

assert len(code) >= HALF
payload = code[:HALF] + bytes(log[:HALF])
raw = zlib.compressobj(6, zlib.DEFLATED, -15)
fixtures = {
    "deflate": raw.compress(payload) + raw.flush(),
    "gzip": gzip.compress(payload, 6, mtime=0),
    "zlib": zlib.compress(payload, 6),
    "zstd": zstd.compress(payload, options={
        zstd.CompressionParameter.compression_level: 3, zstd.CompressionParameter.checksum_flag: 1}),
}
for name, data in fixtures.items():
    (here / f"payload.{name}").write_bytes(data)
    print(name, len(data))
