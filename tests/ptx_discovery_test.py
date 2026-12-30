"""Run with python3 tests/ptx_discovery_test.py build/metal-runtime/bambuscan-ptx-compile."""

import hashlib
import os
from pathlib import Path
import socketserver
import struct
import subprocess
import sys
import tempfile
import threading


class Engine(socketserver.StreamRequestHandler):
    """Capture the actual precompile requests without starting Metal or Wine."""

    def handle(self):
        header = struct.Struct("<IIIIQII")
        while raw := self.rfile.read(header.size):
            magic, version, command, _, request, length, _ = header.unpack(raw)
            self.server.requests.append((command, self.rfile.read(length)))
            self.wfile.write(header.pack(magic, version, command, 0, request, 0, 0))


def fatbin(ptx):
    entry = bytearray(64)
    struct.pack_into("<H2xIQ", entry, 0, 1, len(entry), len(ptx))
    struct.pack_into("<I", entry, 28, 89)
    return struct.pack("<IHHQ", 0xBA55ED50, 1, 16, len(entry) + len(ptx)) + entry + ptx


def check(compiler, root, engine):
    app = root / "app"
    app.mkdir()
    dll = app / "example.DLL"
    cache = root / "cache"
    snapshot = cache / "ptx-discovery.bin"
    first = b".version 8.0\n// first"
    other = b".version 8.0\n// other"
    dll.write_bytes(fatbin(first))

    def run(expected, *args, directory=cache):
        engine.requests = []
        result = subprocess.run(
            [compiler, "--app-dir", app, "--cache-dir", directory,
             "--engine-socket", engine.server_address, *args],
            capture_output=True, text=True, timeout=10,
        )
        assert result.returncode == 0, (result.stdout, result.stderr)
        assert engine.requests[-1] == (24, b"")
        assert sorted(engine.requests[:-1]) == sorted((23, ptx) for ptx in expected)
        assert "example/mod_0000_sm89.ptx" in result.stdout

    run([first])
    original = snapshot.read_bytes()
    inode = snapshot.stat().st_ino
    (app / "NvInfer_extra.dll").write_bytes(fatbin(other))
    run([first])
    assert snapshot.stat().st_ino == inode

    # Recompute valid digests for bad versions and lengths to test their own checks.
    body = original[:-32]
    assert original[-32:] == hashlib.sha256(body).digest()
    old = body.replace(b"PTX v1", b"PTX v0")
    size_offset = body.index(first) - 4
    oversized = body[:size_offset] + b"\xff" * 4 + body[size_offset + 4:]
    for damaged in (original[:-1], original.replace(first, other), original + b"extra",
                    old + hashlib.sha256(old).digest(), oversized + hashlib.sha256(oversized).digest()):
        assert damaged != original
        snapshot.write_bytes(damaged)
        run([first])
        assert snapshot.read_bytes() == original

    # Preserve both size and mtime. The cache must still detect an in-place edit.
    st = dll.stat()
    dll.write_bytes(fatbin(other))
    os.utime(dll, ns=(st.st_atime_ns, st.st_mtime_ns))
    run([other])
    second = app / "second.dll"
    second.write_bytes(fatbin(first))
    run([other], "--filter", "example")
    run([first, other])
    second.unlink()
    run([other])
    run([other], directory=snapshot)  # A file in place of the cache directory.
    snapshot.unlink()
    second.symlink_to("missing.dll")
    run([other])
    assert not snapshot.exists()  # Never publish an incomplete inventory.


if __name__ == "__main__":
    with tempfile.TemporaryDirectory(dir="/tmp") as temp:
        with socketserver.ThreadingUnixStreamServer(f"{temp}/engine.sock", Engine) as server:
            threading.Thread(target=server.serve_forever, daemon=True).start()
            try:
                check(sys.argv[1], Path(temp), server)
            finally:
                server.shutdown()
