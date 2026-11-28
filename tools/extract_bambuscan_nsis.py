#!/usr/bin/env python3
"""
Clean, non-executing NSIS 3.x extractor for Bambu Scan Windows installer.
Extracts application files into ~/Library/Application Support/BambuScan/ExtractedApp
while skipping TempFile/Driven (Windows drivers/VC++ redist), Drivers/, and $PLUGINSDIR/.
Never commits or places proprietary assets inside the git repository.
"""

import argparse
import hashlib
import shutil
import struct
import sys
import zlib
from pathlib import Path

EXPECTED_SHA256 = "fb4f9f0d15bfd5a819b118d2b567a25596da520d1fab309056dcfa9e2f7c0013"

# NSIS Unicode variable IDs: c2 = 0x8080 + var_index (when encoded with high-bit tags)
# Verified directly from installer opcodes:
#   0x8095 (32917) = var 21 ($INSTDIR)
#   0x8096 (32918) = var 22 ($OUTDIR)
#   0x809a (32922) = var 26 ($PLUGINSDIR)
#   0x809f (32927) = var 31 (saved base directory via EW_ASSIGNVAR op=25)
NSIS_VAR_BASE = 0x8080
VAR_INSTDIR = 21
VAR_OUTDIR = 22
VAR_PLUGINSDIR = 26

SKIP_PREFIXES = (
    "$PLUGINSDIR",
    "$INSTDIR/TempFile",
    "$INSTDIR/Drivers",
)


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(4 * 1024 * 1024), b""):
            h.update(chunk)
    return h.hexdigest()


def decode_nsis_str(hdr: bytes, str_off: int, idx: int, nsis_vars: dict[int, str]) -> str:
    if idx < 0:
        return ""
    pos = str_off + idx * 2
    if pos >= len(hdr):
        return ""
    out = []
    while pos + 1 < len(hdr) and len(out) < 1024:
        (ch,) = struct.unpack_from("<H", hdr, pos)
        pos += 2
        if ch == 0:
            break
        if ch in (1, 2, 3, 4):
            (c2,) = struct.unpack_from("<H", hdr, pos) if pos + 1 < len(hdr) else (0,)
            pos += 2
            if ch == 3 and c2 >= NSIS_VAR_BASE:
                v_idx = c2 - NSIS_VAR_BASE
                out.append(nsis_vars.get(v_idx, f"${{VAR:{v_idx}}}"))
            elif ch == 2 and c2 == 8986:
                out.append("$COMMONAPPDATA")
            else:
                out.append(f"${{{ch}:{c2}}}")
        else:
            out.append(chr(ch))
    return "".join(out)


def extract_installer(installer_path: Path, dest_dir: Path, verify_sha: bool = True, include_firmware: bool = False) -> dict:
    if not installer_path.is_file():
        raise FileNotFoundError(f"Installer not found: {installer_path}")

    if verify_sha:
        actual = sha256_file(installer_path)
        if actual != EXPECTED_SHA256:
            raise ValueError(f"SHA-256 mismatch: expected {EXPECTED_SHA256}, got {actual}")

    dest_dir.mkdir(parents=True, exist_ok=True)
    counts = {"extracted": 0, "skipped": 0, "bytes": 0}

    nsis_vars: dict[int, str] = {
        VAR_INSTDIR: "$INSTDIR",
        VAR_OUTDIR: "$INSTDIR",
        VAR_PLUGINSDIR: "$PLUGINSDIR",
    }

    with installer_path.open("rb") as f:
        head = f.read(2 * 1024 * 1024)
        sig_pos = head.find(b"\xef\xbe\xad\xdeNullsoftInst")
        if sig_pos == -1:
            raise RuntimeError("NullsoftInst header signature not found")
        fh_pos = sig_pos - 4
        block_pos = fh_pos + 28
        (comp_len_raw,) = struct.unpack_from("<I", head, block_pos)
        is_comp = bool(comp_len_raw & 0x80000000)
        comp_len = comp_len_raw & 0x7FFFFFFF
        f.seek(block_pos + 4)
        hdr_raw = f.read(comp_len)
        hdr = zlib.decompress(hdr_raw, -15) if is_comp else hdr_raw
        data_base = block_pos + 4 + comp_len

        blocks = [struct.unpack_from("<II", hdr, 4 + i * 8) for i in range(8)]
        entries_off, entries_num = blocks[2]
        str_off = blocks[3][0]

        for i in range(entries_num):
            which, p0, p1, p2, p3, p4, p5 = struct.unpack_from("<iiiiiii", hdr, entries_off + i * 28)
            if which == 11:  # EW_CREATEDIR / SetOutPath
                new_dir = decode_nsis_str(hdr, str_off, p0, nsis_vars).replace("\\", "/").rstrip("/")
                if p1 != 0:  # update $OUTDIR
                    nsis_vars[VAR_OUTDIR] = new_dir
            elif which == 25:  # EW_ASSIGNVAR: vars[p0] = decode(p1)
                if p0 >= 0:
                    nsis_vars[p0] = decode_nsis_str(hdr, str_off, p1, nsis_vars).replace("\\", "/").rstrip("/")
            elif which == 20:  # EW_EXTRACTFILE
                fname = decode_nsis_str(hdr, str_off, p1, nsis_vars).replace("\\", "/")
                cur_dir = nsis_vars.get(VAR_OUTDIR, "$INSTDIR").replace("\\", "/")
                if fname.startswith("$PLUGINSDIR") or any(cur_dir.startswith(p) for p in SKIP_PREFIXES):
                    counts["skipped"] += 1
                    continue

                if cur_dir == "$INSTDIR/Bambu Scan" or cur_dir.startswith("$INSTDIR/Bambu Scan/"):
                    rel_dir = cur_dir[len("$INSTDIR/Bambu Scan"):].lstrip("/")
                    target = dest_dir / rel_dir / fname if rel_dir else dest_dir / fname
                elif include_firmware and (cur_dir == "$COMMONAPPDATA/BambuScan" or cur_dir.startswith("$COMMONAPPDATA/BambuScan/")):
                    rel_dir = cur_dir[len("$COMMONAPPDATA/BambuScan"):].lstrip("/")
                    target = dest_dir / "ProgramData_BambuScan" / rel_dir / fname
                else:
                    counts["skipped"] += 1
                    continue

                resolved = target.resolve()
                if not str(resolved).startswith(str(dest_dir.resolve())):
                    raise RuntimeError(f"Unsafe path detected: {target}")

                f.seek(data_base + p2)
                (raw_len,) = struct.unpack("<I", f.read(4))
                blk_comp = bool(raw_len & 0x80000000)
                blk_len = raw_len & 0x7FFFFFFF
                payload = f.read(blk_len)
                data = zlib.decompress(payload, -15) if blk_comp else payload

                target.parent.mkdir(parents=True, exist_ok=True)
                target.write_bytes(data)
                counts["extracted"] += 1
                counts["bytes"] += len(data)

    return counts


def main() -> int:
    default_out = Path.home() / "Library" / "Application Support" / "BambuScan" / "ExtractedApp"
    ap = argparse.ArgumentParser(description="Extract Bambu Scan NSIS installer cleanly (no drivers).")
    ap.add_argument("installer", type=Path, help="Path to Bambu_Scan_01.00.00.50_public_win64.exe")
    ap.add_argument("-o", "--out", type=Path, default=default_out, help="Destination directory")
    ap.add_argument("--no-verify", action="store_true", help="Skip SHA-256 verification")
    ap.add_argument("--clean", action="store_true", help="Remove destination directory before extracting")
    ap.add_argument("--include-firmware", action="store_true", help="Also extract offline OTA firmware zips")
    args = ap.parse_args()

    if args.clean and args.out.exists():
        shutil.rmtree(args.out)

    res = extract_installer(args.installer, args.out, verify_sha=not args.no_verify, include_firmware=args.include_firmware)
    print(f"Extracted {res['extracted']} files ({res['bytes'] / (1024*1024):.2f} MiB), skipped {res['skipped']} driver/temp/installer files -> {args.out}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
