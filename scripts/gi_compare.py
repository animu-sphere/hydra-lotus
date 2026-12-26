#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Sequential static LOTUS-RESTIR-GI-02 comparison. Run from the repository root."""

import argparse
import json
import os
from pathlib import Path
from statistics import median

import transport_baseline as base
from gi_control import error
from quality_curve import require

MODES = ("reference", "wavefront", "replay", "temporal-reuse", "spatial-reuse", "combined-reuse")
FROZEN = Path("docs/reports/2026-12-25-transport-baseline.json")


def cells():
    for scene in base.SCENES:
        for spp in base.SPP:
            for i, start in enumerate(base.STARTS):
                for mode in (MODES if i % 2 == 0 else MODES[::-1]):
                    yield scene, mode, start, spp


def integrator(mode):
    return "reference" if mode == "reference" else "wavefront"


def capture(root, executable, label):
    root.mkdir(parents=True)
    for mode in MODES:
        (root / mode).mkdir()
    old = os.environ.get("LOTUS_GI_CONTROL")
    try:
        for scene, mode, start, spp in cells():
            print(scene, mode, start, spp, flush=True)
            os.environ["LOTUS_GI_CONTROL"] = "off" if mode in base.MODES else mode
            base.capture_cell(root / mode, executable, label, scene, integrator(mode), start, spp, 2)
    finally:
        if old is None:
            os.environ.pop("LOTUS_GI_CONTROL", None)
        else:
            os.environ["LOTUS_GI_CONTROL"] = old


def quality(point, control):
    return (point["worst_tile_mse"] <= 1.10 * control["worst_tile_mse"] and
            all(abs(a) <= abs(b) + .001 for a, b in
                zip(point["bias_rgb"], control["bias_rgb"], strict=True)))


def time_ratio(hit, control):
    if not hit or not control:
        return None
    clocks = [control["clock_mhz"], hit["clock_mhz"]]
    if not all(clocks) or max(clocks) > 1.05 * min(clocks):
        return None
    return hit["gpu_total_ms"] / control["gpu_total_ms"]


def compare(curve, wavefront, replay, threshold):
    hit = base.checkpoint(curve, threshold)
    control = base.checkpoint(wavefront, threshold)
    require(control is not None, "Wavefront missed the fixed target")
    ratio = time_ratio(hit, control)
    return dict(quality_pass=quality(curve[-1], wavefront[-1]),
                target_spp=hit["samples"] if hit else None,
                target_ms=hit["gpu_total_ms"] if hit else None,
                wavefront_ratio=ratio, replay_ratio=time_ratio(hit, base.checkpoint(replay, threshold)),
                time_pass=ratio <= .8 if ratio is not None else None)


def summarize(root, controls):
    frozen = base.load(FROZEN)
    identity = {}
    result = dict(identity=identity, scenes={})
    previous_end = 0
    for scene, mode, start, spp in cells():
        run = base.load(base.directory(root / mode, scene, integrator(mode), start, spp) / "run.json")
        require(previous_end <= run["started_unix"] <= run["completed_unix"],
                "overlapping or out-of-order runs")
        previous_end = run["completed_unix"]
    for scene in base.SCENES:
        original = frozen["scenes"][scene]
        refs = [base.measure(base.directory(controls, scene, "reference", start, 4096),
                             scene, "reference", start, 4096, 1, {}) for start in (0, 4096)]
        require(original["converged"] and [r[1] for r in refs] == original["reference_sha256"],
                "invalid high-sample target")
        target = [(a + b) / 2 for a, b in zip(refs[0][0], refs[1][0])]
        curves = {m: [] for m in MODES}
        for i, spp in enumerate(base.SPP):
            for mode in MODES:
                kind = integrator(mode)
                streams = [base.measure(base.directory(root / mode, scene, kind, start, spp),
                                        scene, kind, start, spp, 2, identity,
                                        reuse=mode if mode.endswith("-reuse") else None)
                           for start in base.STARTS]
                images = [s[0] for s in streams]
                hashes = [s[1] for s in streams]
                if mode in base.MODES:
                    require(hashes == original[mode][i]["sha256"], "control images changed")
                if mode == "wavefront":
                    paired = images
                point = base.metrics(images, target)
                if mode == "replay":
                    delta = max(error(a, b) for a, b in zip(images, paired, strict=True))
                    require(delta <= 1e-5, "replay outside tolerance")
                    point["max_scaled_error"] = delta
                attempts = [a for s in streams for a in s[2]]
                clocks = [a["clock_mhz"] for a in attempts]
                point.update(samples=spp, sha256=hashes, attempts=attempts,
                             gpu_total_ms=median(a["gpu_ms"] for a in attempts),
                             clock_mhz=median(clocks) if all(clocks) else None)
                curves[mode].append(point)
        threshold = original["target_mse"]
        comparisons = {m: compare(c, curves["wavefront"], curves["replay"], threshold)
                       for m, c in curves.items()}
        require(comparisons["replay"]["quality_pass"], "replay quality gate failed")
        result["scenes"][scene] = dict(target_mse=threshold, curves=curves, comparisons=comparisons)
    for key in ("device", "driver", "clocks"):
        require(identity[key] == frozen["identity"][key], "platform changed")
    require(identity["build"]["configuration"] == "Release", "expected Release build")
    return result


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    parser.add_argument("--controls", type=Path, required=True)
    parser.add_argument("--headless", type=Path)
    parser.add_argument("--label")
    args = parser.parse_args()
    if args.headless:
        if not args.label:
            parser.error("--label is required for capture")
        capture(args.output, args.headless, args.label)
    summary = summarize(args.output, args.controls)
    (args.output / "summary.json").write_text(
        json.dumps(summary, indent=2, allow_nan=False) + "\n", encoding="utf-8")
