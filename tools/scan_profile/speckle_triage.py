"""Summarize a single infrared reproduction using two logs from the same run.

Based on TommyZihao's Bambu-Scan-for-Mac v1.2.0 infrared test report.
See packaging/S1_HELPER_NOTICE.txt. Only numeric observations leave the parser.
"""
import argparse
from datetime import datetime
from pathlib import Path
import re

if __package__:
    from .scan_windows import _CLOCK, _lines
else:
    from scan_windows import _CLOCK, _lines


_SUCCESS = re.compile(
    r"\[plugin_match_speckle\].*?save frame data with main thread, match result=true,"
    r"\s*color_image_frame_id:\s*-?[0-9]{1,15},\s*alg_success_frame_index:\s*([0-9]{1,15}),"
    r"\s*save_color_image_index:\s*-?[0-9]{1,15}\s*$"
)
_FAULT = re.compile(r"^(?:wine:\s*)?Unhandled (?:exception|page fault)\b", re.I)
_TOP = re.compile(
    r"^=>\s*0\s+0x[0-9a-f]+\s+.*?\bin stitch_glide(?:\.dll)?\s+\(\+0x([0-9a-f]{1,8})\)",
    re.I,
)


def matches(lines):
    count, latest = 0, None
    for line in lines:
        event = _SUCCESS.search(line)
        if not event:
            continue
        stamp = _CLOCK.search(line, 0, event.start())
        if not stamp:
            continue
        try:
            datetime.fromisoformat(stamp[1])
        except ValueError:
            continue
        count += 1
        latest = int(event[1])
    return count, latest


def fault(lines):
    """Read only the first frame of the last unhandled exception's backtrace."""
    seen = want_trace = want_frame = False
    offset = None
    for line in lines:
        line = line.strip()
        if _FAULT.match(line):
            seen = want_trace = True
            want_frame = False
            offset = None
        elif want_trace and line == "Backtrace:":
            want_trace = False
            want_frame = True
        elif want_frame and line:
            frame = _TOP.match(line)
            offset = int(frame[1], 16) if frame else None
            want_frame = False
    return seen, offset


def log_path(value):
    path = Path(value).expanduser().absolute()
    if path != path.resolve() or not path.is_file():
        raise argparse.ArgumentTypeError("Choose a regular log file using its physical path.")
    return path


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--wine-log", required=True, type=log_path)
    parser.add_argument("--speckle-log", required=True, type=log_path)
    args = parser.parse_args()
    count, latest = matches(_lines(args.speckle_log, 4))
    seen, offset = fault(_lines(args.wine_log, 12))
    print("Successful infrared match records in log tail:", count)
    print("Last algorithm index:", latest if latest is not None else "unknown")
    print("Unhandled exception in Wine log tail:", "seen" if seen else "unconfirmed")
    print("stitch_glide.dll fault offset:", hex(offset) if offset is not None else "unknown")


if __name__ == "__main__":
    main()
