# SPDX-License-Identifier: Apache-2.0
import unittest
from unittest.mock import patch

from gi_control import check_split, error


class GiControlTests(unittest.TestCase):
    def test_channel_gate(self):
        self.assertAlmostEqual(error([.001, 1001], [0, 1000]), .001)
        with self.assertRaises(ValueError):
            error([1], [])

    @patch("builtins.print")
    def test_independent_products(self, _):
        images = {"off": [3., 1.], "original-term": [2., 0.], "replay-term": [2., 0.],
                  "residual": [1., 1.], "replay": [3., 1.]}
        self.assertEqual(max(check_split("test", images.get).values()), 0)
        for name in images:
            with self.subTest(name=name), self.assertRaises(ValueError):
                check_split("test", {**images, name: [3., .5]}.get)
        with self.assertRaises(ValueError):
            check_split("test", lambda mode: [0.] if mode.endswith("term") else [1.])
