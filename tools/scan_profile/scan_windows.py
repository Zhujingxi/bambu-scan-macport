# Adapted from Bambu-Scan-for-Mac v1.2.0 by TommyZihao and contributors.
# See packaging/S1_HELPER_NOTICE.txt.
"""Join Bambu Scan laser, tracking and Wine events on the host wall clock.

All times are Unix nanoseconds. The logs are in local time and normally have
millisecond precision. Compare with CLOCK_REALTIME, not a monotonic clock.
Functions do not print, persist or return raw log lines.
"""

from __future__ import annotations

from bisect import bisect_left, bisect_right
from collections import Counter
from dataclasses import dataclass, field
from datetime import datetime
from itertools import chain
import os
from pathlib import Path
import pwd
import re
import stat
from typing import Iterable, Optional


@dataclass
class Window:
    """First and last observed laser frames, with separate UI state boundaries.

    Missing counters are -1. A complete interval has a stop and aligned marker
    records. This does not establish that a project was saved.
    Codes are event totals, not inferred per-frame labels. Failed frames contain
    (laser timestamp, marker count) only when every failure can be accounted for.
    The last three counters describe observed rows even for incomplete scans.
    Only laser IDs with exactly one marker row enter the two marker counts.
    All three remain unknown without marker or failure rows in this interval.
    """
    start_ns: int
    end_ns: int
    frame_ns: list[int]
    complete: bool
    failures: int
    peak_points: int
    peak_markers: int
    started_ns: Optional[int] = None
    paused_ns: Optional[int] = None
    failure_codes: dict[int, int] = field(default_factory=dict)
    failed_frames: list[tuple[int, int]] = field(default_factory=list)
    matched_markers: int = -1
    zero_markers: int = -1
    observed_failures: int = -1


_MS = 1_000_000
_CLOCK = re.compile(r"\[(2[0-9]{3}-[0-9]{2}-[0-9]{2} [0-9]{2}:[0-9]{2}:[0-9]{2})\.([0-9]{3,9})\]")
_VALUE = r"([0-9]{1,15})(?=[,\s]|$)"
_FRAME = re.compile(r"\bframe id = " + _VALUE)
_SOURCE = re.compile(r"laser3d num\(src\) = " + _VALUE)
_MARKERS = re.compile(r"mark_stitch num = " + _VALUE)
_FAIL_CODE = re.compile(r"mark match fail, code =\s*(-?[0-9]{1,15})(?=[,\s]|$)")
# The plugin spells the second validity flag "vlaid".
_FAIL_FRAME = re.compile(
    r"sephiroth output rt marker pinjiefail frameid\s*([0-9]{1,15})\s+valid false"
    r"\s+data frameid\s*([0-9]{1,15})\s+vlaid false(?=[,\s]|$)"
)
_POINTS = re.compile(r" count=" + _VALUE)
_STATUS = re.compile(r"Scan status changed from ([0-9]{1,3}) to ([0-9]{1,3})\s*$")


def _segments(frames, starts, stops):
    """Group reconstructed frames, retaining ties and small worker reordering."""
    group = {}
    last = previous = None
    for ns, frame_id in frames:
        if group.get(frame_id) == ns:
            continue
        if group:
            resumed = bisect_right(starts, last) != bisect_right(starts, ns)
            paused = bisect_left(stops, last) != bisect_left(stops, ns)
            gap = ns - last
            reset = frame_id < previous and (previous - frame_id > 8 or gap > 100 * _MS)
            if resumed or paused or gap > 1000 * _MS or reset or frame_id in group:
                yield group
                group = {}
        group[frame_id] = ns
        previous, last = frame_id, ns
    if group:
        yield group


def parse_windows(wine: Iterable[str], laser: Iterable[str] = (),
                  match: Iterable[str] = ()) -> list[Window]:
    """Return intervals oldest first. Inputs can be separate or interleaved.

    wine.log supplies status and point counts. The reconstruction and matching
    plugin logs supply the actual frames and markers. Never synthesize frames
    from point updates, missing frame IDs or a nominal scan rate.
    """
    frames, markers, failures, failed_ids = [], [], [], []
    points, starts, stops = [], [], []
    second = None
    epoch = 0
    for line in chain(wine, laser, match):
        if len(line) > 4096:
            continue
        if "laser3d num(src)" in line:
            if not _SOURCE.search(line):
                continue
            frame = _FRAME.search(line)
            if not frame:
                continue
            kind = "laser"
        elif "mark_stitch num" in line:
            marker, frame = _MARKERS.search(line), _FRAME.search(line)
            if not marker or not frame:
                continue
            kind = "marker"
        elif "mark match fail, code =" in line:
            kind = "failed"
        elif "sephiroth output rt marker pinjiefail" in line:
            kind = "failed_id"
        elif "SlotUpdateScanPointCount:" in line:
            count = _POINTS.search(line)
            if not count:
                continue
            kind = "points"
        elif "Scan status changed from " in line:
            transition = _STATUS.search(line)
            if not transition:
                continue
            kind = "status"
        else:
            continue
        stamp = _CLOCK.search(line)
        if not stamp:
            continue
        # Convert only once per local second. Keep the fractional part out of
        # floating point so equal source timestamps stay exactly equal.
        if stamp[1] != second:
            try:
                epoch = int(datetime.fromisoformat(stamp[1]).timestamp()) * 1_000_000_000
            except (ValueError, OverflowError, OSError):
                continue
            second = stamp[1]
        ns = epoch + int(stamp[2].ljust(9, "0"))
        if kind == "laser":
            frames.append((ns, int(frame[1])))
        elif kind == "marker":
            markers.append((ns, int(frame[1]), int(marker[1])))
        elif kind == "failed":
            code = _FAIL_CODE.search(line)
            failures.append((ns, int(code[1]) if code else None))
        elif kind == "failed_id":
            record = _FAIL_FRAME.search(line)
            # Reject a contradictory or malformed record for the whole interval.
            failed_ids.append((ns, int(record[1]) if record and record[1] == record[2] else -1))
        elif kind == "points":
            points.append((ns, int(count[1])))
        else:
            before, after = int(transition[1]), int(transition[2])
            if before != 7 and after == 7:
                starts.append(ns)
            if before == 7 and after != 7:
                stops.append(ns)

    failures.sort(key=lambda row: row[0])
    for items in (frames, markers, failed_ids, points, starts, stops):
        items.sort()
    groups = list(_segments(frames, starts, stops))
    result = []
    boundary = 0
    for i, group in enumerate(groups):
        times = list(group.values())
        first, last = times[0], times[-1]
        prior = result[-1].end_ns if result else -1
        following = next(iter(groups[i + 1].values())) if i + 1 < len(groups) else None
        s = bisect_right(starts, first)
        p = bisect_left(stops, last)
        started = starts[s - 1] if s and starts[s - 1] > prior else None
        if started is not None and p and started < stops[p - 1] < first:
            started = None
        paused = stops[p] if p < len(stops) and stops[p] <= last + 5000 * _MS else None
        if paused is not None and ((following is not None and paused >= following) or
                                   (s < len(starts) and starts[s] <= paused)):
            paused = None

        # Limit delayed results to this interval. Never count an adjacent scan's
        # frame with a reused ID or its point-count reset a second time.
        lower = max(boundary, started or 0)
        upper = last + 1100 * _MS
        if following is not None:
            # With no UI event between two sequences, assign an event to the
            # nearer frame range instead of double-counting overlapping tails.
            if s < len(starts) and starts[s] <= following:
                boundary = starts[s]
            elif paused is not None:
                boundary = paused + 1
            else:
                boundary = (last + following) // 2 + 1
            upper = min(upper, boundary - 1)
        if s < len(starts):
            upper = min(upper, starts[s] - 1)
        lo = max(first - 75 * _MS, lower)
        hi = min(last + 600 * _MS, upper)
        seen = {}
        peak_markers = -1
        duplicates = set()
        first_marker = bisect_left(markers, (lo,))
        after_markers = bisect_left(markers, (hi + 1,))
        for j in range(first_marker, after_markers):
            _, frame_id, value = markers[j]
            if frame_id in group:
                if frame_id in seen:
                    duplicates.add(frame_id)
                seen[frame_id] = value
                peak_markers = max(peak_markers, value)
        # An ambiguous ID contributes neither a match nor a zero. Preserve the
        # historical peak over all marker rows for laser IDs in this segment.
        for frame_id in duplicates:
            del seen[frame_id]
        first_error = bisect_left(failures, (lo,))
        after_errors = bisect_left(failures, (hi + 1,))
        missed = after_errors - first_error
        codes = Counter(failures[j][1] for j in range(first_error, after_errors)
                        if failures[j][1] is not None)
        observed = first_marker < after_markers or missed > 0
        aligned = len(seen) == len(group) and missed <= len(group)
        failed_frames = []
        if aligned and missed and sum(codes.values()) == missed:
            # Worker messages are interleaved. Join only by unique IDs inside
            # this segment, never by line adjacency or the closest timestamp.
            ids = {failed_ids[j][1] for j in range(bisect_left(failed_ids, (lo,)),
                                                    bisect_left(failed_ids, (hi + 1,)))}
            if len(ids) == missed and ids.issubset(group):
                failed_frames = [(ns, seen[key]) for key, ns in group.items() if key in ids]
        peak = -1
        begin = bisect_left(points, (max(first - 1200 * _MS, lower),))
        for j in range(begin, bisect_left(points, (upper + 1,))):
            ns, value = points[j]
            if value == 0 or ns >= first - 100 * _MS:
                peak = max(peak, value)
        result.append(Window(first, last, times, paused is not None and aligned,
                             missed if aligned else -1, peak, peak_markers, started, paused,
                             dict(codes), failed_frames,
                             matched_markers=len(seen) if observed else -1,
                             zero_markers=sum(value == 0 for value in seen.values()) if observed else -1,
                             observed_failures=missed if observed else -1))
    return result


def _lines(path: Path, mib: int):
    """Take a bounded snapshot, skipping incomplete boundary lines and links."""
    try:
        if path.resolve() != path:
            return
        fd = os.open(path, os.O_RDONLY | os.O_NONBLOCK | os.O_NOFOLLOW)
        with os.fdopen(fd, "rb") as stream:
            info = os.fstat(fd)
            if not stat.S_ISREG(info.st_mode):
                return
            end = info.st_size
            start = max(0, end - (mib << 20))
            stream.seek(max(0, start - 1))
            partial = bool(start and stream.read(1) != b"\n")
            left = end - start
            while left:
                raw = stream.readline(min(4097, left))
                if not raw:
                    break
                left -= len(raw)
                complete_line = raw.endswith(b"\n")
                if complete_line and not partial and len(raw) <= 4096:
                    yield raw.decode("utf-8", errors="replace")
                partial = not complete_line
    except (OSError, RuntimeError):
        return


def read_windows(base: Path) -> list[Window]:
    """Read the newest session with laser records under BambuScan's support directory."""
    root = Path(base).expanduser().resolve()
    logs = (root / "WinePrefix/drive_c/users" / pwd.getpwuid(os.getuid()).pw_name /
            "AppData/Local/BambuScan/Log")
    try:
        if logs.resolve() != logs:
            return []
        names = sorted((p.name for p in logs.iterdir() if re.fullmatch(r"[0-9]{8}_[0-9]{6}", p.name)),
                       reverse=True)
    except (OSError, RuntimeError):
        return []
    for name in names[:32]:
        folder = logs / name
        laser = folder / "plugin_identify_reconstruct.log"
        if folder.is_symlink() or laser.is_symlink() or not laser.is_file():
            continue
        try:
            size = laser.stat().st_size
        except OSError:
            continue
        if not size:
            continue
        windows = parse_windows(_lines(root / "Logs/wine.log", 12), _lines(laser, 24),
                                _lines(folder / "plugin_match.log", 32))
        if windows:
            if size > 24 << 20 and windows[0].started_ns is None:
                windows[0].complete = False
            return windows
    return []
