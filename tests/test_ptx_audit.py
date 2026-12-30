"""Exercise raw LZ4 decoding and the PTX payload checks with synthetic blocks."""
from pathlib import Path
import sys
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import ptx_audit as audit


PTX = b".version 7.0\n.target sm_80\n\x00"
BLOCK = b"\x1fa\x01\x00\xff\x01\x50bcdef"
EXPANDED = b"a" * 276 + b"bcdef"


class BlockTests(unittest.TestCase):
    def test_overlapping_match_with_extended_length(self):
        self.assertEqual(audit.lz4_decompress_raw_block(BLOCK), EXPANDED)
        with patch.object(audit, "_lz4_decoder", return_value=None):
            self.assertEqual(audit.lz4_decompress_raw_block(BLOCK, len(EXPANDED)), EXPANDED)
        if audit._lz4_decoder() is not None:
            with patch.object(audit, "_lz4_decompress_python", side_effect=AssertionError):
                self.assertEqual(audit.lz4_decompress_raw_block(BLOCK, len(EXPANDED)), EXPANDED)

    def test_bad_blocks_and_size_mismatch(self):
        for decode in (audit.lz4_decompress_raw_block, audit._lz4_decompress_python):
            for block, size in (
                (BLOCK, len(EXPANDED) - 1), (BLOCK, len(EXPANDED) + 1),
                (BLOCK, 2**64 - 1), (b"\x30xy", 3), (b"\x10x\x01", 1),
                (b"\x18a\x00\x00\x50bcdef", 18), (b"\x18a\x02\x00\x50bcdef", 18),
                (b"\x1fa\x01\x00\xff", 275),
            ):
                with self.subTest(decoder=decode.__name__, block=block, size=size):
                    with self.assertRaises(ValueError):
                        decode(block, size)

    def test_ptx_validation_and_padding(self):
        def extract(text, extra=0):
            block = bytes([0xf0, len(text) - 15]) + text
            return audit.decompress_ptx_payload(block + b"pad", audit.FLAG_LZ4,
                                                len(block) + extra, len(text), "unused")

        self.assertEqual(extract(PTX), (PTX[:-1].decode(), "lz4_block"))
        with self.assertRaisesRegex(ValueError, "compressed size"):
            extract(PTX, 4)
        with self.assertRaisesRegex(ValueError, "directive"):
            extract(PTX.replace(b".target", b".absent"))
        with self.assertRaises(UnicodeDecodeError):
            extract(PTX + b"\xff")


if __name__ == "__main__":
    unittest.main()
