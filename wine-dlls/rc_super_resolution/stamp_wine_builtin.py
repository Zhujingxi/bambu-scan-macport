#!/usr/bin/env python3
"""Stamp the 'Wine builtin DLL' signature into the DOS stub of a PE64 DLL."""
import struct
import sys


def main() -> int:
    if len(sys.argv) != 2:
        print(f"usage: {sys.argv[0]} <pe-dll-path>", file=sys.stderr)
        return 1

    path = sys.argv[1]
    with open(path, "r+b") as f:
        hdr = f.read(0x40)
        if len(hdr) < 0x40 or hdr[:2] != b"MZ":
            raise RuntimeError(f"{path}: invalid MZ header")
        e_lfanew = struct.unpack_from("<I", hdr, 0x3C)[0]
        if e_lfanew < 0x60:
            raise RuntimeError(f"{path}: e_lfanew=0x{e_lfanew:x} too small for Wine builtin stub")
        stub = b"Wine builtin DLL" + b"\x00" * 16
        f.seek(0x40)
        f.write(stub)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
