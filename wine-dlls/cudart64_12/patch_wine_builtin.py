#!/usr/bin/env python3
"""Stamp Wine 11 builtin PE signature ("Wine builtin DLL") into a MinGW-built DLL."""
import struct
import sys

def compute_pe_checksum(data: bytes, csum_off: int) -> int:
    total = 0
    n = len(data)
    for i in range(0, n - 1, 2):
        if i == csum_off or i == csum_off + 2:
            continue
        total += data[i] | (data[i + 1] << 8)
        total = (total & 0xFFFF) + (total >> 16)
    if n & 1:
        total += data[-1]
        total = (total & 0xFFFF) + (total >> 16)
    total = (total & 0xFFFF) + (total >> 16)
    return total + n

def main() -> int:
    if len(sys.argv) != 2:
        print("usage: patch_wine_builtin.py <dll>", file=sys.stderr)
        return 1
    path = sys.argv[1]
    buf = bytearray(open(path, "rb").read())
    e_lfanew = struct.unpack_from("<I", buf, 0x3C)[0]
    if e_lfanew < 0x80:
        raise RuntimeError(f"e_lfanew=0x{e_lfanew:x} too small for Wine builtin stub")
    # Wine checks exact "Wine builtin DLL" string at DOS stub offset 0x40
    stub = (
        b"Wine builtin DLL"
        + b"\x00" * 16
        + b"t be run in DOS mode.\r\r\n$"
        + b"\x00" * 7
    )
    assert len(stub) == 0x40
    buf[0x40:0x80] = stub
    csum_off = e_lfanew + 24 + 64
    struct.pack_into("<I", buf, csum_off, 0)
    csum = compute_pe_checksum(bytes(buf), csum_off)
    struct.pack_into("<I", buf, csum_off, csum)
    open(path, "wb").write(buf)
    return 0

if __name__ == "__main__":
    raise SystemExit(main())
