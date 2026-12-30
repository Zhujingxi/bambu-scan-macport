# Adapted from Bambu-Scan-for-Mac v1.2.0 by TommyZihao and contributors.
# See packaging/S1_HELPER_NOTICE.txt.
"""Read numeric bridge samples and align them to local laser log timestamps."""
from array import array
from bisect import bisect_right
from collections import Counter
import csv
from dataclasses import dataclass, fields
from itertools import accumulate
import math
import os
import stat
from statistics import median
import struct

RECORD = struct.Struct("<QQQII")
START, LAUNCH, DEVICE_COPY, COPY, ROWS, NARROW, LOCK, BATCH_WAIT, FULL, END = range(100, 110)
STREAM, DEVICE, EVENT, ELAPSED, QUERY, BATCH = 32, 33, 43, 44, 45, 50
WAITS = (STREAM, DEVICE, EVENT, BATCH_WAIT)
LIMIT = 128 << 20
MS = 1_000_000


def records(path, *, allow_full=False):
    """Take a size-bounded snapshot. Live files can have a partial final record."""
    if path != path.resolve():
        raise ValueError("Trace path contains a link")
    fd = os.open(path, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK)
    with os.fdopen(fd, "rb") as f:
        meta = os.fstat(fd)
        if (not stat.S_ISREG(meta.st_mode) or meta.st_uid != os.geteuid() or
                meta.st_mode & 0o077 or meta.st_size > LIMIT):
            raise ValueError("Expected a private trace from this user")
        left = meta.st_size // RECORD.size * RECORD.size
        previous = 0
        if left < RECORD.size:
            raise ValueError("Empty trace")
        while left:
            n = min(left, RECORD.size * 8192)
            block = f.read(n)
            if len(block) != n:
                raise ValueError("Trace changed during read")
            left -= n
            for row in RECORD.iter_unpack(block):
                end, duration, units, kind, error = row
                if not previous and (kind, units) != (START, 1):
                    raise ValueError("Missing trace header or unsupported version")
                if end <= 0 or end < previous or duration > end:
                    raise ValueError("Invalid timing or system clock change")
                if kind == FULL and not allow_full:
                    raise ValueError("128 MiB trace limit reached. Use a shorter session.")
                previous = end
                yield row


@dataclass
class Bucket:
    offset_ns: int = 0
    frame_count: int = 0
    window_ns: int = 0
    failed_frames: int = -1
    failed_without_markers: int = -1
    launches: int = 0
    batches: int = 0
    batch_ops: int = 0
    wait_batches: int = 0
    stream_syncs: int = 0
    device_syncs: int = 0
    event_syncs: int = 0
    cpu_copies: int = 0
    cpu_bytes: int = 0
    queued_copies: int = 0
    queued_bytes: int = 0
    rows_calls: int = 0
    narrow_calls: int = 0
    narrow_bytes: int = 0
    wait_ns: int = 0
    batch_wait_ns: int = 0
    stream_wait_ns: int = 0
    device_wait_ns: int = 0
    event_wait_ns: int = 0
    async_submit_ns: int = 0
    other_ipc_ns: int = 0
    cpu_copy_ns: int = 0
    narrow_ns: int = 0
    lock_ge_1us_ns: int = 0
    nonzero_status: int = 0

    def count(self, kind, units, status):
        self.nonzero_status += bool(status)
        if kind == LAUNCH:
            self.launches += 1
        elif kind in (BATCH, BATCH_WAIT):
            self.batches += 1
            self.batch_ops += units
            self.wait_batches += kind == BATCH_WAIT
        elif kind == STREAM:
            self.stream_syncs += 1
        elif kind == DEVICE:
            self.device_syncs += 1
        elif kind == EVENT:
            self.event_syncs += 1
        elif kind == DEVICE_COPY:
            self.queued_copies += 1
            self.queued_bytes += units
        elif kind in (COPY, ROWS, NARROW):
            self.cpu_copies += 1
            self.cpu_bytes += units
            self.rows_calls += kind in (ROWS, NARROW)
            if kind == NARROW:
                self.narrow_calls += 1
                self.narrow_bytes += units

    def add_duration(self, kind, ns):
        if kind in WAITS:
            self.wait_ns += ns
            if kind == BATCH_WAIT:
                self.batch_wait_ns += ns
            elif kind == STREAM:
                self.stream_wait_ns += ns
            elif kind == DEVICE:
                self.device_wait_ns += ns
            else:
                self.event_wait_ns += ns
        elif kind == BATCH:
            self.async_submit_ns += ns
        elif kind == LOCK:
            self.lock_ge_1us_ns += ns
        elif kind in (COPY, ROWS, NARROW):
            self.cpu_copy_ns += ns
            if kind == NARROW:
                self.narrow_ns += ns
        elif kind < START:
            self.other_ipc_ns += ns


LOCK_ORIGINS = (
    "Unclassified", "Initialization", "Kernel launch", "Memory copy", "Stream sync",
    "Device sync", "Allocation or release", "Memory query", "Memory fill", "Event", "Other",
)


class Intervals:
    """Merge by nondecreasing completion, including nested and overlapping waits."""
    def __init__(self):
        self.edges = array("Q")

    def add(self, start, end):
        if start >= end:
            return
        while self.edges and start <= self.edges[-1]:
            self.edges.pop()
            start = min(start, self.edges.pop())
        self.edges.extend((start, end))

    def duration(self):
        return sum(self.edges[i+1] - self.edges[i] for i in range(0, len(self.edges), 2))

    def intersection(self, other):
        a, b = self.edges, other.edges
        i = j = ns = 0
        while i < len(a) and j < len(b):
            ns += max(0, min(a[i+1], b[j+1]) - max(a[i], b[j]))
            if a[i+1] <= b[j+1]:
                i += 2
            else:
                j += 2
        return ns


class Timeline:
    """Bin by nearest *observed* timestamp, never invent a frame identity."""
    def __init__(self, window):
        counts = Counter(window.frame_ns)
        times = sorted(counts)
        if not times:
            raise ValueError("No laser frames")
        self.window = window
        gaps = [b-a for a, b in zip(times, times[1:])]
        # Half an observed interval at either edge, bounded by actual UI transitions.
        half = max(1, int(median(gaps) / 2)) if gaps else MS // 2
        left, right = times[0] - half, times[-1] + half
        if window.started_ns is not None:
            left = max(left, min(times[0], window.started_ns))
        if window.paused_ns is not None:
            right = min(right, max(times[-1]+1, window.paused_ns))
        self.edges = [left] + [(a+b+1)//2 for a, b in zip(times, times[1:])] + [right]
        self.bins = [Bucket(t-times[0], counts[t], self.edges[i+1]-self.edges[i])
                     for i, t in enumerate(times)]
        if len(window.failed_frames) == window.failures:
            missed = Counter(t for t, _ in window.failed_frames)
            zero = Counter(t for t, number in window.failed_frames if number == 0)
            for t, b in zip(times, self.bins):
                b.failed_frames = missed[t]
                b.failed_without_markers = zero[t]
        self.gaps = gaps
        self.seen = 0
        self.first = self.last = None
        self.pending = False
        self.truncated = False
        self.sources = 0
        self.covers_window = False
        self.calls = {kind: array("Q") for kind in (*WAITS, LOCK)}
        self.lock_ns = self.overlap_ns = 0
        self.origin_ns = Counter()

    def add(self, row):
        end, _, _, kind, _ = row
        if kind == START:
            self.first = min(self.first or end, end)
        self.last = max(self.last or end, end)
        if kind not in (START, END):
            self._add_call(row)

    def _add_call(self, row, locks=None, sync=None):
        end, duration, units, kind, status = row
        left, right = self.edges[0], self.edges[-1]
        if end < left or end-duration >= right:
            return
        self.seen += 1
        # Attribute one count to the completion. Divide time, never counts,
        # for operations spanning several frame windows.
        if left <= end < right:
            self.bins[bisect_right(self.edges, end)-1].count(kind, units, status)
            # Percentiles describe whole calls, never a piece split over bins.
            if kind in self.calls and end - duration >= left:
                self.calls[kind].append(duration)
        start, stop = max(left, end-duration), min(end, right)
        if start < stop:
            if kind == LOCK and locks is not None:
                locks.add(start, stop)
                origin = LOCK_ORIGINS[min(units, len(LOCK_ORIGINS)-1)]
                self.origin_ns[origin] += stop-start
            elif kind in WAITS and sync is not None:
                sync.add(start, stop)
            i = bisect_right(self.edges, start)-1
            while start < stop:
                boundary = min(stop, self.edges[i+1])
                self.bins[i].add_duration(kind, boundary-start)
                i += 1
                start = boundary

    def ingest(self, paths):
        ingest_timelines([self], paths)

    def total(self, field):
        return sum(getattr(b, field) for b in self.bins)

    def export(self, path):
        # Only numeric offsets relative to the first frame. Do not export epoch time.
        with path.open("x", newline="") as f:
            writer = csv.writer(f, lineterminator="\n")
            names = [entry.name for entry in fields(Bucket)]
            writer.writerow(names)
            for b in self.bins:
                writer.writerow([getattr(b, key) for key in names])


def ingest_timelines(timelines, paths):
    """Stream each process once, routing calls by the full span of each timeline."""
    ordered = sorted(timelines, key=lambda data: data.edges[0])
    if not ordered:
        return
    lefts = [data.edges[0] for data in ordered]
    # Right edges need not be sorted when one scan contains another.
    rights = list(accumulate((data.edges[-1] for data in ordered), max))
    for path in paths:
        targets = [(data, Intervals(), Intervals()) for data in ordered]
        rows = records(path, allow_full=True)
        last = next(rows)  # records validates the mandatory START header.
        begin = last[0]
        truncated = False
        for row in rows:
            end, duration, _, kind, _ = row
            if kind == FULL:
                truncated = True
                break
            last = row
            if kind in (START, END):
                continue
            if len(targets) == 1:
                data, locks, sync = targets[0]
                data._add_call(row, locks, sync)
                continue
            # Count completions at the left edge, exclude starts at the right.
            # Later completions can still span earlier windows.
            stop = bisect_right(lefts, end)
            start = bisect_right(rights, end-duration, 0, stop)
            for i in range(start, stop):
                data, locks, sync = targets[i]
                data._add_call(row, locks, sync)

        # A splash process and a later scan cannot jointly cover a window.
        # Compare lock and sync intervals only within their own process.
        for data, locks, sync in targets:
            data.first = min(data.first or begin, begin)
            data.last = max(data.last or last[0], last[0])
            if truncated:
                data.truncated = data.pending = True
            data.lock_ns += locks.duration()
            data.overlap_ns += locks.intersection(sync)
            if begin > data.edges[-1] or last[0] < data.edges[0]:
                continue
            data.sources += 1
            if last[3] != END:
                data.pending = True
            if begin <= data.window.start_ns and last[0] >= data.window.end_ns:
                data.covers_window = True


def p95(values):
    return sorted(values)[math.ceil(len(values)*.95)-1] if values else 0


def clusters(window):
    """Group confirmed failed frame IDs by time proximity, not causation."""
    result = []
    for t, markers in sorted(window.failed_frames):
        offset = t-window.start_ns
        if not result or offset-result[-1][1] > 100*MS:
            result.append([offset, offset, 0, 0])
        group = result[-1]
        group[1] = offset
        group[2] += 1
        group[3] += markers == 0
    return sorted(result, key=lambda row: -row[2])


def marker_coverage(window):
    if window.matched_markers < 0:
        return "Marker records are unavailable."
    count = len(window.frame_ns)
    text = (f"{window.matched_markers:,}/{count:,} frames have a unique marker record. "
            f"{window.zero_markers:,} of those frames have zero markers.")
    missing = count - window.matched_markers
    if missing:
        unit = "frame" if missing == 1 else "frames"
        text += f" Missing or duplicate marker records affect {missing:,} {unit}."
    return text


def frame_rate(window):
    seconds = (window.end_ns - window.start_ns) / 1e9
    return f"{(len(window.frame_ns) - 1) / seconds:.2f}" if seconds else "—"


def report(data, with_trace=True):
    window = data.window
    n = len(window.frame_ns)
    seconds = (window.end_ns - window.start_ns) / 1e9

    def value(number):
        return f"{number:,}" if number >= 0 else "unknown"

    lines = [
        f"Laser frames {n:,} over {seconds:.3f} seconds at {frame_rate(window)} frames/s.",
        f"Peak markers {value(window.peak_markers)}, matching failures {value(window.failures)}, "
        f"peak points {value(window.peak_points)}.",
        f"Unique timestamps {len(data.bins):,}, P95 gap {p95(data.gaps)/MS:.2f} ms.",
        marker_coverage(window),
    ]
    if not window.complete:
        if window.paused_ns is None:
            lines.append("The log has no pause or stop for this interval.")
        else:
            lines.append("The scan paused or ended with incomplete logs.")
        if window.failures < 0 and window.observed_failures >= 0:
            lines.append(f"The available logs contain {window.observed_failures:,} matching failure messages.")
    if window.failure_codes:
        lines.append("Failure events by code")
        lines.extend(f"- Code {code} × {count:,}"
                     for code, count in sorted(window.failure_codes.items()))
    if window.failed_frames:
        zero = sum(v == 0 for _, v in window.failed_frames)
        lines.append(f"Frame IDs confirm {len(window.failed_frames):,} failures, {zero:,} with zero markers.")
        lines.append("Up to four largest groups of failed frames with gaps of 100 ms or less")
        for start, end, count, without in clusters(window)[:4]:
            lines.append(f"- {start/1e9:.2f}–{end/1e9:.2f} s had {count} failures, {without} with zero markers.")
    if not with_trace:
        lines.append("Log-only analysis. Bridge timing is unavailable.")
        return "\n".join(lines)
    if data.sources > 1:
        lines.append(f"Totals include {data.sources} process traces whose timings may overlap.")
    if data.truncated:
        lines.append("The trace reached its size limit. Later samples are missing.")
    if not data.covers_window:
        lines.append("The trace covers only part of the scan.")
    if data.pending and not data.truncated:
        lines.append("The trace is incomplete. The last samples may still be buffered.")
    if not data.seen:
        return "\n".join(lines + ["No bridge calls overlap the scan."])

    total = data.total
    lines.extend([
        f"{total('launches'):,} kernel launches and {total('batches'):,} batches, "
        f"including {total('wait_batches'):,} blocking batches.",
        f"Separate sync requests included {total('stream_syncs'):,} stream, "
        f"{total('device_syncs'):,} device and {total('event_syncs'):,} event calls.",
        f"{total('cpu_copies'):,} CPU copies moved {total('cpu_bytes')/(1<<20):.2f} MiB, "
        f"including {total('rows_calls'):,} 2D copies with {total('narrow_calls'):,} narrow contiguous copies.",
        f"{total('queued_copies'):,} queued device copies totaled {total('queued_bytes')/(1<<20):.2f} MiB.",
        "",
        "| Host operation | Total ms | Mean ms per frame | P95 ms per window |",
        "| --- | ---: | ---: | ---: |",
    ])
    for key, label in (
        ("wait_ns", "All sync round trips"), ("device_wait_ns", "Device sync"),
        ("batch_wait_ns", "Blocking batch"), ("stream_wait_ns", "Stream sync"),
        ("event_wait_ns", "Event sync"), ("async_submit_ns", "Async batch submission"),
        ("other_ipc_ns", "Other IPC"), ("cpu_copy_ns", "CPU copy"),
        ("narrow_ns", "Narrow contiguous copy"), ("lock_ge_1us_ns", "Lock acquisition ≥ 1 µs"),
    ):
        values = [getattr(b, key)/MS for b in data.bins]
        lines.append(f"| {label} | {sum(values):.3f} | {sum(values)/n:.4f} | {p95(values):.4f} |")
    if any(data.calls.values()):
        lines.extend(["", "Call statistics include only calls that began and ended inside the interval.",
                      "", "| Call | Count | P95 ms | Max ms |", "| --- | ---: | ---: | ---: |"])
        for kind, name in ((DEVICE, "Device sync"), (BATCH_WAIT, "Blocking batch"),
                           (STREAM, "Stream sync"), (EVENT, "Event sync"), (LOCK, "Lock acquisition ≥ 1 µs")):
            values = data.calls[kind]
            if values:
                lines.append(f"| {name} | {len(values):,} | {p95(values)/MS:.3f} | {max(values)/MS:.3f} |")
    lines += ["", "Frames with the same timestamp share a window. Calls can cross windows. "
              "Host sync times include scheduling and IPC. Operations and threads may overlap."]
    if data.lock_ns:
        lines += ["", f"After merging overlapping lock waits per process, waits totaled {data.lock_ns/1e9:.3f} s. "
                  f"Sync round trips overlapped {data.overlap_ns/1e9:.3f} s "
                  f"({100*data.overlap_ns/data.lock_ns:.2f}%) of that time."]
        if any(name != LOCK_ORIGINS[0] for name in data.origin_ns):
            lines.append("Lock wait by caller, including overlaps between threads")
            lines.extend(f"- {name} {ns/MS:.3f} ms" for name, ns in data.origin_ns.most_common())
    if total("nonzero_status"):
        lines.append(f"{total('nonzero_status')} calls returned nonzero status, including pending events.")
    return "\n".join(lines)


def timeline_html(data, label=""):
    """Standalone interactive chart with relative times and aggregate numbers."""
    from html import escape

    window = data.window
    n = len(window.frame_ns)
    elapsed = (window.end_ns - window.start_ns) / 1e9
    rate = frame_rate(window)
    aligned = len(window.failed_frames) == window.failures
    step = max(1, math.ceil((elapsed + 0.001) / 60))
    totals, misses, zeros = Counter(), Counter(), Counter()
    device, batch = Counter(), Counter()
    for bucket in data.bins:
        pos = bucket.offset_ns // (step * 1_000_000_000)
        totals[pos] += bucket.frame_count
        device[pos] += bucket.device_wait_ns
        batch[pos] += bucket.batch_wait_ns
        if aligned:
            misses[pos] += bucket.failed_frames
            zeros[pos] += bucket.failed_without_markers
    ceiling = max(totals.values())
    bars = []
    for i in range(max(totals) + 1):
        description = f"{step*i}–{min(elapsed, step*(i+1)):g} s · {totals[i]} input frames"
        if aligned:
            description += f" · {misses[i]} failed · {zeros[i]} failed with zero markers"
        if data.seen:
            description += f" · Device sync {device[i]/MS:.1f} ms · Blocking batch {batch[i]/MS:.1f} ms"
        height = 100 * totals[i] / ceiling
        failures = 100 * misses[i] / ceiling
        tick = str(i*step) if i % max(1, math.ceil(len(totals)/9)) == 0 else ""
        bars.append(f'<button aria-label="{description}"><span style="height:{height:.4f}%"></span>'
                    f'<b style="height:{failures:.4f}%"></b><small>{tick}</small></button>')
    groups = "".join(f"<tr><td>{a/1e9:.2f} – {b/1e9:.2f} s</td><td>{count}</td>"
                     f"<td>{zero}</td></tr>" for a, b, count, zero in clusters(window)[:6])
    rows = ('<h2>Largest groups of failed frames</h2><table><thead><tr><th>Time from first frame</th>'
            f'<th>Failures</th><th>With zero markers</th></tr></thead><tbody>{groups}</tbody></table>'
            '<p>Each group contains failures up to 100 ms apart. Up to six groups are shown.</p>'
            if groups else "")
    if aligned:
        summary = f"Confirmed matching failures {window.failures:,}, including {sum(zeros.values()):,} with zero markers."
        legend = "Bar height shows input frames. Orange marks matching failures."
    else:
        summary = marker_coverage(window)
        legend = "Bars show laser input only. Failure counts by frame are unavailable."
    if data.seen:
        legend += " Select a bar for cumulative host sync times."
    peak = f"{window.peak_points:,}" if window.peak_points >= 0 else "—"
    heading = "Paused or stopped" if window.paused_ns is not None else "No pause recorded"
    title = escape(f"{label} · Scan timeline" if label else "Scan timeline")
    explanation = escape(report(data, with_trace=bool(data.first)))
    return f"""<!doctype html>\n<html lang="en">\n<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<meta http-equiv="Content-Security-Policy" content="default-src 'none'; style-src 'unsafe-inline'; script-src 'unsafe-inline'">
<title>{title}</title>""" + """\n<style>
*{box-sizing:border-box}body{background:#f0f5f5;color:#142f35;font:16px/1.65 Inter,-apple-system,sans-serif;margin:0}
main{max-width:940px;margin:auto;padding:5vw 4vw}header{font-weight:650;color:#087e73}
h1{font-size:clamp(26px,4vw,40px);margin:8px 0}h2{font-size:19px}article,section{background:white;border-radius:16px;padding:22px;margin:18px 0}
section{display:grid;grid-template-columns:repeat(4,1fr);gap:18px}section strong{font-size:clamp(21px,3vw,30px);display:block}
p,small,section,th{color:#47636a}section strong,output{color:#143e43}.chart{display:flex;gap:3px;height:166px;margin:32px 0;border-bottom:1px solid #94acae}
button{flex:1;min-width:0;position:relative;border:0;padding:0;cursor:crosshair;background:#f3f7f7}
button:hover,button:focus{background:#cfebea;outline:2px solid #1e4449}span,b{width:100%;position:absolute;bottom:0;left:0;background:#17998e;border-radius:3px 3px 0 0}
b{background:#db552f}small{position:absolute;top:100%;left:0}table{width:100%;text-align:right;border-collapse:collapse}
td,th{border-bottom:1px solid #e3ecec;padding:8px 0;font-variant-numeric:tabular-nums}td:first-child,th:first-child{text-align:left}
output{font-size:14px}details{margin-top:12px}pre{white-space:pre-wrap;overflow-wrap:anywhere;font:14px/1.7 -apple-system,sans-serif}
@media(max-width:620px){section{grid-template-columns:1fr 1fr}.chart{gap:1px}article{padding:16px}td,th{font-size:13px}}
</style>""" + f"""<main><header>Bambu Lab S1 / {heading}</header><h1>{title}</h1>
<section><div>Duration (s)<strong>{elapsed:.3f}</strong></div><div>Laser frames<strong>{n:,}</strong></div>
<div>Frames/s<strong>{rate}</strong></div><div>Peak points<strong>{peak}</strong></div></section>
<article><h2>Laser input and marker matching</h2>{summary}
<p>Each bar spans up to {step} s. {legend}</p>
<div class="chart">{''.join(bars)}</div><output>Hover, tap or use Tab to inspect a bar.</output></article>
<article>{rows}<details><summary>Measurements and method</summary><pre>{explanation}</pre></details>
<p>Time starts at the first laser frame. The frame rate measures input to reconstruction.</p></article></main>""" + """
<script>
const output = document.querySelector("output");
for (const bar of document.querySelectorAll("button")) {
    const inspect = () => output.textContent = bar.getAttribute("aria-label");
    for (const event of ["pointerenter", "click", "focus"]) {
        bar.addEventListener(event, inspect);
    }
}
</script>
</html>"""
