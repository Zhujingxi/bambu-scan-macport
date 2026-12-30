# Adapted from Bambu-Scan-for-Mac v1.2.0 by TommyZihao and contributors.
# See packaging/S1_HELPER_NOTICE.txt.
"""Offline fixtures only. Run with python3 -B tests/scan_profile/test_scan_windows.py."""
import contextlib
from datetime import datetime, timedelta
import io
from itertools import chain
import os
from pathlib import Path
import pwd
import sys
import tempfile
import time
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools" / "scan_profile"))
import live_profile
import profile_report
from scan_windows import Window, _lines, parse_windows, read_windows


BASE = datetime(2032, 2, 29, 23, 59, 59)
MS = 1_000_000


def epoch(ms):
    return int(BASE.timestamp()) * 1_000_000_000 + ms * MS


def line(ms, text):
    stamp = (BASE + timedelta(milliseconds=ms)).isoformat(" ", timespec="milliseconds")
    return f"[2020] [{stamp}] [info] {text}\r\n"


def frame(ms, number):
    return line(ms, f"laser3d num(src) = 120, frame id = {number}")


def marker(ms, number, total=7):
    return line(ms, f"mark_stitch num = {total}, frame id = {number}")


def failure(ms, code=-1):
    return line(ms, f"mark match fail, code = {code}")


def failed_id(ms, number, repeated=None):
    if repeated is None:
        repeated = number
    return line(ms, f"sephiroth output rt marker pinjiefail frameid {number} "
                    f"valid false data frameid{repeated} vlaid false")


def change(ms, before, after):
    return line(ms, f"[WorkScan.cpp:SetScanStatus:1571] Scan status changed from {before} to {after}")


def points(ms, count):
    return line(ms, f"[SlotUpdateScanPointCount:1704] count={count}")


class ScanWindowsTests(unittest.TestCase):
    def test_recent_and_report_from_logs_and_binary_trace(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp).resolve()
            logs = (root / "WinePrefix/drive_c/users" / pwd.getpwuid(os.getuid()).pw_name /
                    "AppData/Local/BambuScan/Log/20320229_235959")
            logs.mkdir(parents=True)
            (root / "Logs").mkdir()
            (root / "Logs/wine.log").write_text(
                change(0, 6, 7) + points(14, 789).replace("1704", "1811") + change(30, 7, 8))
            (logs / "plugin_identify_reconstruct.log").write_text(
                frame(10, 1) + frame(20, 2) + "private project name\n")
            (logs / "plugin_match.log").write_text(
                marker(10, 1) + marker(20, 2, 0) + failure(21, -3) + failed_id(22, 2))
            output = root / "build"
            session = output / "s1-session-fixture"
            samples = session / "samples"
            samples.mkdir(parents=True)
            (session / "started").write_text(str(epoch(-10)))
            trace = samples / "bridge-1.s1trace"
            trace.write_bytes(b"".join([
                profile_report.RECORD.pack(epoch(0), 0, 1, profile_report.START, 0),
                profile_report.RECORD.pack(epoch(20), 10*MS, 2, profile_report.BATCH_WAIT, 0),
                profile_report.RECORD.pack(epoch(40), 0, 0, profile_report.END, 0),
            ]))
            trace.chmod(0o600)
            with patch.object(live_profile, "BASE", root), patch.object(live_profile, "LIVE", output), \
                    contextlib.redirect_stdout(io.StringIO()):
                live_profile.main(["--recent"])
                live_profile.main(["--report", str(session)])
            recent, = output.glob("s1-recent-*/timeline.html")
            html = recent.read_text()
            self.assertIn("peak points 789", html)
            self.assertIn("2 input frames", html)
            self.assertIn("1 failed with zero markers", html)
            self.assertNotIn("private project name", html)
            self.assertNotIn("Blocking batch", html)
            final, = session.glob("scan-*/timeline.html")
            self.assertIn("Blocking batch 10.0 ms", final.read_text())

    def test_old_constructor_keeps_independent_defaults(self):
        first = Window(1, 1, [1], False, -1, -1, -1)
        second = Window(2, 2, [2], False, -1, -1, -1)
        first.failed_frames.append((1, 1))
        first.failure_codes[4] = 1
        self.assertEqual(second.failed_frames, [])
        self.assertEqual(second.failure_codes, {})
        self.assertEqual((second.matched_markers, second.zero_markers, second.observed_failures),
                         (-1, -1, -1))

    def test_failures_join_frame_ids_not_neighbors_or_event_times(self):
        laser = [frame(10, 8), frame(25, 9), frame(25, 10), frame(40, 11)]
        # Each pinjiefail row is intentionally adjacent to a different marker ID.
        match = [marker(10, 8, 3), failed_id(20, 11), failure(21, -13),
                 marker(25, 9, 0), failed_id(27, 10), failure(29, -9),
                 marker(30, 10, 1), failed_id(32, 9), failure(35, -13),
                 marker(40, 11, 2), failed_id(44, 11)]
        one, = parse_windows([change(80, 7, 8)], laser, match)
        self.assertTrue(one.complete)
        self.assertEqual(one.failures, 3)
        self.assertEqual(one.failure_codes, {-13: 2, -9: 1})
        self.assertEqual(one.failed_frames, [(epoch(25), 0), (epoch(25), 1), (epoch(40), 2)])
        self.assertEqual((one.matched_markers, one.zero_markers, one.observed_failures), (4, 1, 3))

    def test_partial_marker_coverage_does_not_prove_zero_failures(self):
        laser = [frame(i*20, i) for i in range(14)]
        match = [marker(i*20+1, i, 4) for i in range(3, 14)]
        one, = parse_windows([change(300, 7, 8)], laser, match)
        self.assertEqual((one.matched_markers, one.zero_markers, one.observed_failures), (11, 0, 0))
        self.assertFalse(one.complete)
        self.assertEqual(one.failures, -1)
        self.assertEqual(one.failed_frames, [])

    def test_ambiguous_markers_excluded_even_with_three_identical_rows(self):
        laser = [frame(10*i, i) for i in range(1, 5)]
        match = [marker(10, 1, 0), marker(20, 2, 12), marker(21, 2, 0), marker(40, 4, 2),
                 marker(35, 8, 40), failure(45), failed_id(46, 1)] + [marker(30, 3, 0)]*3
        one, = parse_windows([change(70, 7, 8)], laser, match)
        self.assertEqual((one.matched_markers, one.zero_markers, one.observed_failures), (2, 1, 1))
        self.assertEqual(one.peak_markers, 12)
        self.assertFalse(one.complete)
        self.assertEqual(one.failures, -1)
        self.assertEqual(one.failed_frames, [])

    def test_absent_tracking_and_failure_only_intervals(self):
        wine = [change(0, 6, 7), change(30, 7, 8), change(40, 8, 7), change(70, 7, 8)]
        laser = [frame(10, 1), frame(50, 1)]
        match = [marker(-1, 1), failure(55), failure(56, "bad"), marker(900, 1)]
        first, second = parse_windows(wine, laser, match)
        self.assertEqual((first.matched_markers, first.zero_markers, first.observed_failures),
                         (-1, -1, -1))
        self.assertEqual((second.matched_markers, second.zero_markers, second.observed_failures),
                         (0, 0, 2))
        self.assertEqual(second.failure_codes, {-1: 1})
        self.assertFalse(first.complete or second.complete)
        self.assertEqual((first.failures, second.failures), (-1, -1))

    def test_failed_frame_metadata_must_be_unambiguous(self):
        laser = [frame(10, 1), frame(25, 2)]
        markers = [marker(10, 1), marker(25, 2)]
        pairs = [failure(40, 4), failure(40, -1)]
        invalid = [
            [], [failed_id(15, 1)], [failed_id(15, 1), failed_id(26, 1)],
            [failed_id(15, 1), failed_id(26, 7)], [failed_id(15, 1), failed_id(26, 2, 1)],
            [failed_id(15, 1), failed_id(26, 2).replace("valid false", "valid true")],
            [failed_id(15, 1), failed_id(26, 2), failed_id(30, 7)],
            [failed_id(15, 1), failed_id(900, 2)],
        ]
        for i, records in enumerate(invalid):
            with self.subTest(case=i):
                one, = parse_windows([], laser, markers + pairs + records)
                self.assertEqual(one.failures, 2)
                self.assertEqual(one.failure_codes, {4: 1, -1: 1})
                self.assertEqual(one.failed_frames, [])
        identified = [failed_id(15, 1), failed_id(26, 2)]
        for incomplete in [markers[:1], markers + [marker(27, 1)]]:
            one, = parse_windows([], laser, incomplete + pairs + identified)
            self.assertEqual(one.failures, -1)
            self.assertEqual(one.failed_frames, [])
        one, = parse_windows([], laser, markers + identified + [failure(40, -1), failure(40, "4bad")])
        self.assertEqual(one.failure_codes, {-1: 1})
        self.assertEqual(one.failed_frames, [])

    def test_reused_failure_ids_are_scoped_to_their_own_intervals(self):
        wine = [change(0, 6, 7), change(30, 7, 8), change(50, 8, 7), change(80, 7, 8)]
        laser = [frame(10, 7), frame(60, 7)]
        match = [marker(12, 7, 2), failure(20, -7), failed_id(25, 7),
                 marker(62, 7, 1), failure(65, -2), failed_id(75, 7)]
        first, second = parse_windows(wine, laser, match)
        self.assertEqual(first.failure_codes, {-7: 1})
        self.assertEqual(second.failure_codes, {-2: 1})
        self.assertEqual(first.failed_frames, [(epoch(10), 2)])
        self.assertEqual(second.failed_frames, [(epoch(60), 1)])

    def test_state_boundaries_differ_from_frame_times(self):
        wine = [change(0, 6, 7), points(60, 10), points(650, 12),
                change(1150, 7, 8), change(1200, 8, 0), change(1250, 6, 7)]
        laser = [frame(30, 1), frame(60, 3), frame(1300, 1)]
        match = [marker(31, 1), failure(36), marker(51, 2, 99), marker(61, 3, 9), marker(1301, 1)]
        windows = parse_windows(iter(wine), iter(laser), iter(match))
        self.assertEqual(windows, parse_windows(chain(wine, laser, match)))
        first, last = windows
        self.assertEqual((first.started_ns, first.paused_ns), (epoch(0), epoch(1150)))
        self.assertEqual((first.start_ns, first.end_ns), (epoch(30), epoch(60)))
        self.assertEqual(first.frame_ns, [epoch(30), epoch(60)])
        self.assertTrue(first.complete)
        self.assertEqual((first.failures, first.peak_markers, first.peak_points), (1, 9, 12))
        self.assertEqual((last.started_ns, last.paused_ns), (epoch(1250), None))
        self.assertEqual(last.start_ns, last.end_ns)
        self.assertEqual(last.frame_ns, [epoch(1300)])
        self.assertFalse(last.complete)
        self.assertEqual((last.failures, last.peak_points), (0, -1))

    def test_ties_duplicates_and_worker_reordering(self):
        frames = [frame(20, 2), frame(10, 1), frame(20, 3), frame(20, 2),
                  frame(30, 5), frame(35, 4)]
        markers = [marker(30, i) for i in range(1, 6)]
        one, = parse_windows([change(90, 7, 8)], frames, markers)
        self.assertEqual(one.frame_ns, list(map(epoch, [10, 20, 20, 30, 35])))
        self.assertTrue(one.complete)
        self.assertIsNone(one.started_ns)

    def test_resumed_frames_have_distinct_counts(self):
        wine = [change(0, 6, 7), points(10, 400), change(20, 7, 8), change(30, 8, 7),
                points(35, 0), change(60, 7, 8)]
        match = [marker(11, 4, 10), failure(15), marker(45, 5, 0)]
        first, second = parse_windows(wine, [frame(10, 4), frame(40, 5)], match)
        self.assertTrue(first.complete and second.complete)
        self.assertEqual((first.failures, first.peak_points, first.peak_markers), (1, 400, 10))
        self.assertEqual((second.failures, second.peak_points, second.peak_markers), (0, 0, 0))
        self.assertEqual((first.matched_markers, first.zero_markers, first.observed_failures), (1, 0, 1))
        self.assertEqual((second.matched_markers, second.zero_markers, second.observed_failures), (1, 1, 0))

    def test_resets_and_gaps_do_not_reuse_failures_or_stops(self):
        laser = [frame(10, 100), frame(50, 1), frame(1050, 2), frame(2051, 3)]
        match = [marker(10, 100), failure(17), marker(50, 1), marker(1050, 2), marker(2051, 3)]
        windows = parse_windows([change(2100, 7, 8)], laser, match)
        self.assertEqual([len(w.frame_ns) for w in windows], [1, 2, 1])
        self.assertEqual([w.failures for w in windows], [1, 0, 0])
        self.assertEqual([w.complete for w in windows], [False, False, True])
        self.assertEqual([w.paused_ns for w in windows], [None, None, epoch(2100)])

    def test_no_state_or_empty_input_does_not_invent_frames(self):
        self.assertEqual(parse_windows([]), [])
        self.assertEqual(parse_windows([change(1, 6, 7), points(12, 3), change(50, 7, 8)]), [])
        one, = parse_windows([], [frame(15, 4)])
        self.assertFalse(one.complete)
        self.assertEqual((one.failures, one.peak_markers, one.peak_points), (-1, -1, -1))
        self.assertEqual((one.started_ns, one.paused_ns), (None, None))

    def test_partial_or_ambiguous_tracking_has_unknown_failure_count(self):
        laser = [frame(15, 1), frame(22, 2)]
        for match in [[], [marker(15, 1)], [marker(15, 1)] * 2,
                      [marker(15, 1), marker(22, 2)] + [failure(30)] * 3]:
            with self.subTest(markers=len(match)):
                one, = parse_windows([change(30, 7, 8)], laser, match)
                self.assertFalse(one.complete)
                self.assertEqual(one.failures, -1)
                self.assertEqual(one.paused_ns, epoch(30))

    def test_invalid_fields_and_clock(self):
        laser = [frame(0, -1), frame(0, "33bad"), frame(0, "9" * 30),
                 frame(0, 0).replace("(src)", "(filter)"), frame(0, 1).replace("2032", "2031"),
                 frame(0, 1).replace("23:59", "25:59"), "x" * 4096 + frame(0, 1), frame(10, 3)]
        one, = parse_windows([change(5600, 7, 8)], laser, [marker(20, 3)])
        self.assertEqual(one.frame_ns, [epoch(10)])
        self.assertIsNone(one.paused_ns)
        self.assertFalse(one.complete)

    def test_local_time_and_fractional_precision(self):
        try:
            for zone in ["UTC0", "EST5", "JST-9"]:
                with patch.dict(os.environ, TZ=zone):
                    time.tzset()
                    laser = [frame(999, 1).replace(".999]", ".999123456]"), frame(1001, 2)]
                    one, = parse_windows([], laser)
                    self.assertEqual(one.frame_ns, [epoch(999) + 123456, epoch(1001)])
        finally:
            time.tzset()

    def test_session_fallback_symlinks_and_partial_final_record(self):
        with tempfile.TemporaryDirectory() as scratch:
            root = Path(scratch).resolve()
            self.assertEqual(read_windows(root), [])
            logs = (root / "WinePrefix/drive_c/users" / pwd.getpwuid(os.getuid()).pw_name /
                    "AppData/Local/BambuScan/Log")
            old = logs / "20320229_235959"
            newer = logs / "20320301_000000"
            old.mkdir(parents=True)
            newer.mkdir()
            (root / "Logs").mkdir()
            (root / "Logs/wine.log").write_text(change(22, 7, 8))
            (old / "plugin_identify_reconstruct.log").write_text(frame(10, 1) + frame(20, 2).strip())
            (old / "plugin_match.log").write_text(marker(10, 1))
            laser = newer / "plugin_identify_reconstruct.log"
            laser.write_text("no laser data\n")
            one, = read_windows(root)
            self.assertTrue(one.complete)
            self.assertEqual(one.frame_ns, [epoch(10)])
            laser.write_text(frame(1200, 7))
            one, = read_windows(root)
            self.assertFalse(one.complete)
            self.assertEqual(one.frame_ns, [epoch(1200)])
            laser.unlink()
            target = root / "not-a-log"
            target.write_text(frame(1300, 8))
            laser.symlink_to(target)
            self.assertEqual(read_windows(root)[0].frame_ns, [epoch(10)])

    def test_limited_read_drops_partial_prefix_and_oversized_lines(self):
        with tempfile.TemporaryDirectory() as scratch:
            source = Path(scratch).resolve() / "synthetic.log"
            source.write_bytes(b"x" * (1 << 20) + b"\n" + b"y" * 8200 + b"\nOK\npartial")
            self.assertEqual(list(_lines(source, 1)), ["OK\n"])


if __name__ == "__main__":
    unittest.main()
