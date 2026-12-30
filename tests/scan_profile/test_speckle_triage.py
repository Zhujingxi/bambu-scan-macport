"""Synthetic reproduction of TommyZihao's v1.2.0 speckle observation.

See packaging/S1_HELPER_NOTICE.txt. The offset is a synthetic test value.
"""
from pathlib import Path
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools" / "scan_profile"))
from speckle_triage import _lines, fault, matches


SUCCESS = ("[28] [2032-02-29 12:00:00.008] [plugin_match_speckle] [info] [plugin_match_speckle.cpp:701] "
           "save frame data with main thread, match result=true, color_image_frame_id:184, "
           "alg_success_frame_index:0,save_color_image_index:-1\r\n")
FAULT = "Unhandled exception: page fault on read access"
TOP = "=>0 0x000000012340abcd in stitch_glide (+0xabcd) (0x11223344)"


class SpeckleTests(unittest.TestCase):
    def test_only_complete_successes_and_index_zero(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory).resolve() / "test.log"
            path.write_bytes((SUCCESS.replace("index:0", "index:3") + SUCCESS +
                              SUCCESS.replace("true", "false") + SUCCESS.replace("2032", "2031") +
                              SUCCESS.replace("index:0", "index:2").rstrip()).encode())
            self.assertEqual(matches(_lines(path, 4)), (2, 0))

    def test_only_faulting_frame(self):
        trace = [FAULT, "Backtrace:", TOP]
        self.assertEqual(fault(trace), (True, 0xabcd))
        self.assertEqual(fault([*trace, FAULT]), (True, None))
        self.assertEqual(fault(["Backtrace:", TOP]), (False, None))
        self.assertEqual(fault([FAULT, "Modules:", "PE 0x1234 stitch_glide.dll"]), (True, None))
        self.assertEqual(fault([FAULT, "Backtrace:", TOP.replace("stitch_glide", "other"),
                                TOP.replace("=>0", "  1"), "Backtrace:", TOP]), (True, None))


if __name__ == "__main__":
    unittest.main()
