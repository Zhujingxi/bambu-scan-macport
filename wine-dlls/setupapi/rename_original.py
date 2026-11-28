#!/usr/bin/env python3
"""Copy Wine's setupapi.dll to setupapw.dll for the forwarding proxy.

Wine resolves a builtin DLL by the name in its export directory, so a plain renamed copy would
still resolve to "setupapi.dll" (the proxy itself) and the forwarders would recurse. The new name
has the same length so the export name can be patched in place."""
import struct
import sys

OLD, NEW = b"setupapi.dll\0", b"setupapw.dll\0"


def main(src: str, dst: str) -> None:
    data = bytearray(open(src, "rb").read())
    pe = struct.unpack_from("<I", data, 0x3C)[0]
    nsec = struct.unpack_from("<H", data, pe + 6)[0]
    opt_size = struct.unpack_from("<H", data, pe + 20)[0]
    export_rva = struct.unpack_from("<I", data, pe + 24 + 112)[0]

    def offset(rva: int) -> int:
        for i in range(nsec):
            vsize, va, rsize, raw = struct.unpack_from("<IIII", data, pe + 24 + opt_size + i * 40 + 8)
            if va <= rva < va + max(vsize, rsize):
                return rva - va + raw
        raise ValueError(f"rva {rva:#x} not in any section")

    name = offset(struct.unpack_from("<I", data, offset(export_rva) + 12)[0])
    if data[name:name + len(OLD)] != OLD:
        raise SystemExit(f"{src}: export name is {bytes(data[name:name + 16])!r}, expected {OLD!r}")
    data[name:name + len(NEW)] = NEW
    open(dst, "wb").write(data)


if __name__ == "__main__":
    if len(sys.argv) != 3:
        raise SystemExit("usage: rename_original.py <wine setupapi.dll> <out setupapw.dll>")
    main(sys.argv[1], sys.argv[2])
