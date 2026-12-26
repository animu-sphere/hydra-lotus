# SPDX-License-Identifier: Apache-2.0
import os
from pathlib import Path
from tempfile import TemporaryDirectory
import unittest
from unittest.mock import patch

import gi_compare as gi


def point(samples, mse, ms, clock=1800):
    return dict(samples=samples, mse=mse, gpu_total_ms=ms, clock_mhz=clock,
                worst_tile_mse=1., bias_rgb=[0., -.002, .001])


class GiCompareTests(unittest.TestCase):
    def test_paired_capture(self):
        calls = []

        def record(root, exe, label, scene, kind, start, spp, repeats):
            mode = root.name
            self.assertEqual(os.environ["LOTUS_GI_CONTROL"],
                             "off" if mode in gi.base.MODES else mode)
            self.assertEqual(kind, "reference" if mode == "reference" else "wavefront")
            self.assertEqual(repeats, 2)
            calls.append((scene, mode, start, spp))

        with TemporaryDirectory() as folder, patch.object(gi.base, "capture_cell", record), \
                patch("builtins.print"):
            with patch.dict(os.environ, LOTUS_GI_CONTROL="prior"):
                gi.capture(Path(folder) / "results", "renderer", "test")
                self.assertEqual(os.environ["LOTUS_GI_CONTROL"], "prior")
        self.assertEqual(len(calls), 108)
        self.assertEqual(set(calls), set(gi.cells()))

    def test_quality_gates(self):
        w = point(64, .01, 10)
        self.assertTrue(gi.quality(dict(w, worst_tile_mse=1.10, bias_rgb=[.001, .003, -.002]), w))
        self.assertFalse(gi.quality(dict(w, worst_tile_mse=1.101), w))
        self.assertFalse(gi.quality(dict(w, bias_rgb=[0., 0., -.0021]), w))

    def test_compare_sustained_hits_and_clocks(self):
        w = [point(16, .2, 3), point(64, .05, 10)]
        c = [point(16, .1, 4, 1890), point(64, .04, 12, 1500)]
        result = gi.compare(c, w, c, .1)
        self.assertEqual(result["target_spp"], 16)
        self.assertEqual(result["wavefront_ratio"], .4)
        self.assertTrue(result["time_pass"])
        self.assertEqual(result["replay_ratio"], 1.)
        for ms, passes in ((8, True), (8.01, False)):
            candidate = [point(64, .05, ms)]
            self.assertIs(gi.compare(candidate, w, c, .1)["time_pass"], passes)
        for clock in (None, 1891):
            c[0]["clock_mhz"] = clock
            result = gi.compare(c, w, c, .1)
            self.assertIsNone(result["time_pass"])
            self.assertIsNone(result["wavefront_ratio"])
            self.assertEqual(result["target_ms"], 4)
        c[-1]["mse"] = .11
        self.assertIsNone(gi.compare(c, w, w, .1)["target_ms"])
