#!/usr/bin/env python3
"""
Static PTX, Fatbin & Binary Audit tool for the Bambu Scan Apple Silicon (arm64) port.

Scans all .dll and .exe binaries in ~/Library/Application Support/BambuScan/ExtractedApp/
for NVIDIA fatbin containers (magic 0xba55ed50), decompresses PTX payloads (LZ4 raw block,
LZ4 frame via /opt/homebrew/bin/lz4, zlib, or uncompressed), deduplicates across SM targets
(choosing the highest SM per fatbin while checking lower SMs for extra symbols), saves
canonical PTX modules outside the git repository under:
  ~/Library/Application Support/BambuScan/ExtractedPTX/<dll_stem>/mod_XXXX_smYY.ptx
and writes a complete machine-readable inventory + Apple Silicon cliff-risk analysis to:
  ~/Library/Application Support/BambuScan/Audit/ptx_inventory.json
"""

from __future__ import annotations

import argparse
import hashlib
import json
import math
import os
import re
import shutil
import struct
import subprocess
import sys
import zlib
from collections import Counter, defaultdict
from functools import lru_cache
from pathlib import Path
from typing import Any

FATBIN_MAGIC = 0xBA55ED50
FATBIN_MAGIC_BYTES = b"\x50\xed\x55\xba"
LZ4_FRAME_MAGIC = b"\x04\x22\x4d\x18"

FLAG_64BIT = 0x0001
FLAG_ZLIB = 0x0010
FLAG_HOST_BITS = 0x0040
FLAG_LZ4 = 0x2000

APPLE_M_MAX_THREADGROUP_BYTES = 32768

PTX_TYPE_BYTES = {
    ".b8": 1, ".u8": 1, ".s8": 1, ".pred": 1,
    ".b16": 2, ".u16": 2, ".s16": 2, ".f16": 2, ".bf16": 2,
    ".b32": 4, ".u32": 4, ".s32": 4, ".f32": 4, ".f16x2": 4, ".bf16x2": 4,
    ".b64": 8, ".u64": 8, ".s64": 8, ".f64": 8,
    ".b128": 16,
    ".texref": 8, ".samplerref": 8, ".surfref": 8,
}

SPECIAL_REG_RE = re.compile(
    r"%(tid|ntid|ctaid|nctaid|laneid|warpid|nwarpid|smid|nsmid|gridid|"
    r"lanemask_(?:eq|le|lt|ge|gt)|clock(?:64)?|globaltimer(?:_lo|_hi)?|"
    r"dynamic_smem_size|total_smem_size|pm[0-7]|envreg[0-9]+)(?:\.[xyzw])?\b"
)

PRIMARY_DLLS = [
    "DeepFusion.dll",
    "recon_forte.dll",
    "multiresreconstruction.dll",
    "Mesh.dll",
    "dragon.dll",
]
AUXILIARY_DLLS = [
    "caitlyn.dll",
    "core_grail.dll",
    "embroidery.dll",
    "gemini.dll",
    "stitch_glide.dll",
]
VENDOR_THIRD_PARTY_DLLS = {"nvinfer_10.dll"}


@lru_cache(maxsize=1)
def _lz4_decoder():
    """Load the macOS raw-block decoder once, if available."""
    if sys.platform != "darwin":
        return None
    try:
        import ctypes
        decode = ctypes.CDLL("/usr/lib/libcompression.dylib").compression_decode_buffer
    except (ImportError, OSError, AttributeError):
        return None
    decode.argtypes = (ctypes.c_void_p, ctypes.c_size_t, ctypes.c_char_p, ctypes.c_size_t,
                       ctypes.c_void_p, ctypes.c_int)
    decode.restype = ctypes.c_size_t

    def decompress(src, size):
        # compression_decode_buffer reports a full destination even on truncation.
        out = ctypes.create_string_buffer(size + 1)
        written = decode(out, len(out), src, len(src), None, 0x101)  # COMPRESSION_LZ4_RAW
        if written == 0:
            raise ValueError("Invalid LZ4 raw block")
        if written != size:
            raise ValueError(f"LZ4 decompressed size mismatch: expected {size}")
        return out[:size]

    return decompress


def lz4_decompress_raw_block(src: bytes, expected_size: int = 0) -> bytes:
    """Avoid preallocating from an unknown or implausible fatbin header."""
    if 0 < expected_size < 128 << 20 and expected_size <= 255 * len(src):
        decode = _lz4_decoder()
        if decode is not None:
            return decode(src, expected_size)
    return _lz4_decompress_python(src, expected_size)


def _lz4_decompress_python(src: bytes, expected_size: int) -> bytes:
    """Portable raw block decompressor (handles overlapping matches)."""
    out = bytearray()
    i = 0
    n = len(src)
    while i < n:
        token = src[i]
        i += 1
        lit_len = token >> 4
        if lit_len == 15:
            while i < n:
                b = src[i]
                i += 1
                lit_len += b
                if b != 255:
                    break
        if i + lit_len > n:
            raise ValueError(f"LZ4 literal length {lit_len} exceeds input at {i}/{n}")
        if expected_size > 0 and len(out) + lit_len > expected_size:
            raise ValueError(f"LZ4 decompressed size mismatch: expected {expected_size}")
        out.extend(src[i : i + lit_len])
        i += lit_len
        if i >= n:
            break
        if i + 2 > n:
            raise ValueError(f"LZ4 truncated match offset at {i}/{n}")
        offset = src[i] | (src[i + 1] << 8)
        i += 2
        if offset == 0 or offset > len(out):
            raise ValueError(f"LZ4 invalid match offset {offset} (out_len={len(out)})")
        match_len = (token & 0x0F) + 4
        if (token & 0x0F) == 15:
            while i < n:
                b = src[i]
                i += 1
                match_len += b
                if b != 255:
                    break
            else:
                raise ValueError("LZ4 truncated match length")
        if expected_size > 0 and len(out) + match_len > expected_size:
            raise ValueError(f"LZ4 decompressed size mismatch: expected {expected_size}")
        if offset >= match_len:
            start = len(out) - offset
            out.extend(out[start : start + match_len])
        else:
            for _ in range(match_len):
                out.append(out[-offset])
    result = bytes(out)
    if expected_size > 0 and len(result) != expected_size:
        raise ValueError(
            f"LZ4 decompressed size mismatch: got {len(result)}, expected {expected_size}"
        )
    return result


def decompress_ptx_payload(
    raw: bytes,
    flags: int,
    compressed_size: int,
    uncompressed_size: int,
    lz4_bin: str,
) -> tuple[str, str]:
    """Decompress fatbin entry payload and validate UTF-8 PTX text."""
    if flags & FLAG_LZ4:
        if not 0 <= compressed_size <= len(raw):
            raise ValueError("LZ4 compressed size exceeds payload")
        c_slice = raw[:compressed_size] if compressed_size else raw
        if c_slice.startswith(LZ4_FRAME_MAGIC):
            proc = subprocess.run(
                [lz4_bin, "-d", "-q"],
                input=c_slice,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                check=True,
            )
            data = proc.stdout
            method = "lz4_frame"
        else:
            data = lz4_decompress_raw_block(c_slice, expected_size=uncompressed_size)
            method = "lz4_block"
    elif flags & FLAG_ZLIB:
        c_slice = raw[:compressed_size] if 0 < compressed_size <= len(raw) else raw
        data = zlib.decompress(c_slice)
        method = "zlib"
    else:
        data = raw
        method = "raw"

    text = data.rstrip(b"\x00").decode("utf-8", errors="strict")
    if ".version " not in text or ".target " not in text:
        raise ValueError("Decompressed PTX missing .version or .target directive")
    return text, method


def parse_pe_imports_exports(data: bytes) -> dict[str, Any]:
    """Lightweight PE32/PE32+ import and export table reader."""
    if len(data) < 0x40 or data[:2] != b"MZ":
        return {}
    pe_off = struct.unpack_from("<I", data, 0x3C)[0]
    if pe_off + 24 > len(data) or data[pe_off : pe_off + 4] != b"PE\x00\x00":
        return {}
    machine, nsec, _ts, _sym, _nsym, opt_sz, chars = struct.unpack_from("<HHIIIHH", data, pe_off + 4)
    opt_off = pe_off + 24
    magic = struct.unpack_from("<H", data, opt_off)[0]
    is_pe64 = magic == 0x20B
    dd_off = opt_off + (112 if is_pe64 else 96)
    sec_off = opt_off + opt_sz
    secs = []
    for i in range(nsec):
        if sec_off + (i + 1) * 40 > len(data):
            break
        name, vsz, va, rsz, rptr = struct.unpack_from("<8sIIII", data, sec_off + i * 40)
        secs.append((name.rstrip(b"\x00").decode("ascii", "ignore"), va, vsz, rptr, rsz))

    def rva_to_off(rva: int) -> int | None:
        if rva == 0:
            return None
        for _n, sva, svsz, srptr, srsz in secs:
            span = max(svsz, srsz)
            if sva <= rva < sva + span:
                off = srptr + (rva - sva)
                return off if off < len(data) else None
        return None

    def read_cstr(off: int | None) -> str:
        if off is None or off >= len(data):
            return ""
        end = data.find(b"\x00", off, min(len(data), off + 512))
        if end == -1:
            end = min(len(data), off + 512)
        return data[off:end].decode("ascii", "ignore")

    imports: dict[str, list[str]] = {}
    if dd_off + 16 <= len(data):
        imp_rva, imp_sz = struct.unpack_from("<II", data, dd_off + 8)
        off = rva_to_off(imp_rva)
        while off is not None and off + 20 <= len(data):
            ilt_rva, _ts, _fwd, name_rva, iat_rva = struct.unpack_from("<IIIII", data, off)
            if ilt_rva == 0 and name_rva == 0 and iat_rva == 0:
                break
            dll_name = read_cstr(rva_to_off(name_rva))
            if dll_name:
                syms: list[str] = []
                th_off = rva_to_off(ilt_rva if ilt_rva else iat_rva)
                step = 8 if is_pe64 else 4
                fmt = "<Q" if is_pe64 else "<I"
                ord_bit = (1 << 63) if is_pe64 else (1 << 31)
                idx = 0
                while th_off is not None and th_off + (idx + 1) * step <= len(data):
                    val = struct.unpack_from(fmt, data, th_off + idx * step)[0]
                    if val == 0:
                        break
                    if val & ord_bit:
                        syms.append(f"Ordinal#{val & 0xFFFF}")
                    else:
                        h_off = rva_to_off(val & 0x7FFFFFFF)
                        if h_off is not None and h_off + 2 < len(data):
                            syms.append(read_cstr(h_off + 2))
                    idx += 1
                imports[dll_name] = syms
            off += 20

    exports: list[str] = []
    if dd_off + 8 <= len(data):
        exp_rva, _exp_sz = struct.unpack_from("<II", data, dd_off)
        e_off = rva_to_off(exp_rva)
        if e_off is not None and e_off + 40 <= len(data):
            _fl, _ts, _maj, _min, _n_rva, _base, _n_funcs, n_names, _f_rva, names_rva, _ord_rva = (
                struct.unpack_from("<IIHHIIIIIII", data, e_off)
            )
            no = rva_to_off(names_rva)
            if no is not None:
                for i in range(min(n_names, 10000)):
                    if no + (i + 1) * 4 > len(data):
                        break
                    nrva = struct.unpack_from("<I", data, no + i * 4)[0]
                    exports.append(read_cstr(rva_to_off(nrva)))

    return {
        "machine": hex(machine),
        "is_pe64": is_pe64,
        "sections": [s[0] for s in secs],
        "imports": imports,
        "exports_count": len(exports),
        "exports": exports if len(exports) <= 100 else exports[:100],
    }


def extract_fatbins_from_binary(path: Path, lz4_bin: str, decode_ptx: bool = True) -> list[dict[str, Any]]:
    """Scan binary for valid NVIDIA fatbin containers (0xba55ed50) and decode entries."""
    data = path.read_bytes()
    size = len(data)
    fatbins: list[dict[str, Any]] = []
    pos = 0
    while True:
        pos = data.find(FATBIN_MAGIC_BYTES, pos)
        if pos == -1:
            break
        if pos + 16 > size:
            break
        magic, version, header_size, fat_size = struct.unpack_from("<IHHQ", data, pos)
        if magic != FATBIN_MAGIC or version != 1 or header_size < 16 or fat_size == 0:
            pos += 4
            continue
        end = pos + header_size + fat_size
        if end > size:
            pos += 4
            continue

        cur = pos + header_size
        entries: list[dict[str, Any]] = []
        valid = True
        while cur < end:
            if cur + 16 > end:
                valid = False
                break
            kind, attr, ehsz, psz = struct.unpack_from("<HHIQ", data, cur)
            if ehsz < 48 or cur + ehsz + psz > end:
                valid = False
                break
            comp_sz, u14, ptx_minor, ptx_major, arch, id_off, id_sz, flags = struct.unpack_from(
                "<IIHHIIIQ", data, cur + 16
            )
            uncomp_sz = struct.unpack_from("<Q", data, cur + 0x38)[0] if ehsz >= 0x40 else 0
            ident = ""
            if id_off and id_sz and cur + id_off + id_sz <= cur + ehsz:
                ident = data[cur + id_off : cur + id_off + id_sz].rstrip(b"\x00").decode("utf-8", "ignore")

            entry_info: dict[str, Any] = {
                "kind": kind,
                "kind_name": {1: "ptx", 2: "elf_cubin", 4: "nvvm_ltoir"}.get(kind, f"unknown_{kind}"),
                "attr": attr,
                "entry_header_size": ehsz,
                "payload_size": psz,
                "compressed_size": comp_sz,
                "uncompressed_size": uncomp_sz,
                "version_field": f"{ptx_major}.{ptx_minor}",
                "arch": arch,
                "sm": f"sm_{arch}",
                "flags": flags,
                "flags_hex": hex(flags),
                "identifier": ident,
            }
            if kind == 1 and decode_ptx:
                raw_payload = data[cur + ehsz : cur + ehsz + psz]
                ptx_text, comp_method = decompress_ptx_payload(
                    raw_payload, flags, comp_sz, uncomp_sz, lz4_bin
                )
                entry_info["compression"] = comp_method
                entry_info["ptx_text"] = ptx_text
                entry_info["ptx_bytes"] = len(ptx_text.encode("utf-8"))
            entries.append(entry_info)
            cur += ehsz + psz

        if not valid or cur != end:
            pos += 4
            continue

        fatbins.append(
            {
                "fatbin_index": len(fatbins),
                "offset": pos,
                "offset_hex": hex(pos),
                "header_size": header_size,
                "fat_size": fat_size,
                "entries": entries,
            }
        )
        pos = end

    return fatbins


# -------------------- PTX Parser & Analyzer --------------------


def strip_ptx_comments(text: str) -> str:
    """Remove /* ... */ and // ... comments while preserving structure."""
    text = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
    text = re.sub(r"//[^\r\n]*", "", text)
    return text


def find_matching(text: str, start: int, open_ch: str, close_ch: str) -> int:
    depth = 0
    for i in range(start, len(text)):
        ch = text[i]
        if ch == open_ch:
            depth += 1
        elif ch == close_ch:
            depth -= 1
            if depth == 0:
                return i
    raise ValueError(f"Unclosed {open_ch} starting at {start}")


def split_top_level_and_funcs(clean_text: str) -> tuple[list[str], list[dict[str, Any]]]:
    """
    Parse cleaned PTX text into top-level statements and .entry / .func definitions.
    Properly handles newline-terminated PTX directives (.version, .target, .address_size,
    .file, .loc), multi-line ';' statements, global array initializers {...}, and function bodies.
    """
    top_stmts: list[str] = []
    funcs: list[dict[str, Any]] = []
    n = len(clean_text)
    i = 0

    def skip_ws(idx: int) -> int:
        while idx < n and clean_text[idx].isspace():
            idx += 1
        return idx

    while True:
        i = skip_ws(i)
        if i >= n:
            break

        # Newline-terminated module-level PTX directives (no trailing ';')
        if re.match(r"\.(?:version|target|address_size|file|loc)\b", clean_text[i : i + 32]):
            nl = clean_text.find("\n", i)
            if nl == -1:
                nl = n
            stmt = clean_text[i:nl].strip()
            if stmt:
                top_stmts.append(stmt)
            i = nl + 1
            continue

        # Scan until ';' or '{' (outside parens, watching for '=' before '{')
        paren_depth = 0
        saw_eq = False
        j = i
        while j < n:
            ch = clean_text[j]
            if ch == "(":
                paren_depth += 1
            elif ch == ")":
                paren_depth = max(0, paren_depth - 1)
            elif ch == "=" and paren_depth == 0:
                saw_eq = True
            elif ch == ";" and paren_depth == 0:
                stmt = clean_text[i:j].strip()
                if stmt:
                    top_stmts.append(stmt)
                i = j + 1
                break
            elif ch == "{" and paren_depth == 0:
                if saw_eq:
                    end_brace = find_matching(clean_text, j, "{", "}")
                    j = end_brace + 1
                    continue
                header = clean_text[i:j].strip()
                end_brace = find_matching(clean_text, j, "{", "}")
                body = clean_text[j + 1 : end_brace]
                funcs.append({"header": header, "body": body})
                i = end_brace + 1
                break
            j += 1
        else:
            tail = clean_text[i:].strip()
            if tail:
                top_stmts.append(tail)
            break

    return top_stmts, funcs


def parse_func_header(header: str) -> dict[str, Any]:
    """Extract kind (entry/func), name, visibility, params, and launch hints from header."""
    # Match .entry or .func
    # Note: .func can have optional return param list: .func (.param .b32 retval) name (params...)
    m = re.match(
        r"^(?P<vis>(?:\.(?:visible|weak|extern)\s+)*)\.(?P<kind>entry|func)\s+(?P<rest>.*)$",
        header,
        re.S,
    )
    if not m:
        return {"kind": "unknown", "name": header[:60], "visibility": [], "hints": {}}

    vis = re.findall(r"\.(visible|weak|extern)", m.group("vis"))
    kind = m.group("kind")
    rest = m.group("rest").strip()

    ret_params = ""
    if rest.startswith("("):
        end_ret = find_matching(rest, 0, "(", ")")
        ret_params = rest[1:end_ret].strip()
        rest = rest[end_ret + 1 :].strip()

    m_name = re.match(r"^([^\s(]+)\s*(.*)$", rest, re.S)
    name = m_name.group(1) if m_name else rest
    tail = m_name.group(2).strip() if m_name else ""

    params_str = ""
    hints_str = tail
    if tail.startswith("("):
        end_p = find_matching(tail, 0, "(", ")")
        params_str = tail[1:end_p].strip()
        hints_str = tail[end_p + 1 :].strip()

    hints: dict[str, Any] = {}
    for hm in re.finditer(r"\.(maxntid|reqntid|maxnreg|minnctapersm)\s+([^.\n]+)", hints_str):
        k = hm.group(1)
        vals = [int(x.strip()) for x in hm.group(2).split(",") if x.strip().isdigit()]
        hints[k] = vals[0] if len(vals) == 1 and k in ("maxnreg", "minnctapersm") else vals

    return {
        "kind": kind,
        "name": name,
        "visibility": vis,
        "ret_params": ret_params,
        "params": params_str,
        "hints": hints,
    }


def parse_mem_decl(stmt: str) -> dict[str, Any] | None:
    """
    Parse .shared / .local / .const / .global / .texref / .surfref / .samplerref declarations.
    Handles scalar, 1D/multi-D arrays, vector types (.v2/.v4), and .extern .shared [].
    """
    m = re.match(
        r"^(?P<mods>(?:\.(?:extern|visible|weak|common)\s+)*)\.(?P<space>shared|local|const|global|texref|surfref|samplerref)\b(?P<rest>.*)$",
        stmt.strip(),
        re.S,
    )
    if not m:
        return None
    mods = re.findall(r"\.(extern|visible|weak|common)", m.group("mods"))
    space = m.group("space")
    rest = m.group("rest").strip()
    is_extern = "extern" in mods

    # Strip initializer if present (outside brackets)
    head = rest.split("=", 1)[0].strip()

    if space in ("texref", "surfref", "samplerref"):
        return {
            "space": space,
            "is_extern": is_extern,
            "name": head.split()[-1] if head else "",
            "bytes": None,
            "raw": stmt[:160],
        }

    # Find alignment, vector factor, and base type
    align = None
    am = re.search(r"\.align\s+(\d+)", head)
    if am:
        align = int(am.group(1))
    vec = 1
    vm = re.search(r"\.v([24])\b", head)
    if vm:
        vec = int(vm.group(1))

    elem_bytes = 1
    elem_type = None
    for tname, tb in PTX_TYPE_BYTES.items():
        if re.search(re.escape(tname) + r"\b", head):
            elem_type = tname
            elem_bytes = tb
            break

    # Last token contains symbol[dims]
    tokens = head.split()
    sym_part = tokens[-1] if tokens else ""
    sm = re.match(r"^([^[\s]+)((?:\[\d*\])*)$", sym_part)
    sym_name = sm.group(1) if sm else sym_part
    dims_str = sm.group(2) if sm else ""

    if "[]" in dims_str or (is_extern and not dims_str):
        total_bytes = None
        dims: list[int | None] = [None]
    elif dims_str:
        dims = [int(d) for d in re.findall(r"\[(\d+)\]", dims_str)]
        count = 1
        for d in dims:
            count *= d
        total_bytes = elem_bytes * vec * count
    else:
        dims = []
        total_bytes = elem_bytes * vec

    return {
        "space": space,
        "is_extern": is_extern,
        "name": sym_name,
        "align": align,
        "type": elem_type,
        "vec": vec,
        "dims": dims,
        "bytes": total_bytes,
        "raw": stmt[:160],
    }


def extract_body_statements(body: str) -> list[str]:
    """
    Extract semicolon-terminated statements inside a PTX function body,
    stripping scope braces '{' and '}' (while preserving operand braces like '{%r1, %r2}').
    """
    stmts: list[str] = []
    n = len(body)
    i = 0
    while i < n:
        while i < n and (body[i].isspace() or body[i] in "{}"):
            i += 1
        if i >= n:
            break
        # Read until ';' (skipping braces inside operands like {%r1, %r2} or nested scopes if statement has '{')
        # Wait: in PTX, a scope block starts with '{' before any opcode; we skipped leading '{' above.
        # Labels end with ':' and have no ';', e.g., `$L__BB0_1:`
        brace_depth = 0
        paren_depth = 0
        j = i
        while j < n:
            ch = body[j]
            if ch == "(":
                paren_depth += 1
            elif ch == ")":
                paren_depth = max(0, paren_depth - 1)
            elif ch == "{":
                brace_depth += 1
            elif ch == "}":
                if brace_depth > 0:
                    brace_depth -= 1
                else:
                    # End of an enclosing scope block without ';' (shouldn't normally happen inside stmt)
                    break
            elif ch == ";" and brace_depth == 0 and paren_depth == 0:
                stmt = body[i:j].strip()
                if stmt:
                    stmts.append(stmt)
                i = j + 1
                break
            elif ch == ":" and brace_depth == 0 and paren_depth == 0:
                candidate = body[i:j].strip()
                # Check if candidate is purely a label (single identifier, no whitespace, not inside directive)
                if candidate and not candidate.startswith(".") and not re.search(r"\s", candidate):
                    # Label! Skip label and keep scanning remaining statements
                    i = j + 1
                    while i < n and (body[i].isspace() or body[i] in "{}"):
                        i += 1
                    j = i
                    continue
            j += 1
        else:
            tail = body[i:].strip()
            if tail:
                stmts.append(tail)
            break
    return stmts


def classify_instruction(stmt: str) -> dict[str, Any] | None:
    """
    Parse a non-directive PTX instruction statement.
    Returns None if stmt is a directive (.reg, .local, .shared, .param, .pragma, .loc, etc.).
    """
    s = stmt.strip()
    if not s or s.startswith("."):
        return None
    # Strip leading predicate @%p or @!%p
    pred = None
    pm = re.match(r"^@(!?%[^\s]+)\s+(.*)$", s, re.S)
    if pm:
        pred = pm.group(1)
        s = pm.group(2).strip()
    if not s or s.startswith("."):
        return None

    # Extract opcode token (first whitespace-delimited token)
    om = re.match(r"^([a-zA-Z][a-zA-Z0-9_.]*)(?:\s+(.*))?$", s, re.S)
    if not om:
        return None
    full_opcode = om.group(1)
    operands = om.group(2) or ""
    base_opcode = full_opcode.split(".", 1)[0]

    call_target = None
    if base_opcode == "call":
        # call[.uni] [(ret), ] target [, (args)]
        cm = re.match(r"^(?:\([^)]*\)\s*,\s*)?([^,\s(]+)", operands.strip())
        if cm:
            call_target = cm.group(1)

    return {
        "predicated": pred is not None,
        "full_opcode": full_opcode,
        "base_opcode": base_opcode,
        "operands": operands,
        "call_target": call_target,
    }


def analyze_ptx_module(ptx_text: str) -> dict[str, Any]:
    clean = strip_ptx_comments(ptx_text)
    top_stmts, raw_funcs = split_top_level_and_funcs(clean)

    ptx_version = None
    target = None
    address_size = None
    module_mem: list[dict[str, Any]] = []
    extern_shared_syms: list[str] = []
    extern_funcs: list[str] = []
    reg_sregs = Counter()

    for stmt in top_stmts:
        if stmt.startswith(".version "):
            ptx_version = stmt.split(None, 1)[1].strip()
        elif stmt.startswith(".target "):
            target = stmt.split(None, 1)[1].strip()
        elif stmt.startswith(".address_size "):
            address_size = int(stmt.split(None, 1)[1].strip())
        elif ".func" in stmt and re.match(r"^(?:\.(?:extern|visible|weak)\s+)*\.func\b", stmt):
            fh = parse_func_header(stmt)
            extern_funcs.append(fh["name"])
        else:
            md = parse_mem_decl(stmt)
            if md:
                module_mem.append(md)
                if md["space"] == "shared" and md["is_extern"]:
                    extern_shared_syms.append(md["name"])

    entries: list[dict[str, Any]] = []
    helpers: list[dict[str, Any]] = []
    mod_op_full = Counter()
    mod_op_base = Counter()

    for rf in raw_funcs:
        hdr = parse_func_header(rf["header"])
        body = rf["body"]
        stmts = extract_body_statements(body)

        mem_decls: list[dict[str, Any]] = []
        static_shared_bytes = 0
        local_bytes = 0
        const_bytes = 0
        has_extern_shared_ref = False
        extern_shared_refs_used: list[str] = []
        for esym in extern_shared_syms:
            if esym and esym in body:
                has_extern_shared_ref = True
                extern_shared_refs_used.append(esym)

        # Also check special registers inside body
        body_sregs = Counter()
        for sm in SPECIAL_REG_RE.finditer(body):
            body_sregs[sm.group(0)] += 1
            reg_sregs[sm.group(0)] += 1

        op_full = Counter()
        op_base = Counter()
        callees: list[str] = []
        f64_ops = Counter()
        tex_ops = Counter()
        surf_ops = Counter()
        warp_ops = Counter()
        atom_red_64_float = Counter()
        all_atom_red = Counter()
        inst_count = 0

        for stmt in stmts:
            if stmt.startswith("."):
                md = parse_mem_decl(stmt)
                if md:
                    mem_decls.append(md)
                    b = md["bytes"] or 0
                    if md["space"] == "shared":
                        if md["is_extern"]:
                            has_extern_shared_ref = True
                            if md["name"] not in extern_shared_refs_used:
                                extern_shared_refs_used.append(md["name"])
                        else:
                            static_shared_bytes += b
                    elif md["space"] == "local":
                        local_bytes += b
                    elif md["space"] == "const":
                        const_bytes += b
                continue

            inst = classify_instruction(stmt)
            if not inst:
                continue
            inst_count += 1
            full_op = inst["full_opcode"]
            base_op = inst["base_opcode"]
            op_full[full_op] += 1
            op_base[base_op] += 1
            mod_op_full[full_op] += 1
            mod_op_base[base_op] += 1

            if inst["call_target"]:
                callees.append(inst["call_target"])

            parts = full_op.split(".")
            if "f64" in parts:
                f64_ops[full_op] += 1
            if base_op in ("tex", "tld4", "txq"):
                tex_ops[full_op] += 1
            if base_op in ("suld", "sust", "suq", "sured"):
                surf_ops[full_op] += 1
            if base_op in ("shfl", "vote", "activemask", "match", "redux") or full_op.startswith("bar.warp"):
                warp_ops[full_op] += 1
            if base_op in ("atom", "red"):
                all_atom_red[full_op] += 1
                if any(t in parts for t in ("u64", "s64", "b64", "f32", "f64")):
                    atom_red_64_float[full_op] += 1

        # Also check if any .shared decl inside body is non-static
        shared_decls = [m for m in mem_decls if m["space"] == "shared"]
        local_decls = [m for m in mem_decls if m["space"] == "local"]
        const_decls = [m for m in mem_decls if m["space"] == "const"]

        info = {
            "kind": hdr["kind"],
            "name": hdr["name"],
            "visibility": hdr["visibility"],
            "hints": hdr["hints"],
            "instruction_count": inst_count,
            "static_shared_bytes": static_shared_bytes,
            "uses_extern_shared": has_extern_shared_ref,
            "extern_shared_symbols": extern_shared_refs_used,
            "shared_decls": shared_decls,
            "local_bytes": local_bytes,
            "local_decls": local_decls,
            "const_bytes": const_bytes,
            "const_decls": const_decls,
            "special_regs": dict(body_sregs),
            "callees": sorted(set(callees)),
            "f64_ops": dict(f64_ops),
            "tex_ops": dict(tex_ops),
            "surf_ops": dict(surf_ops),
            "warp_ops": dict(warp_ops),
            "atom_red_64_float_ops": dict(atom_red_64_float),
            "atom_red_all_ops": dict(all_atom_red),
            "op_base_counts": dict(op_base),
            "op_full_counts": dict(op_full),
        }
        if hdr["kind"] == "entry":
            entries.append(info)
        elif hdr["kind"] == "func":
            helpers.append(info)
        else:
            raise ValueError(f"Unrecognized PTX function kind {hdr['kind']!r}: {rf['header'][:120]!r}")

    return {
        "ptx_version": ptx_version,
        "target": target,
        "address_size": address_size,
        "module_mem_decls": module_mem,
        "extern_shared_symbols": extern_shared_syms,
        "extern_funcs": extern_funcs,
        "entry_count": len(entries),
        "func_count": len(helpers),
        "entries": entries,
        "funcs": helpers,
        "special_regs": dict(reg_sregs),
        "op_base_counts": dict(mod_op_base),
        "op_full_counts": dict(mod_op_full),
    }


def extract_kernel_names_only(ptx_text: str) -> tuple[set[str], set[str]]:
    clean = strip_ptx_comments(ptx_text)
    entries = set(re.findall(r"\.(?:visible\s+|weak\s+)?entry\s+([^\s(]+)", clean))
    funcs = set(
        re.findall(
            r"^(?:\.(?:visible|weak)\s+)*\.func\s+(?:\([^)]*\)\s*)?([^\s(]+)",
            clean,
            re.M,
        )
    )
    return entries, funcs


def compute_transitive_risks(modules: list[dict[str, Any]]) -> dict[str, Any]:
    """Aggregate global histograms and Apple Silicon cliff risks across all canonical modules."""
    global_op_base = Counter()
    global_op_full = Counter()
    global_sregs = Counter()
    ptx_versions = Counter()
    targets = Counter()

    f64_op_counts = Counter()
    f64_kernels: list[dict[str, Any]] = []
    f64_helpers: list[dict[str, Any]] = []

    shared_kernels: list[dict[str, Any]] = []
    shared_ge_32k: list[dict[str, Any]] = []
    extern_shared_kernels: list[dict[str, Any]] = []

    tex_kernels: list[dict[str, Any]] = []
    surf_kernels: list[dict[str, Any]] = []
    warp_kernels: list[dict[str, Any]] = []
    warp_op_counts = Counter()
    atom64_float_kernels: list[dict[str, Any]] = []
    atom64_float_op_counts = Counter()
    atom_all_op_counts = Counter()

    local_mem_kernels: list[dict[str, Any]] = []
    global_decls_summary: list[dict[str, Any]] = []

    for mod in modules:
        dll = mod["dll"]
        mod_file = mod["canonical_ptx_file"]
        pa = mod["analysis"]
        if pa["ptx_version"]:
            ptx_versions[pa["ptx_version"]] += 1
        if pa["target"]:
            targets[pa["target"]] += 1
        global_op_base.update(pa["op_base_counts"])
        global_op_full.update(pa["op_full_counts"])
        global_sregs.update(pa["special_regs"])

        for md in pa["module_mem_decls"]:
            if md["space"] in ("global", "const", "shared", "texref", "surfref"):
                global_decls_summary.append({"dll": dll, "module": mod_file, **md})

        # Build helper lookup within module for transitive call checks
        helper_map = {h["name"]: h for h in pa["funcs"]}

        def resolve_callees(start_callees: list[str]) -> set[str]:
            visited: set[str] = set()
            stack = list(start_callees)
            while stack:
                c = stack.pop()
                if c in visited:
                    continue
                visited.add(c)
                if c in helper_map:
                    stack.extend(helper_map[c]["callees"])
            return visited

        for h in pa["funcs"]:
            if h["f64_ops"]:
                f64_op_counts.update(h["f64_ops"])
                f64_helpers.append(
                    {"dll": dll, "module": mod_file, "func": h["name"], "ops": h["f64_ops"]}
                )
            if h["warp_ops"]:
                warp_op_counts.update(h["warp_ops"])
            if h["atom_red_64_float_ops"]:
                atom64_float_op_counts.update(h["atom_red_64_float_ops"])
            if h["atom_red_all_ops"]:
                atom_all_op_counts.update(h["atom_red_all_ops"])

        for e in pa["entries"]:
            trans_callees = resolve_callees(e["callees"])
            trans_f64: Counter[str] = Counter(e["f64_ops"])
            trans_warp: Counter[str] = Counter(e["warp_ops"])
            trans_atom64: Counter[str] = Counter(e["atom_red_64_float_ops"])
            for cname in trans_callees:
                ch = helper_map.get(cname)
                if ch:
                    trans_f64.update(ch["f64_ops"])
                    trans_warp.update(ch["warp_ops"])
                    trans_atom64.update(ch["atom_red_64_float_ops"])

            if e["f64_ops"]:
                f64_op_counts.update(e["f64_ops"])
            if trans_f64:
                f64_kernels.append(
                    {
                        "dll": dll,
                        "module": mod_file,
                        "kernel": e["name"],
                        "direct_ops": e["f64_ops"],
                        "transitive_ops": dict(trans_f64),
                        "via_helpers": sorted(
                            c for c in trans_callees if c in helper_map and helper_map[c]["f64_ops"]
                        ),
                    }
                )

            if e["static_shared_bytes"] > 0 or e["uses_extern_shared"]:
                rec = {
                    "dll": dll,
                    "module": mod_file,
                    "kernel": e["name"],
                    "static_shared_bytes": e["static_shared_bytes"],
                    "uses_extern_shared": e["uses_extern_shared"],
                    "extern_shared_symbols": e["extern_shared_symbols"],
                    "hints": e["hints"],
                    "shared_decls": e["shared_decls"],
                }
                shared_kernels.append(rec)
                if e["static_shared_bytes"] >= APPLE_M_MAX_THREADGROUP_BYTES:
                    shared_ge_32k.append(rec)
                if e["uses_extern_shared"]:
                    extern_shared_kernels.append(rec)

            if e["tex_ops"]:
                tex_kernels.append(
                    {"dll": dll, "module": mod_file, "kernel": e["name"], "ops": e["tex_ops"]}
                )
            if e["surf_ops"]:
                surf_kernels.append(
                    {"dll": dll, "module": mod_file, "kernel": e["name"], "ops": e["surf_ops"]}
                )

            if e["warp_ops"]:
                warp_op_counts.update(e["warp_ops"])
            if trans_warp:
                warp_kernels.append(
                    {
                        "dll": dll,
                        "module": mod_file,
                        "kernel": e["name"],
                        "direct_ops": e["warp_ops"],
                        "transitive_ops": dict(trans_warp),
                    }
                )

            if e["atom_red_64_float_ops"]:
                atom64_float_op_counts.update(e["atom_red_64_float_ops"])
            if e["atom_red_all_ops"]:
                atom_all_op_counts.update(e["atom_red_all_ops"])
            if trans_atom64:
                atom64_float_kernels.append(
                    {
                        "dll": dll,
                        "module": mod_file,
                        "kernel": e["name"],
                        "direct_ops": e["atom_red_64_float_ops"],
                        "transitive_ops": dict(trans_atom64),
                    }
                )

            if e["local_bytes"] > 0:
                local_mem_kernels.append(
                    {
                        "dll": dll,
                        "module": mod_file,
                        "kernel": e["name"],
                        "local_bytes": e["local_bytes"],
                    }
                )

    shared_kernels.sort(key=lambda r: (-r["static_shared_bytes"], r["dll"], r["kernel"]))
    local_mem_kernels.sort(key=lambda r: (-r["local_bytes"], r["dll"], r["kernel"]))

    return {
        "ptx_versions": dict(ptx_versions),
        "targets": dict(targets),
        "total_instructions": sum(global_op_base.values()),
        "opcode_base_histogram": dict(global_op_base.most_common()),
        "opcode_full_histogram": dict(global_op_full.most_common()),
        "special_registers": dict(global_sregs.most_common()),
        "global_mem_decls_count": len(global_decls_summary),
        "global_mem_decls": global_decls_summary,
        "local_mem_kernels_count": len(local_mem_kernels),
        "local_mem_kernels_top25": local_mem_kernels[:25],
        "cliff_risks": {
            "f64_double_precision": {
                "total_f64_instructions": sum(f64_op_counts.values()),
                "opcode_counts": dict(f64_op_counts.most_common()),
                "dlls_affected": sorted({k["dll"] for k in f64_kernels} | {h["dll"] for h in f64_helpers}),
                "helpers_using_f64": f64_helpers,
                "kernels_using_f64": f64_kernels,
            },
            "shared_memory_and_threadgroup_limit": {
                "apple_silicon_limit_bytes": APPLE_M_MAX_THREADGROUP_BYTES,
                "kernels_with_shared_or_extern_count": len(shared_kernels),
                "kernels_ge_32768_bytes": shared_ge_32k,
                "kernels_using_extern_shared_count": len(extern_shared_kernels),
                "kernels_using_extern_shared": extern_shared_kernels,
                "all_static_shared_kernels": [
                    k for k in shared_kernels if k["static_shared_bytes"] > 0
                ],
            },
            "texture_and_surface_ops": {
                "tex_instructions_total": sum(sum(k["ops"].values()) for k in tex_kernels),
                "surf_instructions_total": sum(sum(k["ops"].values()) for k in surf_kernels),
                "tex_kernels": tex_kernels,
                "surf_kernels": surf_kernels,
                "texref_surfref_decls": [
                    d for d in global_decls_summary if d["space"] in ("texref", "surfref", "samplerref")
                ],
            },
            "warp_intrinsics": {
                "total_warp_instructions": sum(warp_op_counts.values()),
                "opcode_counts": dict(warp_op_counts.most_common()),
                "dlls_affected": sorted({k["dll"] for k in warp_kernels}),
                "kernels_count": len(warp_kernels),
                "kernels": warp_kernels,
            },
            "atomics_64bit_and_float": {
                "all_atom_red_total": sum(atom_all_op_counts.values()),
                "all_atom_red_opcode_counts": dict(atom_all_op_counts.most_common()),
                "atom_red_64bit_or_float_total": sum(atom64_float_op_counts.values()),
                "opcode_counts": dict(atom64_float_op_counts.most_common()),
                "dlls_affected": sorted({k["dll"] for k in atom64_float_kernels}),
                "kernels_count": len(atom64_float_kernels),
                "kernels": atom64_float_kernels,
            },
        },
    }


def run_audit(
    app_dir: Path,
    ptx_out_dir: Path,
    json_out_path: Path,
    lz4_bin: str,
    include_vendor: bool = False,
) -> dict[str, Any]:
    app_dir = app_dir.expanduser().resolve()
    ptx_out_dir = ptx_out_dir.expanduser().resolve()
    json_out_path = json_out_path.expanduser().resolve()

    if not app_dir.is_dir():
        raise FileNotFoundError(f"ExtractedApp directory not found: {app_dir}")

    pe_files = sorted(
        p for p in app_dir.rglob("*") if p.is_file() and p.suffix.lower() in (".dll", ".exe")
    )

    dll_summaries: list[dict[str, Any]] = []
    canonical_modules: list[dict[str, Any]] = []
    vendor_fatbin_binaries: list[dict[str, Any]] = []
    zero_fatbin_confirmed: dict[str, Any] = {}
    gpu_runtime_pe_audit: dict[str, Any] = {}

    gpu_interesting_imports = (
        "gpu_info",
        "cudart",
        "nvcuda",
        "nvml",
        "nvinfer",
        "vulkan",
        "opengl",
        "dxgi",
        "d3d",
    )

    for p in pe_files:
        rel = str(p.relative_to(app_dir))
        is_vendor = p.name in VENDOR_THIRD_PARTY_DLLS
        decode_ptx = include_vendor or not is_vendor

        fatbins = extract_fatbins_from_binary(p, lz4_bin=lz4_bin, decode_ptx=decode_ptx)

        if p.name in (
            "SceneRenderer.dll",
            "rc_super_resolution.dll",
            "gpu_info.dll",
            "DeepFusion.dll",
        ) or fatbins:
            pe_info = parse_pe_imports_exports(p.read_bytes())
            filtered_imports = {
                dll: syms
                for dll, syms in pe_info.get("imports", {}).items()
                if any(k in dll.lower() for k in gpu_interesting_imports)
            }
            gpu_runtime_pe_audit[rel] = {
                "size_bytes": p.stat().st_size,
                "imports_gpu_related": filtered_imports,
                "exports_count": pe_info.get("exports_count", 0),
                "exports": pe_info.get("exports", []) if p.name == "gpu_info.dll" else [],
            }

        if p.name in ("SceneRenderer.dll", "rc_super_resolution.dll"):
            zero_fatbin_confirmed[rel] = {
                "size_bytes": p.stat().st_size,
                "fatbin_count": len(fatbins),
            }

        if not fatbins:
            continue

        if is_vendor and not include_vendor:
            kind_counts = Counter()
            arches = Counter()
            for fb in fatbins:
                for ent in fb["entries"]:
                    kind_counts[ent["kind_name"]] += 1
                    arches[ent["sm"]] += 1
            vendor_fatbin_binaries.append(
                {
                    "binary": rel,
                    "size_bytes": p.stat().st_size,
                    "fatbin_count": len(fatbins),
                    "entry_kinds": dict(kind_counts),
                    "architectures": dict(sorted(arches.items())),
                    "note": "Third-party NVIDIA TensorRT runtime; excluded from Bambu Scan PTX audit unless --include-vendor is passed",
                }
            )
            continue

        dll_stem = p.stem
        dll_ptx_dir = ptx_out_dir / dll_stem
        if dll_ptx_dir.exists():
            shutil.rmtree(dll_ptx_dir)
        dll_ptx_dir.mkdir(parents=True, exist_ok=True)

        raw_ptx_count = 0
        raw_cubin_count = 0
        sm_extra_diffs: list[dict[str, Any]] = []
        dll_entry_total = 0
        dll_func_total = 0
        dll_arches = Counter()
        dll_versions = Counter()

        for fb in fatbins:
            ptx_entries = [e for e in fb["entries"] if e["kind"] == 1]
            cubin_entries = [e for e in fb["entries"] if e["kind"] == 2]
            raw_ptx_count += len(ptx_entries)
            raw_cubin_count += len(cubin_entries)
            for e in fb["entries"]:
                dll_arches[e["sm"]] += 1

            if not ptx_entries:
                continue

            # Pick highest SM canonical PTX
            canonical = max(ptx_entries, key=lambda e: e["arch"])
            canon_entries_set, canon_funcs_set = extract_kernel_names_only(canonical["ptx_text"])

            for e in ptx_entries:
                if e is canonical:
                    continue
                e_entries, e_funcs = extract_kernel_names_only(e["ptx_text"])
                extra_e = sorted(e_entries - canon_entries_set)
                extra_f = sorted(e_funcs - canon_funcs_set)
                if extra_e or extra_f:
                    sm_extra_diffs.append(
                        {
                            "fatbin_index": fb["fatbin_index"],
                            "lower_sm": e["sm"],
                            "canonical_sm": canonical["sm"],
                            "extra_entries": extra_e,
                            "extra_funcs": extra_f,
                        }
                    )

            mod_filename = f"mod_{fb['fatbin_index']:04d}_sm{canonical['arch']}.ptx"
            mod_path = dll_ptx_dir / mod_filename
            mod_path.write_text(canonical["ptx_text"], encoding="utf-8")

            analysis = analyze_ptx_module(canonical["ptx_text"])
            dll_entry_total += analysis["entry_count"]
            dll_func_total += analysis["func_count"]
            if analysis["ptx_version"]:
                dll_versions[analysis["ptx_version"]] += 1

            canonical_modules.append(
                {
                    "dll": rel,
                    "dll_stem": dll_stem,
                    "fatbin_index": fb["fatbin_index"],
                    "fatbin_offset_hex": fb["offset_hex"],
                    "canonical_sm": canonical["sm"],
                    "canonical_ptx_file": str(mod_path),
                    "ptx_bytes": canonical["ptx_bytes"],
                    "sha256": hashlib.sha256(canonical["ptx_text"].encode("utf-8")).hexdigest(),
                    "sm_variants": [e["sm"] for e in ptx_entries],
                    "analysis": analysis,
                }
            )

        category = (
            "primary"
            if p.name in PRIMARY_DLLS
            else ("auxiliary" if p.name in AUXILIARY_DLLS else "other")
        )
        dll_summaries.append(
            {
                "dll": rel,
                "dll_stem": dll_stem,
                "category": category,
                "size_bytes": p.stat().st_size,
                "fatbin_count": len(fatbins),
                "raw_ptx_modules": raw_ptx_count,
                "raw_cubin_modules": raw_cubin_count,
                "canonical_ptx_modules": sum(
                    1 for m in canonical_modules if m["dll"] == rel
                ),
                "entry_count": dll_entry_total,
                "func_count": dll_func_total,
                "architectures": dict(sorted(dll_arches.items())),
                "ptx_versions": dict(sorted(dll_versions.items())),
                "lower_sm_extra_symbols": sm_extra_diffs,
                "extracted_dir": str(dll_ptx_dir),
            }
        )

    global_stats = compute_transitive_risks(canonical_modules)

    inventory = {
        "schema_version": 1,
        "app_dir": str(app_dir),
        "ptx_out_dir": str(ptx_out_dir),
        "total_pe_files_scanned": len(pe_files),
        "bambuscan_ptx_dll_count": len(dll_summaries),
        "totals": {
            "fatbins": sum(d["fatbin_count"] for d in dll_summaries),
            "raw_ptx_modules": sum(d["raw_ptx_modules"] for d in dll_summaries),
            "raw_cubin_modules": sum(d["raw_cubin_modules"] for d in dll_summaries),
            "canonical_ptx_modules": sum(d["canonical_ptx_modules"] for d in dll_summaries),
            "entry_kernels": sum(d["entry_count"] for d in dll_summaries),
            "helper_funcs": sum(d["func_count"] for d in dll_summaries),
            "lower_sm_extra_symbols_total": sum(
                len(d["lower_sm_extra_symbols"]) for d in dll_summaries
            ),
        },
        "zero_fatbin_confirmed": zero_fatbin_confirmed,
        "vendor_third_party_fatbins": vendor_fatbin_binaries,
        "gpu_runtime_pe_audit": gpu_runtime_pe_audit,
        "dll_summaries": dll_summaries,
        "global_ptx_analysis": global_stats,
        "canonical_modules": canonical_modules,
    }

    json_out_path.parent.mkdir(parents=True, exist_ok=True)
    json_out_path.write_text(json.dumps(inventory, indent=2), encoding="utf-8")
    return inventory


def main() -> int:
    default_base = Path.home() / "Library" / "Application Support" / "BambuScan"
    ap = argparse.ArgumentParser(
        description="Static PTX, Fatbin & Binary Audit for Bambu Scan Windows binaries."
    )
    ap.add_argument(
        "--app-dir",
        type=Path,
        default=default_base / "ExtractedApp",
        help="Path to ExtractedApp directory",
    )
    ap.add_argument(
        "--ptx-out",
        type=Path,
        default=default_base / "ExtractedPTX",
        help="Output directory for extracted canonical PTX modules",
    )
    ap.add_argument(
        "--json-out",
        type=Path,
        default=default_base / "Audit" / "ptx_inventory.json",
        help="Output path for JSON audit inventory",
    )
    ap.add_argument(
        "--lz4-bin",
        type=str,
        default="/opt/homebrew/bin/lz4",
        help="Path to lz4 binary (used if LZ4 frame format is encountered)",
    )
    ap.add_argument(
        "--include-vendor",
        action="store_true",
        help="Also extract third-party vendor binaries (e.g. nvinfer_10.dll)",
    )
    args = ap.parse_args()

    inv = run_audit(
        app_dir=args.app_dir,
        ptx_out_dir=args.ptx_out,
        json_out_path=args.json_out,
        lz4_bin=args.lz4_bin,
        include_vendor=args.include_vendor,
    )

    t = inv["totals"]
    print(f"Scanned {inv['total_pe_files_scanned']} PE binaries in {inv['app_dir']}")
    print(
        f"Bambu Scan PTX-bearing DLLs: {inv['bambuscan_ptx_dll_count']} | "
        f"Fatbins: {t['fatbins']} | Raw PTX: {t['raw_ptx_modules']} | "
        f"Raw cubins: {t['raw_cubin_modules']} | Canonical PTX: {t['canonical_ptx_modules']} | "
        f".entry kernels: {t['entry_kernels']} | .func helpers: {t['helper_funcs']}"
    )
    print(f"Lower-SM extra symbols missing in canonical SM: {t['lower_sm_extra_symbols_total']}")
    print("\nPer-DLL Summary:")
    for d in inv["dll_summaries"]:
        print(
            f"  {d['dll']:30s} [{d['category']:9s}] fb={d['fatbin_count']:2d} "
            f"raw_ptx={d['raw_ptx_modules']:2d} canon={d['canonical_ptx_modules']:2d} "
            f"entry={d['entry_count']:3d} func={d['func_count']:3d}"
        )
    print("\nZero-fatbin confirmed:")
    for k, v in inv["zero_fatbin_confirmed"].items():
        print(f"  {k}: fatbin_count={v['fatbin_count']}")
    print("\nVendor third-party fatbins:")
    for v in inv["vendor_third_party_fatbins"]:
        print(f"  {v['binary']}: fatbin_count={v['fatbin_count']}, kinds={v['entry_kinds']}")

    cr = inv["global_ptx_analysis"]["cliff_risks"]
    print("\nApple Silicon Cliff Risks:")
    print(f"  1) .f64 ops: {cr['f64_double_precision']['total_f64_instructions']} instrs across {len(cr['f64_double_precision']['kernels_using_f64'])} kernels / {len(cr['f64_double_precision']['helpers_using_f64'])} helpers")
    print(f"  2) Shared mem >= 32768 B: {len(cr['shared_memory_and_threadgroup_limit']['kernels_ge_32768_bytes'])}; extern .shared kernels: {cr['shared_memory_and_threadgroup_limit']['kernels_using_extern_shared_count']}")
    print(f"  3) Texture/Surface ops: tex={cr['texture_and_surface_ops']['tex_instructions_total']}, surf={cr['texture_and_surface_ops']['surf_instructions_total']}")
    print(f"  4) Warp intrinsics: {cr['warp_intrinsics']['total_warp_instructions']} instrs across {cr['warp_intrinsics']['kernels_count']} kernels")
    print(f"  5) 64-bit/float atomics: {cr['atomics_64bit_and_float']['atom_red_64bit_or_float_total']} (of {cr['atomics_64bit_and_float']['all_atom_red_total']} total atom/red)")
    print(f"\nInventory written to: {args.json_out}")
    print(f"Canonical PTX written to: {args.ptx_out}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
