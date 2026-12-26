# SPDX-License-Identifier: Apache-2.0
import unittest
from unittest.mock import patch

from gi_control import (check_history, check_modes, check_motion, check_persistent, check_release,
                        check_reuse, check_split, check_static_reuse, check_zero, error)


class GiControlTests(unittest.TestCase):
    def test_static_reuse(self):
        images = {("temporal-reuse", 1): [1.], ("spatial-reuse", 1): [2.],
                  ("combined-reuse", 1): [2.], ("replay", 4): [3.],
                  ("temporal-reuse", 4): [4.], ("spatial-reuse", 4): [5.],
                  ("combined-reuse", 4): [6.]}

        def render(mode, frames=1):
            return images[mode, frames]

        check_static_reuse(render, [1.])
        for key in images:
            with self.subTest(key=key), self.assertRaises(ValueError):
                with patch.dict(images, {key: [4.] if key != ("temporal-reuse", 4) else [3.]}):
                    check_static_reuse(render, [1.])

    def test_disabled_and_restored_sources(self):
        images = {"control": [1.], "first": [2.], "reuse": [3.], "reverse": [4.],
                  "disabled": [1.], "enabled": [2.], "enabled-warm": [3.],
                  "restored": [1.], "restored-warm": [4.]}
        check_release(images.get)
        for event in ("disabled", "enabled", "enabled-warm", "restored", "restored-warm"):
            with self.subTest(event=event), self.assertRaises(ValueError):
                check_release({**images, event: [0.]}.get)

    def test_mode_changes(self):
        fresh = [1.] * (64 * 64 * 3)
        spatial, temporal, combined = ([v] + fresh[1:] for v in (2., 3., 4.))
        images = {"control": fresh, "first": fresh, "reuse": temporal,
                  "spatial": spatial, "spatial-old": spatial, "spatial-return": spatial,
                  "temporal": temporal, "temporal-cold": fresh, "temporal-return": fresh,
                  "combined-cold": spatial, "combined-return": spatial, "combined": combined}
        check_modes(images.get)
        wrap = spatial.copy()
        wrap[191] = 3.
        for change in ({"combined-cold": combined}, {"combined": spatial},
                       {"temporal-return": temporal}, {"spatial": wrap, "spatial-return": wrap}):
            with self.assertRaises(ValueError):
                check_modes({**images, **change}.get)

    def test_temporal_proposal_recovery(self):
        fresh = [1.] * (64 * 64 * 3)
        changed = fresh.copy()
        changed[len(fresh) // 2 + 96] = 2.
        images = dict(control=fresh, first=fresh, cut=fresh, restart=fresh,
                      reuse=changed, reverse=changed, again=changed)
        self.assertEqual(check_reuse(images.get), dict(forward=1, reverse=1))
        outside = fresh.copy()
        outside[0] = 2.
        for patch in (dict(reuse=fresh, again=fresh), dict(again=fresh), dict(cut=changed),
                      dict(reuse=outside, again=outside), dict(reverse=fresh)):
            with self.assertRaises(ValueError):
                check_reuse({**images, **patch}.get)

    def test_previous_pixel(self):
        image = [0.] * (64 * 64 * 3)
        image[:3] = [0, 0, 2]
        start = 63 * 64 * 3
        for column, status in enumerate([6, 7, 1, 1, 1, 3, 4, 5]):
            i = start + 3 * column
            image[i:i + 3] = [13 + column, 9, status]
        self.assertEqual(check_motion(image), dict(accepted=3, outside=1, invalid=1,
                                                  instance=1, primitive=1, depth=1, normal=1))
        for column in range(8):
            i = start + 3 * column
            for address in ([1, 1, 1], [0, 0, 2], [0, 0, 0],
                            [13 + column, 9, 1 if image[i + 2] != 1 else 3]):
                with self.assertRaises(ValueError):
                    check_motion(image[:i] + address + image[i + 3:])

    def test_history_resets_and_recovery(self):
        # Cumulative number of replays. The first two submissions included one.
        counts = [1, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9]
        frames = [[n / spp] for spp, n in enumerate(counts, 3)]
        self.assertLess(max(check_history([1.], [.5], frames).values()), 1e-5)
        for i in range(len(frames)):
            stale = frames.copy()
            stale[i] = [(counts[i] + 1) / (i + 3)]
            with self.subTest(index=i), self.assertRaises(ValueError):
                check_history([1.], [.5], stale)

    def test_persistent_pair(self):
        black = [0.] * (64 * 64 * 3)
        original = black.copy()
        original[-1] = 2.
        mean = [v / 2 for v in original]
        self.assertEqual(check_persistent(black, mean, original), 0)
        for pair in ((mean, mean), (black, black), (black, original)):
            with self.assertRaises(ValueError):
                check_persistent(*pair, original)
        with self.assertRaises(ValueError):
            check_persistent(black, black, black)

    def test_resize_requires_new_extent_and_fresh_capture(self):
        black = [0.] * (72 * 64 * 3)
        original = black.copy()
        original[-1] = 1.
        mean = [v / 2 for v in original]
        self.assertEqual(check_persistent(black, mean, original, 72), 0)
        with self.assertRaises(ValueError):
            check_persistent(black, mean, original)
        with self.assertRaises(ValueError):
            check_persistent(mean, mean, original, 72)

    def test_zero_weight_image(self):
        image = [0.] * (64 * 64 * 3)
        check_zero(image)
        image[-1] = 1e-8
        with self.assertRaises(ValueError):
            check_zero(image)
        with self.assertRaises(ValueError):
            check_zero([])

    def test_channel_gate(self):
        self.assertAlmostEqual(error([.001, 1001], [0, 1000]), .001)
        with self.assertRaises(ValueError):
            error([1], [])

    @patch("builtins.print")
    def test_independent_products(self, _):
        images = {"off": [4., 1., 7.], "original-term": [3., 0., 6.],
                  "replay-term": [3., 0., 6.], "residual": [1., 1., 1.],
                  "replay": [4., 1., 7.], "stored-replay": [3., 0., 6.],
                  "dark-replay": [1., 0., 2.], "retain-replay": [4., 0., 8.],
                  "replace-replay": [0., 8., 4.]}
        self.assertEqual(max(check_split("test", images.get).values()), 0)
        for name in images:
            with self.subTest(name=name), self.assertRaises(ValueError):
                check_split("test", {**images, name: [3., .5, 7.]}.get)
        with self.assertRaises(ValueError):
            check_split("test", lambda mode: [0.] if mode.endswith("term") else [1.])
