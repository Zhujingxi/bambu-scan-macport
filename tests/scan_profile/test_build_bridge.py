# Adapted from Bambu-Scan-for-Mac v1.2.0 by TommyZihao and contributors.
# See packaging/S1_HELPER_NOTICE.txt.
"""Exercise developer instrumentation against this checkout without a Mac SDK."""

from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools" / "scan_profile"))
import build_bridge as bridge


class BridgeTests(unittest.TestCase):
    def test_current_source_keeps_all_original_operations(self):
        original = bridge.SOURCE.read_text()
        generated = bridge.instrument(original)
        self.assertEqual(generated.count('#include "profile.h"'), 1)
        self.assertLess(generated.index('#include "profile.h"'), generated.index("bs_ipc_call(&g_ipc"))
        self.assertEqual(generated.count("s1_log(S1_LAUNCH"), 1)
        self.assertEqual(generated.count("s1_log(S1_GPU_COPY"), 1)
        self.assertEqual(generated.count("s1_log(S1_CPU_COPY"), 4)
        self.assertEqual(generated.count("s1_rows("), 2)
        self.assertEqual(generated.count("uint64_t before = s1_now();"), 6)
        retained = [line for line in generated.splitlines() if "s1_" not in line
                    and line.strip() and line != '#include "profile.h"']
        self.assertEqual(retained, [line for line in original.splitlines() if line.strip()])

    def test_copy_timing_wraps_loops_and_helper_calls(self):
        original = bridge.SOURCE.read_text()
        for name, first, last, loop, helper in (
            ("unix_memcpy_2d", "ptr_to_cpu_ptr(a->src, NULL);", "\n    }\n    a->cuda_err = err;",
             "for (uint64_t r = 0; r < a->height; ++r) {\n"
             "            memmove(d + r * a->dpitch, s + r * a->spitch, (size_t)a->width_bytes);\n        }",
             "copy_2d_rows(d, a->dpitch, s, a->spitch, a->width_bytes, a->height);"),
            ("unix_memcpy_2d_array", "ar->cpu_ptr + base_off;", "\n    a->cuda_err = BS_CUDA_SUCCESS;",
             "for (uint64_t r = 0; r < rows; ++r) {\n"
             "        memmove(dcpu + r * ar->pitch, scpu + r * a->spitch, (size_t)row_sz);\n    }",
             "copy_2d_rows(dcpu, ar->pitch, scpu, a->spitch, row_sz, rows);"),
        ):
            start = original.index(first, original.index(f"static int {name}(")) + len(first)
            end = original.index(last, start)
            for operation in (loop, helper):
                with self.subTest(function=name, operation=operation):
                    variant = original[:start] + "\n        " + operation + original[end:]
                    generated = bridge.instrument(variant)
                    begin = generated.index(first, generated.index(f"static int {name}("))
                    finish = generated.index(last, begin)
                    region = generated[begin:finish]
                    self.assertLess(region.index("s1_now()"), region.index(operation))
                    self.assertLess(region.index(operation), region.index("s1_rows("))

    def test_missing_or_ambiguous_site_fails_the_build(self):
        original = bridge.SOURCE.read_text()
        anchor = "        op.kind = BS_BATCH_OP_MEMCPY;"
        for replacement in ("", anchor + "\n" + anchor):
            with self.assertRaisesRegex(ValueError, "instrumentation site"):
                bridge.instrument(original.replace(anchor, replacement))

    def test_private_build_and_atomic_publication(self):
        def compile_module(command, cwd, check):
            self.assertTrue(check)
            self.assertEqual(command[:3], ["make", "-f", bridge.BRIDGE / "Makefile"])
            self.assertNotEqual(cwd, bridge.BRIDGE)
            self.assertEqual((cwd / "profile.h").resolve(), bridge.HERE / "profile.h")
            self.assertIn('#include "profile.h"', (cwd / bridge.SOURCE.name).read_text())
            target = cwd / command[-1]
            target.parent.mkdir(parents=True)
            target.write_text("instrumented")
            self.assertEqual(output.read_text(), "original")

        with tempfile.TemporaryDirectory(prefix="profile build ") as tmp:
            output = Path(tmp) / "cudart64_12.so"
            output.write_text("original")
            with patch.object(subprocess, "run", side_effect=subprocess.CalledProcessError(1, "make")):
                with self.assertRaises(subprocess.CalledProcessError):
                    bridge.build(output)
            self.assertEqual(output.read_text(), "original")
            with patch.object(subprocess, "run", side_effect=compile_module):
                bridge.build(output)
            self.assertEqual(output.read_text(), "instrumented")
            self.assertEqual(list(output.parent.iterdir()), [output])


if __name__ == "__main__":
    unittest.main()
