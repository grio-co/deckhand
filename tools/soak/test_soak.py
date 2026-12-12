#!/usr/bin/env python3
"""Checks that the soak report catches the faults it claims to catch. Run: python3 tools/soak/test_soak.py"""
import random
import sys
import tempfile
import unittest
import wave
from pathlib import Path

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).parent))
import soak  # noqa: E402

RATE, ALIGN = 44100, 6  # 24-bit stereo, what the recorder writes


class Wav(unittest.TestCase):
    def check(self, edit):
        data = bytearray(random.Random(1).randbytes(RATE * ALIGN * 3))
        edit(data)
        with tempfile.TemporaryDirectory() as d:
            p = str(Path(d) / "t.wav")
            with wave.open(p, "wb") as w:
                w.setnchannels(2)
                w.setsampwidth(3)
                w.setframerate(RATE)
                w.writeframes(bytes(data))
            return soak.check_wav(p, 256)

    def test_clean(self):
        r = self.check(lambda d: None)
        self.assertEqual((r["holes"], r["repeats"]), ([], []))

    def test_one_lost_buffer_at_any_offset(self):
        for off in (0, 1, 17, 63, 100):
            def cut(d, at=(50000 + off) * ALIGN):
                d[at:at + 256 * ALIGN] = bytes(256 * ALIGN)
            self.assertEqual(len(self.check(cut)["holes"]), 1, off)

    def test_one_repeated_buffer_at_any_offset(self):
        for off in (0, 1, 17, 63, 100):
            def rep(d, at=(50000 + off) * ALIGN, n=256 * ALIGN):
                d[at + n:at + 2 * n] = d[at:at + n]
            self.assertEqual(len(self.check(rep)["repeats"]), 1, off)

    def test_long_silence_is_not_a_hole(self):
        def quiet(d):
            d[RATE * ALIGN:2 * RATE * ALIGN] = bytes(RATE * ALIGN)
        r = self.check(quiet)
        self.assertEqual(r["holes"], [])
        self.assertAlmostEqual(r["long_silence_s"], 1.0, delta=0.1)


class Slope(unittest.TestCase):
    def series(self, leak, period):
        return [(i * 10, 200 + (i * 10 % period) / 5 + leak * i * 10 / 3600) for i in range(721)]

    def test_track_changes_are_not_a_leak(self):
        for period in (240, 330, 600):
            self.assertLess(abs(soak.slope_mb_h(self.series(0, period))), 3, period)

    def test_leak_is_found(self):
        for period in (240, 330, 600):
            self.assertAlmostEqual(soak.slope_mb_h(self.series(12, period)), 12, delta=3)

    def test_short_run_is_not_judged(self):
        self.assertIsNone(soak.slope_mb_h(self.series(0, 240)[:180]))


if __name__ == "__main__":
    unittest.main()
