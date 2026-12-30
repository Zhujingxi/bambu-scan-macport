# Adapted from Bambu-Scan-for-Mac v1.2.0 by TommyZihao and contributors.
# See packaging/S1_HELPER_NOTICE.txt.
"""Analyze a recent scan or launch one opt-in developer profiling session.

Build the instrumented app with BAMBUSCAN_PROFILE=1 scripts/build_dmg.sh.
Scan and pause manually, then quit Bambu Scan to finalize the reports.
"""
import argparse
import os
from pathlib import Path
import re
import subprocess as sp
import sys
import tempfile
import time

if __package__:
    from .profile_report import RECORD, Timeline, ingest_timelines, report, timeline_html
    from .scan_windows import read_windows
else:
    from profile_report import RECORD, Timeline, ingest_timelines, report, timeline_html
    from scan_windows import read_windows

ROOT = Path(__file__).resolve().parents[2]
BASE = Path.home() / "Library/Application Support/BambuScan"
LIVE = ROOT / "build/scan_profile"
APP = ROOT / "dist/profile/Bambu Scan (macport).app"


def check_app(app):
    wine = app / "Contents/Resources/wine"
    bridge = wine / "lib/wine/x86_64-unix/cudart64_12.so"
    if not (app / "Contents/MacOS/BambuScanLauncher").is_file() or not bridge.is_file():
        raise RuntimeError(f"Build the developer app with BAMBUSCAN_PROFILE=1 scripts/build_dmg.sh. Expected {app}")
    if b"S1_BRIDGE_TRACE_DIR" not in bridge.read_bytes():
        raise RuntimeError(f"The bridge in {app} lacks profiling support. Rebuild with BAMBUSCAN_PROFILE=1.")
    return wine


def _scan_processes():
    rows = sp.check_output(["/bin/ps", "-axww", "-o", "uid=,pid=,comm="], text=True)
    processes = {}
    for line in rows.splitlines():
        fields = line.split(None, 2)
        if len(fields) != 3 or fields[0] != str(os.geteuid()) or not fields[1].isdigit():
            continue
        command = fields[2].strip().replace("\\", "/").rsplit("/", 1)[-1]
        if command in ("BambuScanLauncher", "Bambu Scan.exe", "bambuscan-engine"):
            processes[int(fields[1])] = command
    return processes


def render(session, windows, launched, done):
    """Rebuild from the latest files, independently of any in-process preview."""
    _render(session, windows, launched, done, preview=False, allow_partial=True)


def _trace_files(session):
    paths = []
    identities = set()
    incomplete = False
    for path in sorted((session / "samples").glob("bridge-*.s1trace")):
        try:
            stat = path.lstat()
        except FileNotFoundError:
            incomplete = True
            continue
        identities.add((stat.st_dev, stat.st_ino))
        size = stat.st_size
        if size < RECORD.size or size % RECORD.size:
            incomplete = True
        if size >= RECORD.size:
            paths.append(path)
    return paths, identities, incomplete


def _render(session, windows, launched, done, *, preview, allow_partial):
    eligible = []
    for w in windows:
        key = w.start_ns, w.end_ns
        if (key in done or w.paused_ns is None or
                not launched <= w.start_ns <= w.end_ns <= w.paused_ns or
                (w.started_ns is not None and not launched <= w.started_ns <= w.start_ns)):
            continue
        if allow_partial or w.complete:
            eligible.append(w)
    if not eligible:
        return

    # A trace may rotate or shrink mid-read. Retry once with fresh paths and
    # counters so records from a discarded snapshot cannot be counted twice.
    expected = set()
    for _ in range(2):
        paths, identities, incomplete = _trace_files(session)
        # A rename preserves file identity. Losing a process makes the report partial.
        incomplete |= not expected.issubset(identities)
        if not paths or (incomplete and not allow_partial):
            return
        expected = identities
        timelines = [Timeline(w) for w in eligible]
        try:
            ingest_timelines(timelines, paths)
            break
        except FileNotFoundError:
            continue
        except ValueError as error:
            if str(error) not in ("Empty trace", "Trace changed during read"):
                raise
    else:
        return
    for data in timelines:
        w = data.window
        key = w.start_ns, w.end_ns
        if key in done:
            continue
        if (not data.sources or data.first is None or data.first < launched
                or data.first > w.end_ns or data.last < w.start_ns):
            continue
        data.pending |= incomplete
        covered = w.complete and data.covers_window and not (incomplete or data.truncated)
        if not covered and not allow_partial:
            continue
        if preview:
            kind, label = "preview", "Pause preview" if covered else "Incomplete pause preview"
        elif covered and not data.pending:
            kind, label = "scan", "Final report"
        else:
            kind, label = "partial", "Incomplete scan"
        # An incomplete snapshot must not block a later, complete one. Never
        # rewrite a preview or a user's edits when more data becomes available.
        if not covered or (data.pending and not preview):
            key += (w.complete, w.failures, w.peak_points, len(w.frame_ns), w.matched_markers,
                    w.zero_markers, w.observed_failures, data.last, data.seen)
        if key in done:
            continue
        folder = Path(tempfile.mkdtemp(prefix=f"{kind}-{len(done)+1:02d}-", dir=session))
        message = report(data)
        (folder / "report.md").write_text(f"# S1 scan · {label}\n\n{message}\n", encoding="utf-8")
        data.export(folder / "frames.csv")
        (folder / "timeline.html").write_text(timeline_html(data, label), encoding="utf-8")
        print(f"{label}\n{message}\nReports in {folder}", flush=True)
        done.add(key)


class Stops:
    """Watch only new bytes for UI transitions. Parse the plugin logs after a stop."""
    def __init__(self, path):
        self.path, self.offset, self.key, self.tail = path, 0, None, b""
        self.anchor = b""

    def changed(self):
        try:
            if self.path.resolve() != self.path or not self.path.is_file():
                self.key = None
                return False
            with self.path.open("rb") as f:
                st = os.fstat(f.fileno())
                key = st.st_dev, st.st_ino
                # copytruncate can truncate and regrow beyond the previous
                # offset between polls, retaining the original inode.
                f.seek(self.offset - len(self.anchor))
                if (self.key != key or st.st_size < self.offset or
                        f.read(len(self.anchor)) != self.anchor):
                    self.key, self.offset, self.tail, self.anchor = key, 0, b"", b""
                start = max(self.offset, st.st_size - (4 << 20))
                if start > self.offset:
                    self.tail = self.anchor = b""
                f.seek(start)
                block = f.read(st.st_size - start)
                self.offset = f.tell()
                self.anchor = (self.anchor + block[-128:])[-128:]
        except (OSError, RuntimeError):
            self.key = None
            return False
        chunk = self.tail + block
        head, _, tail = chunk.rpartition(b"\n")
        self.tail = tail[-128:]
        return bool(re.search(rb"Scan status changed from 7 to (?!7\b)[0-9]{1,3}[ \t\r]*$", head, re.M))


def watch(session, launched):
    previews = set()
    stops = Stops(BASE / "Logs/wine.log")
    running = loaded = False
    ready = 0
    launcher = None
    replaced = False
    windows = []
    last_exit = None
    retry = 0
    while True:
        processes = _scan_processes()
        launchers = {pid for pid, name in processes.items() if name == "BambuScanLauncher"}
        # A restart can occur entirely between polls, even with a Wine helper
        # still running. Never adopt a different launcher or reopen the shared
        # logs after a new process appears during the old session's exit grace.
        if (launcher is not None and launchers and launcher not in launchers) or (
                last_exit is not None and processes):
            replaced = True
            break
        if not loaded and any((session / "samples").glob("bridge-*.s1trace")):
            loaded = True
            print("Profiling is active. Scan manually and pause for a preview.", flush=True)
        if processes:
            if launcher is None and launchers:
                launcher = min(launchers)
            running = True
        elif running:
            if last_exit is None:
                last_exit = time.monotonic()
                if loaded:
                    windows = read_windows(BASE) or windows
            elif time.monotonic() - last_exit > 5:
                break
            time.sleep(1)
            continue
        elif time.time_ns() > launched + 90_000_000_000:
            raise RuntimeError("Bambu Scan did not start within 90 seconds.")
        if stops.changed():
            retry = 3
            ready = time.monotonic() + 1.5
        if loaded and retry and time.monotonic() >= ready:
            windows = read_windows(BASE)
            _render(session, windows, launched, previews, preview=True, allow_partial=retry == 1)
            retry -= 1
            ready = time.monotonic() + 2
        time.sleep(1)
    # The bridge flushes its final buffered records on unload. Re-read even
    # scans that had full frame coverage in an earlier, still-open trace.
    if not loaded:
        raise RuntimeError("The app exited without loading the profiling bridge.")
    done = set()
    render(session, windows if replaced else read_windows(BASE), launched, done)
    if not done:
        print("No matching pause and trace at exit. Any previews are still available.")


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    group = parser.add_mutually_exclusive_group(required=True)
    group.add_argument("--recent", action="store_true", help="Analyze the newest laser log without launching.")
    group.add_argument("--start", action="store_true", help="Launch one profiling session and watch for pauses.")
    group.add_argument("--report", type=Path, metavar="SESSION",
                       help="Rebuild reports while the session's logs are still current.")
    parser.add_argument("--app", type=Path, help=f"Developer app to launch (default {APP}).")
    args = parser.parse_args(argv)
    if args.app and not args.start:
        parser.error("--app requires --start")

    if args.report:
        session = args.report.expanduser().resolve()
        if session.parent != LIVE or not session.name.startswith("s1-session-"):
            raise RuntimeError(f"Expected a profiling session under {LIVE}")
        launched = int((session / "started").read_text())
        done = set()
        render(session, read_windows(BASE), launched, done)
        if not done:
            raise RuntimeError("No paused scan in the current logs matches this session.")
        return

    if LIVE.resolve() != LIVE:
        raise RuntimeError("The profiling directory contains a symbolic link.")
    if args.recent:
        windows = read_windows(BASE)
        if not windows:
            raise RuntimeError("No readable laser frames in recent Bambu Scan logs.")
        data = Timeline(windows[-1])
        print(report(data, with_trace=False))
        LIVE.mkdir(parents=True, exist_ok=True)
        folder = Path(tempfile.mkdtemp(prefix="s1-recent-", dir=LIVE))
        timeline = folder / "timeline.html"
        timeline.write_text(timeline_html(data), encoding="utf-8")
        print("Timeline", timeline)
        return

    app = (args.app or APP).expanduser().resolve()
    wine = check_app(app)
    if _scan_processes():
        raise RuntimeError("Save your project and quit Bambu Scan before starting a profiling session.")
    LIVE.mkdir(parents=True, exist_ok=True)
    session = Path(tempfile.mkdtemp(prefix="s1-session-", dir=LIVE))
    samples = session / "samples"
    samples.mkdir(mode=0o700)
    print("Recording in", session, flush=True)
    launched = time.time_ns()
    (session / "started").write_text(str(launched))
    sp.run(["/usr/bin/open", "--env", f"BAMBUSCAN_WINE_ROOT={wine}",
            "--env", f"S1_BRIDGE_TRACE_DIR={samples}", app], check=True)
    print("Waiting for the bridge. Keep this terminal open until you quit Bambu Scan.", flush=True)
    watch(session, launched)


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError, RuntimeError, sp.SubprocessError) as error:
        sys.exit(str(error))
    except KeyboardInterrupt:
        sys.exit("Stopped watching. Quit Bambu Scan normally to finish writing the trace.")
