# SPDX-License-Identifier: Apache-2.0
import unittest

import transport_baseline as transport


class TransportBaselineTests(unittest.TestCase):
    def test_tile_and_stream_populations(self):
        black = [0.] * (32 * 32 * 3)
        image = black.copy()
        for y in range(16, 32):
            for x in range(16):
                image[(y * 32 + x) * 3 + 1] = 2.
        result = transport.metrics([black, image], black, 32)
        self.assertAlmostEqual(result["mse"], 1 / 6)
        self.assertAlmostEqual(result["worst_tile_mse"], 2 / 3)
        self.assertAlmostEqual(result["variance"], 1 / 6)
        self.assertEqual(result["bias_rgb"], [0., .25, 0.])
        with self.assertRaises(ValueError):
            transport.metrics([black, image[:-1]], black, 32)

    def test_sustained_target(self):
        curve = [dict(mse=mse, gpu_total_ms=i) for i, mse in enumerate([1, 3, 2], 1)]
        self.assertIsNone(transport.target_time(curve, 1))
        self.assertEqual(transport.target_time(curve, 2), 3)
        self.assertEqual(transport.target_time(curve, 3), 1)

    def test_budget(self):
        cells = list(transport.cells())
        self.assertEqual(sum(cell[-1] for cell in cells), 76)
        self.assertEqual(len(set(cells)), 40)
        for scene, mode, start, spp, runs in cells:
            if runs == 1:
                self.assertEqual((mode, spp), ("reference", 4096))
                self.assertLessEqual(start + spp, min(transport.STARTS))
            else:
                self.assertIn((scene, "wavefront", start, spp, runs), cells)
                self.assertIn((scene, "reference", start, spp, runs), cells)
